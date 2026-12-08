use futures_util::stream::{FuturesUnordered, StreamExt};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::future::Future;
use std::path::PathBuf;
use std::process::Stdio;
use std::time::Duration;
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::process::{Child, ChildStdin, ChildStdout, Command};
use tokio::time::Instant;

pub const DEFAULT_PTC_TIMEOUT_MS: u64 = 30_000;
pub const DEFAULT_PTC_MAX_CALLS: usize = 256;

const PTC_WORKER_PY: &str = r#"
import ast
import asyncio
import contextlib
import io
import json
import sys
import threading
import traceback

_rpc_in = sys.stdin
_rpc_out = sys.stdout
_write_lock = threading.Lock()

class ToolCallError(Exception):
    def __init__(self, tool_name, message):
        super().__init__(message)
        self.toolName = tool_name
        self.tool_name = tool_name
        self.message = message

def _send(obj):
    line = json.dumps(obj, default=str) + "\n"
    with _write_lock:
        _rpc_out.write(line)
        _rpc_out.flush()

def _coerce_args(args, kwargs):
    if len(args) == 1 and not kwargs:
        return args[0]
    if not args and kwargs:
        return kwargs
    if not args and not kwargs:
        return {}
    if len(args) == 1 and isinstance(args[0], dict):
        merged = dict(args[0])
        merged.update(kwargs)
        return merged
    raise TypeError("tool call expects a single dict argument or keyword arguments")

def _compile_fn(code):
    tree = ast.parse(code, filename="<run_code>", mode="exec")
    if not tree.body:
        tree.body = [ast.Pass()]
    elif isinstance(tree.body[-1], ast.Expr):
        tree.body[-1] = ast.Return(value=tree.body[-1].value)
    mod = ast.parse("async def __ptc_fn__(tools, ToolCallError, asyncio):\n    pass\n", mode="exec")
    mod.body[0].body = tree.body
    ast.fix_missing_locations(mod)
    compiled = compile(mod, "<run_code>", "exec")
    ns = {}
    exec(compiled, ns, ns)
    return ns["__ptc_fn__"]

async def _main():
    loop = asyncio.get_running_loop()
    in_queue = asyncio.Queue()
    pending = {}
    state = {"seq": 0, "calls": 0, "max_calls": 0}

    def _reader():
        while True:
            raw = _rpc_in.readline()
            if not raw:
                loop.call_soon_threadsafe(in_queue.put_nowait, None)
                break
            s = raw.strip()
            if not s:
                continue
            try:
                msg = json.loads(s)
            except Exception:
                continue
            rid = msg.get("id")
            if rid is not None and rid in pending:
                fut, tool_name = pending.pop(rid)
                def _resolve(f=fut, m=msg, tn=tool_name):
                    if f.done():
                        return
                    if "error" in m and m["error"] is not None:
                        err = m["error"]
                        emsg = err.get("message", "tool call failed") if isinstance(err, dict) else str(err)
                        f.set_exception(ToolCallError(tn, emsg))
                    else:
                        f.set_result(m.get("result"))
                loop.call_soon_threadsafe(_resolve)
            else:
                loop.call_soon_threadsafe(in_queue.put_nowait, msg)

    t = threading.Thread(target=_reader, daemon=True)
    t.start()

    class _Tools:
        def _caller(self, name):
            async def _invoke(*args, **kwargs):
                state["calls"] += 1
                mc = state["max_calls"]
                if mc > 0 and state["calls"] > mc:
                    raise ToolCallError(name, f"run_code exceeded its limit of {mc} tool calls")
                payload = _coerce_args(args, kwargs)
                state["seq"] += 1
                cid = f"c{state['seq']}"
                fut = loop.create_future()
                pending[cid] = (fut, name)
                _send({
                    "jsonrpc": "2.0",
                    "id": cid,
                    "method": "tool/call",
                    "params": {"name": name, "arguments": payload},
                })
                return await fut
            return _invoke

        def __getattr__(self, name):
            if name.startswith("__") and name.endswith("__"):
                raise AttributeError(name)
            return self._caller(name)

        def __getitem__(self, name):
            return self._caller(str(name))

    tools = _Tools()

    while True:
        msg = await in_queue.get()
        if msg is None:
            break
        rid = msg.get("id")
        method = msg.get("method")
        if method == "shutdown":
            _send({"jsonrpc": "2.0", "id": rid, "result": {"ok": True}})
            break
        if method != "run":
            _send({"jsonrpc": "2.0", "id": rid, "error": {"code": -32601, "message": f"unknown method: {method}"}})
            continue

        params = msg.get("params") or {}
        code = params.get("code", "")
        timeout_ms = float(params.get("timeout_ms") or 30000)
        state["calls"] = 0
        state["max_calls"] = int(params.get("max_calls") or 0)

        out_buf = io.StringIO()
        err_buf = io.StringIO()
        try:
            fn = _compile_fn(code)
            with contextlib.redirect_stdout(out_buf), contextlib.redirect_stderr(err_buf):
                val = await asyncio.wait_for(fn(tools, ToolCallError, asyncio), timeout=timeout_ms / 1000.0)
            try:
                json.dumps(val)
                safe_val = val
            except TypeError:
                safe_val = str(val)
            _send({
                "jsonrpc": "2.0",
                "id": rid,
                "result": {
                    "ok": True,
                    "value": safe_val,
                    "stdout": out_buf.getvalue(),
                    "stderr": err_buf.getvalue(),
                    "calls": state["calls"],
                },
            })
        except Exception:
            _send({
                "jsonrpc": "2.0",
                "id": rid,
                "result": {
                    "ok": False,
                    "value": None,
                    "stdout": out_buf.getvalue(),
                    "stderr": err_buf.getvalue(),
                    "error": traceback.format_exc(),
                    "calls": state["calls"],
                },
            })

if __name__ == "__main__":
    asyncio.run(_main())
"#;

#[derive(Clone, Debug)]
pub struct PtcConfig {
    pub python_bin: String,
    pub cwd: Option<PathBuf>,
    pub timeout_ms: u64,
    pub max_calls: usize,
}

impl Default for PtcConfig {
    fn default() -> Self {
        Self {
            python_bin: "python3".to_string(),
            cwd: None,
            timeout_ms: DEFAULT_PTC_TIMEOUT_MS,
            max_calls: DEFAULT_PTC_MAX_CALLS,
        }
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
pub struct PtcRunResult {
    pub ok: bool,
    #[serde(default)]
    pub value: Value,
    #[serde(default)]
    pub stdout: String,
    #[serde(default)]
    pub stderr: String,
    #[serde(default)]
    pub error: Option<String>,
    #[serde(default)]
    pub calls: usize,
}

struct PtcProcess {
    child: Child,
    stdin: ChildStdin,
    stdout: BufReader<ChildStdout>,
}

/// On-demand lazy Python 3 async `run_code` runner communicating over NDJSON stdio.
pub struct PtcRunner {
    config: PtcConfig,
    proc: Option<PtcProcess>,
    next_id: u64,
}

impl PtcRunner {
    pub fn new(config: PtcConfig) -> Self {
        Self {
            config,
            proc: None,
            next_id: 1,
        }
    }

    pub fn is_running(&self) -> bool {
        self.proc.is_some()
    }

    pub async fn ensure_started(&mut self) -> Result<(), String> {
        if let Some(ref mut p) = self.proc {
            match p.child.try_wait() {
                Ok(None) => return Ok(()),
                _ => {
                    self.proc = None;
                }
            }
        }
        let mut cmd = Command::new(&self.config.python_bin);
        cmd.args(["-u", "-c", PTC_WORKER_PY])
            .env_clear()
            .envs(crate::sandbox::sanitized_env())
            .env("PYTHONUNBUFFERED", "1")
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .kill_on_drop(true);
        if let Some(ref cwd) = self.config.cwd {
            cmd.current_dir(cwd);
        }
        let mut child = cmd.spawn().map_err(|e| {
            if e.kind() == std::io::ErrorKind::NotFound {
                format!("PTC python runtime not found: {}", self.config.python_bin)
            } else {
                format!("failed to spawn {}: {e}", self.config.python_bin)
            }
        })?;
        let stdin = child
            .stdin
            .take()
            .ok_or_else(|| "PTC child missing stdin".to_string())?;
        let stdout = child
            .stdout
            .take()
            .ok_or_else(|| "PTC child missing stdout".to_string())?;
        self.proc = Some(PtcProcess {
            child,
            stdin,
            stdout: BufReader::new(stdout),
        });
        Ok(())
    }

    pub async fn run_code<F, Fut>(
        &mut self,
        code: &str,
        mut dispatch: F,
    ) -> Result<PtcRunResult, String>
    where
        F: FnMut(String, Value) -> Fut,
        Fut: Future<Output = Result<Value, String>>,
    {
        self.ensure_started().await?;
        let run_id = self.next_id;
        self.next_id += 1;

        let timeout_ms = self.config.timeout_ms.max(100);
        let max_calls = self.config.max_calls;

        let req = json!({
            "jsonrpc": "2.0",
            "id": run_id,
            "method": "run",
            "params": {
                "code": code,
                "timeout_ms": timeout_ms,
                "max_calls": max_calls,
            }
        });
        let mut wire = serde_json::to_string(&req).map_err(|e| e.to_string())?;
        wire.push('\n');

        let proc = self.proc.as_mut().ok_or_else(|| "PTC process unavailable".to_string())?;
        if let Err(e) = proc.stdin.write_all(wire.as_bytes()).await {
            self.shutdown().await;
            return Err(format!("PTC stdin write failed: {e}"));
        }
        if let Err(e) = proc.stdin.flush().await {
            self.shutdown().await;
            return Err(format!("PTC stdin flush failed: {e}"));
        }

        let deadline = Instant::now() + Duration::from_millis(timeout_ms + 2_000);
        let mut line = String::new();
        let mut in_flight: FuturesUnordered<_> = FuturesUnordered::new();

        let outcome: Result<PtcRunResult, String> = loop {
            line.clear();
            let proc = self.proc.as_mut().ok_or_else(|| "PTC process lost".to_string())?;
            tokio::select! {
                _ = tokio::time::sleep_until(deadline) => {
                    break Err(format!("PTC run_code timed out after {timeout_ms}ms"));
                }
                Some((call_id, res)) = in_flight.next(), if !in_flight.is_empty() => {
                    let resp = match res {
                        Ok(val) => json!({ "jsonrpc": "2.0", "id": call_id, "result": val }),
                        Err(msg) => json!({ "jsonrpc": "2.0", "id": call_id, "error": { "code": -32000, "message": msg } }),
                    };
                    let mut resp_wire = serde_json::to_string(&resp).map_err(|e| e.to_string())?;
                    resp_wire.push('\n');
                    if let Err(e) = proc.stdin.write_all(resp_wire.as_bytes()).await {
                        break Err(format!("PTC tool response write failed: {e}"));
                    }
                    if let Err(e) = proc.stdin.flush().await {
                        break Err(format!("PTC tool response flush failed: {e}"));
                    }
                }
                read_res = proc.stdout.read_line(&mut line) => {
                    let n = match read_res {
                        Ok(n) => n,
                        Err(e) => break Err(format!("PTC stdout read failed: {e}")),
                    };
                    if n == 0 {
                        break Err("PTC worker exited unexpectedly".to_string());
                    }
                    let trimmed = line.trim();
                    if trimmed.is_empty() {
                        continue;
                    }
                    let Ok(msg) = serde_json::from_str::<Value>(trimmed) else {
                        continue;
                    };
                    if msg.get("method").and_then(|v| v.as_str()) == Some("tool/call") {
                        let call_id = msg.get("id").cloned().unwrap_or(Value::Null);
                        let params = msg.get("params");
                        let name = params
                            .and_then(|p| p.get("name"))
                            .and_then(|v| v.as_str())
                            .unwrap_or("")
                            .to_string();
                        let args = params
                            .and_then(|p| p.get("arguments"))
                            .cloned()
                            .unwrap_or_else(|| json!({}));
                        let fut = dispatch(name, args);
                        in_flight.push(async move { (call_id, fut.await) });
                        continue;
                    }
                    if msg.get("id").and_then(|v| v.as_u64()) == Some(run_id) {
                        if let Some(err) = msg.get("error") {
                            let emsg = err
                                .get("message")
                                .and_then(|v| v.as_str())
                                .unwrap_or("PTC RPC error");
                            break Err(emsg.to_string());
                        }
                        let Some(res) = msg.get("result") else {
                            break Err("PTC response missing result".to_string());
                        };
                        match serde_json::from_value::<PtcRunResult>(res.clone()) {
                            Ok(parsed) => break Ok(parsed),
                            Err(e) => break Err(format!("invalid PTC result: {e}")),
                        }
                    }
                }
            }
        };

        if outcome.is_err() {
            self.shutdown().await;
        }
        outcome
    }

    pub async fn shutdown(&mut self) {
        if let Some(mut proc) = self.proc.take() {
            let rid = self.next_id;
            self.next_id += 1;
            let bye = format!(
                "{{\"jsonrpc\":\"2.0\",\"id\":{rid},\"method\":\"shutdown\"}}\n"
            );
            let _ = proc.stdin.write_all(bye.as_bytes()).await;
            let _ = proc.stdin.flush().await;
            let _ = proc.stdin.shutdown().await;
            let _ = tokio::time::timeout(Duration::from_millis(300), proc.child.wait()).await;
            let _ = proc.child.kill().await;
        }
    }
}

pub fn format_run_result(res: &PtcRunResult) -> String {
    let mut parts = Vec::new();
    if !res.stdout.trim_end().is_empty() {
        parts.push(res.stdout.trim_end().to_string());
    }
    if !res.stderr.trim_end().is_empty() {
        parts.push(format!("[stderr]\n{}", res.stderr.trim_end()));
    }
    if res.ok {
        if !res.value.is_null() {
            let val_str = match &res.value {
                Value::String(s) => s.clone(),
                other => serde_json::to_string_pretty(other).unwrap_or_else(|_| other.to_string()),
            };
            parts.push(val_str);
        }
    } else if let Some(ref err) = res.error {
        parts.push(err.trim_end().to_string());
    }
    if parts.is_empty() {
        "(run_code completed with no output)".to_string()
    } else {
        parts.join("\n")
    }
}

pub fn python_available(bin: &str) -> bool {
    std::process::Command::new(bin)
        .arg("--version")
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()
        .is_ok_and(|s| s.success())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn lazy_spawn_echo_gather_stdout_and_error() {
        if !python_available("python3") {
            return;
        }
        let mut runner = PtcRunner::new(PtcConfig::default());
        assert!(!runner.is_running(), "must be lazy before first run_code");

        // 1. Direct await tools.echo({"x": 42}) -> 42
        let res = runner
            .run_code(r#"return await tools.echo({"x": 42})"#, |name, args| async move {
                assert_eq!(name, "echo");
                Ok(args["x"].clone())
            })
            .await
            .unwrap();
        assert!(runner.is_running());
        assert!(res.ok, "err: {:?}", res.error);
        assert_eq!(res.value, json!(42));
        assert_eq!(res.calls, 1);

        // 2. Bare last expression (no explicit return) + subscript access + print capture
        let res2 = runner
            .run_code(
                r#"
print("hello ptc")
await tools["my-tool"]({"v": 99})
"#,
                |name, args| async move {
                    assert_eq!(name, "my-tool");
                    Ok(args["v"].clone())
                },
            )
            .await
            .unwrap();
        assert!(res2.ok);
        assert_eq!(res2.stdout.trim(), "hello ptc");
        assert_eq!(res2.value, json!(99));

        // 3. Concurrent asyncio.gather
        let res3 = runner
            .run_code(
                r#"
a, b = await asyncio.gather(tools.echo({"x": 10}), tools.echo({"x": 32}))
return a + b
"#,
                |_name, args| async move { Ok(args["x"].clone()) },
            )
            .await
            .unwrap();
        assert!(res3.ok);
        assert_eq!(res3.value, json!(42));
        assert_eq!(res3.calls, 2);

        // 4. ToolCallError caught inside try/except
        let res4 = runner
            .run_code(
                r#"
try:
    await tools.fail({})
    return "unexpected"
except ToolCallError as e:
    return f"{e.toolName}:{e.message}"
"#,
                |name, _args| async move { Err(format!("boom in {name}")) },
            )
            .await
            .unwrap();
        assert!(res4.ok);
        assert_eq!(res4.value, json!("fail:boom in fail"));

        runner.shutdown().await;
        assert!(!runner.is_running());
    }
}
