#!/usr/bin/env python3
"""End-to-end verification and resource benchmark suite for BS (bscode)."""

import argparse
import base64
import fcntl
import hashlib
import http.server
import json
import os
import pty
import select
import shutil
import socket
import ssl
import struct
import subprocess
import tempfile
import termios
import threading
import time

PASS = 0
FAIL = 0


def check(cond, label):
    global PASS, FAIL
    if cond:
        PASS += 1
    else:
        FAIL += 1
        print(f"FAIL: {label}")


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run_cmd(bin_path, args, env=None, cwd=None, timeout=15):
    return subprocess.run([bin_path] + args, env=env, cwd=cwd, capture_output=True, text=True, timeout=timeout)


def make_env(bs_home):
    env = dict(os.environ)
    env["BS_HOME"] = bs_home
    env["BSCODE_NO_UPDATE_CHECK"] = "1"
    for k in ("BS_PROVIDER", "BS_MODEL", "BS_PERMISSION_MODE", "BS_SANDBOX",
              "BS_SESSION_STORE", "OPENROUTER_API_KEY", "BS_OPENROUTER_API_KEY", "CI"):
        env.pop(k, None)
    return env


class MockLlmServer:
    """Local OpenAI-compatible SSE mock driving write->read->edit->bash->final."""

    def __init__(self):
        self.calls = 0
        self.lock = threading.Lock()
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path == "/v1/models":
                    body = json.dumps({"object": "list", "data": [{"id": "mock-1"}]}).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                self.send_response(404)
                self.end_headers()

            def do_POST(self):
                n = int(self.headers.get("Content-Length", "0"))
                req = json.loads((self.rfile.read(n) if n > 0 else b"{}").decode("utf-8", errors="replace"))
                msgs = req.get("messages", [])
                tool_msgs = [m for m in msgs if m.get("role") == "tool"]
                user_txt = " ".join(str(m.get("content", "")) for m in msgs if m.get("role") == "user")
                with outer.lock:
                    outer.calls += 1

                def tc_delta(cid, name, args):
                    return {"tool_calls": [{"index": 0, "id": cid, "type": "function",
                                            "function": {"name": name, "arguments": json.dumps(args)}}]}

                if "decline-test" in user_txt:
                    delta, fr = (tc_delta("call_dec", "write", {"path": "dec.txt", "content": "x"}), "tool_calls") if not tool_msgs else ({"content": "declined"}, "stop")
                else:
                    step = len(tool_msgs)
                    if step == 0:
                        delta, fr = tc_delta("c1", "write", {"path": "e2e_file.txt", "content": "alpha\nbeta\n"}), "tool_calls"
                    elif step == 1:
                        delta, fr = tc_delta("c2", "read", {"path": "e2e_file.txt", "offset": 1, "limit": 10}), "tool_calls"
                    elif step == 2:
                        delta, fr = tc_delta("c3", "edit", {"path": "e2e_file.txt", "old_string": "beta", "new_string": "gamma"}), "tool_calls"
                    elif step == 3:
                        delta, fr = tc_delta("c4", "bash", {"command": "cat e2e_file.txt"}), "tool_calls"
                    else:
                        last_out = str(tool_msgs[-1].get("content", "")).strip()
                        delta, fr = {"content": f"DONE:{last_out}"}, "stop"

                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.end_headers()
                pkt = {"id": "cmpl-1", "choices": [{"index": 0, "delta": delta, "finish_reason": fr}]}
                self.wfile.write(f"data: {json.dumps(pkt)}\n\ndata: [DONE]\n\n".encode())

            def log_message(self, *args):
                pass

        self.srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


def test_cli_parity(bin_path, root, mock_port):
    print("[1/5] CLI Parity...")
    home, proj, assets = os.path.join(root, "cli_home"), os.path.join(root, "cli_proj"), os.path.join(root, "assets")
    for d in (home, proj, assets):
        os.makedirs(d, exist_ok=True)
    env = make_env(home)

    r = run_cmd(bin_path, ["--version"], env=env)
    check(r.returncode == 0 and "BS 2.1.1" in r.stdout, "--version prints BS 2.1.1")
    r = run_cmd(bin_path, ["--help"], env=env)
    check(r.returncode == 0 and "--permission-mode" in r.stdout, "--help")
    vj = json.loads(run_cmd(bin_path, ["version", "--json"], env=env).stdout or "{}")
    check(vj.get("version") == "2.1.1" and vj.get("command") == "bscode", "version --json")

    r = run_cmd(bin_path, ["config", "show"], env=env, cwd=proj)
    cfg_j = json.loads(r.stdout or "{}")
    check(r.returncode == 0 and ("model" in cfg_j or "default_model" in cfg_j), "config show")
    check(run_cmd(bin_path, ["config", "set", "max_steps", "77"], env=env).returncode == 0, "config set")
    check(run_cmd(bin_path, ["config", "get", "max_steps"], env=env).stdout.strip() == "77", "config get")
    check(run_cmd(bin_path, ["config", "unset", "max_steps"], env=env).returncode == 0, "config unset")

    r = run_cmd(bin_path, ["config", "set", "default_model", "openrouter:proj/m", "--project"], env=env, cwd=proj)
    check(r.returncode == 0 and os.path.exists(os.path.join(proj, ".bs", "config.json")), "config set --project")
    check(run_cmd(bin_path, ["config", "get", "default_model"], env=env, cwd=proj).stdout.strip() == "proj/m", "config get --project")
    check(run_cmd(bin_path, ["config", "unset", "default_model", "--project"], env=env, cwd=proj).returncode == 0, "config unset --project")

    check(run_cmd(bin_path, ["providers", "add", "loc", "--base-url", f"http://127.0.0.1:{mock_port}/v1", "--models", "mock-1", "--no-key"], env=env).returncode == 0, "providers add")
    check("loc" in run_cmd(bin_path, ["providers", "list"], env=env).stdout, "providers list")
    check(run_cmd(bin_path, ["providers", "remove", "loc"], env=env).returncode == 0, "providers remove")
    check("poolside/laguna-s-2.1:free" in run_cmd(bin_path, ["models"], env=env).stdout, "models")

    repo = os.path.join(root, "wt_repo")
    os.makedirs(repo, exist_ok=True)
    subprocess.run(["git", "init", "-q"], cwd=repo, check=True)
    subprocess.run(["git", "config", "user.email", "t@e.st"], cwd=repo, check=True)
    subprocess.run(["git", "config", "user.name", "Test"], cwd=repo, check=True)
    open(os.path.join(repo, "f.txt"), "w").write("init\n")
    subprocess.run(["git", "add", "."], cwd=repo, check=True)
    subprocess.run(["git", "commit", "-q", "-m", "init"], cwd=repo, check=True)
    check(run_cmd(bin_path, ["worktree", "create", "wt1"], env=env, cwd=repo).returncode == 0, "worktree create")
    check("wt1" in run_cmd(bin_path, ["worktree", "list"], env=env, cwd=repo).stdout, "worktree list")
    check(run_cmd(bin_path, ["worktree", "rm", "wt1", "-f"], env=env, cwd=repo).returncode == 0, "worktree rm")

    check(run_cmd(bin_path, ["du", "--json"], env=env).returncode == 0, "du --json")
    check("hiddenPaths" in json.loads(run_cmd(bin_path, ["inspect", "--json"], env=env, cwd=proj).stdout or "{}"), "inspect --json")
    check(isinstance(json.loads(run_cmd(bin_path, ["doctor", "--json"], env=env).stdout or "null"), list), "doctor --json")
    for sh in ("bash", "zsh", "fish"):
        r = run_cmd(bin_path, ["completions", sh], env=env)
        check(r.returncode == 0 and len(r.stdout) > 100, f"completions {sh}")

    cred = json.loads(run_cmd(bin_path, ["peerd-cred"], env=env).stdout or "{}")
    check(len(cred.get("token", "")) == 64 and len(cred.get("fingerprint", "")) == 64, "peerd-cred")

    json.dump([{"tag_name": "v2.2.0", "assets": []}], open(os.path.join(assets, "releases.json"), "w"))
    uj = json.loads(run_cmd(bin_path, ["update", "--check", "--json"], env=dict(env, BSCODE_ASSETS=assets)).stdout or "{}")
    check(uj.get("update_available") is True and uj.get("latest_version") == "2.2.0", "update --check")

    check(run_cmd(bin_path, ["--no-such-flag-xyz"], env=env).returncode == 2, "exit 2 unknown flag")
    run_cmd(bin_path, ["providers", "add", "mock", "--base-url", f"http://127.0.0.1:{mock_port}/v1", "--models", "mock-1", "--no-key"], env=env)
    check(run_cmd(bin_path, ["-p", "decline-test", "--provider", "mock", "-m", "mock-1", "--permission-mode", "ask"], env=env, cwd=proj).returncode == 3, "exit 3 declined")
    check(run_cmd(bin_path, ["-p", "decline-test", "--provider", "mock", "-m", "mock-1", "--permission-mode", "ask", "--allow-declines"], env=env, cwd=proj).returncode == 0, "exit 0 --allow-declines")


def test_headless_and_interop(bin_path, baseline, root, mock_port):
    print("[2/5] Headless Agent E2E & v2.0.0 Interop...")
    home, ws = os.path.join(root, "agent_home"), os.path.join(root, "agent_ws")
    os.makedirs(home, exist_ok=True)
    os.makedirs(ws, exist_ok=True)
    env = make_env(home)
    run_cmd(bin_path, ["providers", "add", "mock", "--base-url", f"http://127.0.0.1:{mock_port}/v1", "--models", "mock-1", "--no-key"], env=env)

    common = ["-p", "run workflow", "--provider", "mock", "-m", "mock-1", "--permission-mode", "always-approve"]
    r_plain = run_cmd(bin_path, common + ["--output-format", "plain"], env=env, cwd=ws)
    check(r_plain.returncode == 0 and "DONE:alpha\ngamma" in r_plain.stdout, "headless plain multi-tool")

    trace_path = os.path.join(root, "trace.log")
    r_json = run_cmd(bin_path, common + ["--output-format", "json", "--trace-out", trace_path], env=env, cwd=ws)
    res_j = json.loads(r_json.stdout or "{}") if r_json.returncode == 0 else {}
    sid_v21 = res_j.get("sessionId", "")
    check(r_json.returncode == 0 and res_j.get("ok") is True and "DONE:" in res_j.get("text", ""), "headless json")
    check(os.path.exists(trace_path) and os.path.getsize(trace_path) > 0, "--trace-out written")

    r_stream = run_cmd(bin_path, common + ["--output-format", "streaming-json"], env=env, cwd=ws)
    lines = [json.loads(l) for l in r_stream.stdout.strip().splitlines() if l.strip()]
    check(r_stream.returncode == 0 and any(x.get("type") == "turn_done" for x in lines), "headless streaming-json")

    slist = json.loads(run_cmd(bin_path, ["sessions", "list", "--json"], env=env, cwd=ws).stdout or "[]")
    check(len(slist) >= 3 and any(s.get("id") == sid_v21 and s.get("turns", 0) >= 1 for s in slist), "sessions list + turns")
    check(run_cmd(bin_path, ["sessions", "rename", sid_v21, "E2E Title"], env=env).returncode == 0, "sessions rename")

    r_eff = run_cmd(bin_path, ["-p", "decline-test", "--provider", "mock", "-m", "mock-1", "-e", "high", "--permission-mode=ask", "--allow-declines", "--output-format", "json"], env=env, cwd=ws)
    eff_sid = json.loads(r_eff.stdout or "{}").get("sessionId", "") if r_eff.returncode == 0 else ""
    check(r_eff.returncode == 0 and bool(eff_sid) and json.loads(r_eff.stdout or "{}").get("ok") is True, "-e high & --flag=val")
    r_cont = run_cmd(bin_path, ["-p", "decline-test", "-c", "--provider", "mock", "-m", "mock-1", "--allow-declines", "--output-format", "json"], env=env, cwd=ws)
    check(r_cont.returncode == 0 and json.loads(r_cont.stdout or "{}").get("sessionId") == eff_sid, "-c resumes latest session")
    r_res0 = run_cmd(bin_path, ["-p", "decline-test", "-r", "--provider", "mock", "-m", "mock-1", "--allow-declines", "--output-format", "json"], env=env, cwd=ws)
    check(r_res0.returncode == 0 and json.loads(r_res0.stdout or "{}").get("sessionId") == eff_sid, "-r without arg resumes latest")

    if os.path.exists(baseline):
        b_items = json.loads(run_cmd(baseline, ["sessions", "list", "--json"], env=env, cwd=ws).stdout or "[]")
        check(any(s.get("id") == sid_v21 and s.get("title") == "E2E Title" for s in b_items), "v2.0.0 reads v2.1.0 session")
        r_b = run_cmd(baseline, ["-p", "hi baseline", "--provider", "mock", "-m", "mock-1", "--permission-mode", "always-approve", "--output-format", "json"], env=env, cwd=ws)
        b_sid = json.loads(r_b.stdout or "{}").get("sessionId", "")
        n_items = json.loads(run_cmd(bin_path, ["sessions", "list", "--json"], env=env, cwd=ws).stdout or "[]")
        check(bool(b_sid) and any(s.get("id") == b_sid for s in n_items), "v2.1.0 reads v2.0.0 session")
        if b_sid:
            check(run_cmd(bin_path, ["sessions", "delete", b_sid], env=env, cwd=ws).returncode == 0, "sessions delete")


def tls_https_req(port, method, path, token=None, body=None, expected_fp=None):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    conn = ctx.wrap_socket(socket.create_connection(("127.0.0.1", port), timeout=5), server_hostname="127.0.0.1")
    try:
        if expected_fp and hashlib.sha256(conn.getpeercert(binary_form=True)).hexdigest() != expected_fp:
            raise ssl.SSLError("pin mismatch")
        hdrs = [f"{method} {path} HTTP/1.1", f"Host: 127.0.0.1:{port}", "Connection: close"]
        if token:
            hdrs.append(f"Authorization: Bearer {token}")
        bbytes = body if isinstance(body, bytes) else (body.encode() if body else b"")
        if bbytes:
            hdrs += [f"Content-Length: {len(bbytes)}", "Content-Type: application/json"]
        conn.sendall(("\r\n".join(hdrs) + "\r\n\r\n").encode() + bbytes)
        resp = b""
        while chunk := conn.recv(65536):
            resp += chunk
    finally:
        conn.close()
    head, _, rbody = resp.partition(b"\r\n\r\n")
    return int(head.splitlines()[0].split()[1]), rbody


def test_peerd_e2e(bin_path, root, mock_port):
    print("[3/5] Peerd Pinned-TLS E2E...")
    home, ws = os.path.join(root, "peerd_home"), os.path.join(root, "peerd_ws")
    os.makedirs(home, exist_ok=True)
    os.makedirs(ws, exist_ok=True)
    env = make_env(home)
    run_cmd(bin_path, ["providers", "add", "mock", "--base-url", f"http://127.0.0.1:{mock_port}/v1", "--models", "mock-1", "--no-key"], env=env)
    run_cmd(bin_path, ["-p", "seed", "--provider", "mock", "-m", "mock-1", "--permission-mode", "always-approve"], env=env, cwd=ws)
    cred = json.loads(run_cmd(bin_path, ["peerd-cred"], env=env).stdout)
    tok, fp, port = cred["token"], cred["fingerprint"], free_port()

    proc = subprocess.Popen([bin_path, "peerd", "--bind", f"127.0.0.1:{port}"], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ready = False
        for _ in range(40):
            try:
                if tls_https_req(port, "GET", "/v1/status", expected_fp=fp)[0] == 401:
                    ready = True
                    break
            except Exception:
                time.sleep(0.1)
        check(ready, "peerd GET /v1/status 401 without Bearer")

        pin_bad = False
        try:
            tls_https_req(port, "GET", "/v1/status", token=tok, expected_fp="0" * 64)
        except ssl.SSLError:
            pin_bad = True
        check(pin_bad, "peerd rejects wrong TLS pin")

        st, body = tls_https_req(port, "GET", "/v1/status", token=tok, expected_fp=fp)
        sj = json.loads(body.decode())
        check(st == 200 and sj.get("ok") is True and sj.get("fingerprint") == fp, "peerd GET /v1/status 200")

        st, body = tls_https_req(port, "POST", "/v1/sessions/inventory", token=tok, body='{"includeTmp":true}', expected_fp=fp)
        items = json.loads(body.decode()).get("items", [])
        check(st == 200 and len(items) >= 1, "peerd POST /v1/sessions/inventory")

        if items:
            rel = items[0]["fileRel"]
            st, pbin = tls_https_req(port, "POST", "/v1/sessions/pull", token=tok, body=json.dumps({"files": [rel]}), expected_fp=fp)
            rlen = struct.unpack_from("<I", pbin, 0)[0] if len(pbin) >= 4 else 0
            pulled_rel = pbin[4:4 + rlen].decode() if rlen and len(pbin) >= 4 + rlen + 16 else ""
            flen, mtime_ms = struct.unpack_from("<QQ", pbin, 4 + rlen) if pulled_rel else (0, 0)
            fdata = pbin[4 + rlen + 16:4 + rlen + 16 + flen]
            check(st == 200 and pulled_rel == rel and len(fdata) == flen > 0, "peerd POST /v1/sessions/pull")

            push_req = {"entries": [{"fileRel": rel, "cwd": ws, "mtimeMs": mtime_ms, "dataB64": base64.b64encode(fdata).decode()}], "titles": {items[0]["id"]: "Peerd Title"}}
            st, pbody = tls_https_req(port, "POST", "/v1/sessions/push", token=tok, body=json.dumps(push_req), expected_fp=fp)
            check(st == 200 and json.loads(pbody.decode()).get("pushed", 0) >= 1, "peerd POST /v1/sessions/push")

        st, ibody = tls_https_req(port, "POST", "/v1/import", token=tok, body='{"withKeys":false}', expected_fp=fp)
        check(st == 200 and "mock" in json.loads(ibody.decode()).get("providers", {}), "peerd POST /v1/import")
        st, xbody = tls_https_req(port, "GET", f"/v1/proxy/{mock_port}/v1/models", token=tok, expected_fp=fp)
        check(st == 200 and "mock-1" in xbody.decode(), "peerd /v1/proxy/<port>/v1/models")
    finally:
        proc.terminate()
        proc.wait(timeout=5)


def read_proc_metrics(pid):
    m = {"threads": 0, "rss_anon_kb": 0, "vm_data_kb": 0, "pss_kb": 0}
    for path, cmap in ((f"/proc/{pid}/status", {"Threads:": "threads", "RssAnon:": "rss_anon_kb", "VmData:": "vm_data_kb"}),
                       (f"/proc/{pid}/smaps_rollup", {"Pss:": "pss_kb"})):
        try:
            for line in open(path):
                k = line.split()[0] if line.strip() else ""
                if k in cmap:
                    m[cmap[k]] = int(line.split()[1])
        except OSError:
            pass
    return m


def spawn_tui_pty(bin_path, env, cwd, rows=24, cols=80):
    mfd, sfd = pty.openpty()
    fcntl.ioctl(sfd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))
    proc = subprocess.Popen([bin_path], stdin=sfd, stdout=sfd, stderr=sfd, env=env, cwd=cwd,
                            preexec_fn=lambda: (os.setsid(), fcntl.ioctl(0, termios.TIOCSCTTY, 0)), close_fds=True)
    os.close(sfd)
    return proc, mfd


def drain_pty(mfd, wait_s=0.2):
    buf = b""
    dl = time.time() + wait_s
    while time.time() < dl:
        rem = max(0.01, dl - time.time())
        if select.select([mfd], [], [], min(0.05, rem))[0]:
            try:
                c = os.read(mfd, 16384)
                if not c:
                    break
                buf += c
            except OSError:
                break
    return buf


def test_tui_pty_smoke(bin_path, root):
    print("[4/5] TUI PTY Smoke...")
    home, ws = os.path.join(root, "tui_home"), os.path.join(root, "tui_ws")
    os.makedirs(os.path.join(home, "cache"), exist_ok=True)
    os.makedirs(ws, exist_ok=True)
    with open(os.path.join(home, "config.json"), "w") as f:
        json.dump({
            "providers": {
                "loc": {
                    "baseURL": "http://127.0.0.1:19999/v1",
                    "models": ["Demo-35B"],
                    "noKey": True,
                    "reasoningLevels": {"Demo-35B": ["low", "high"]},
                }
            }
        }, f)
    with open(os.path.join(home, "cache", "openrouter-models.json"), "w") as f:
        json.dump({
            "at": 1,
            "v": 2,
            "models": [
                {"id": "qwen/qwen4-35b-a3b", "context": 1048576, "vision": True, "tools": True, "free": False}
            ],
        }, f)
    proc, mfd = spawn_tui_pty(bin_path, dict(make_env(home), TERM="xterm-256color"), ws, rows=30, cols=100)
    out = b""
    try:
        out += drain_pty(mfd, 0.5)
        pm = read_proc_metrics(proc.pid)
        check(pm["threads"] == 1 and pm["pss_kb"] < 65536, f"TUI idle 1 thread & low RSS ({pm})")
        check(b"\x1b[48;2;10;10;10m" not in out, "TUI welcome avoids hardcoded black box fill")

        # 0. Direct Shift+Tab mode cycling including always-approve (no popup)
        modes_seen = []
        for _ in range(4):
            os.write(mfd, b"\x1b[Z")
            fm = drain_pty(mfd, 0.2)
            out += fm
            modes_seen.append(fm)
        check(b"Leave plan mode?" not in b"".join(modes_seen) and b"Enter always-approve?" not in b"".join(modes_seen),
              "TUI Shift+Tab cycles without confirmation popups")
        check(b"mode -> plan" in modes_seen[0] and b"mode -> auto" in modes_seen[1]
              and b"mode -> always-approve" in modes_seen[2] and b"mode -> ask" in modes_seen[3],
              "TUI Shift+Tab cycles plan -> auto -> always-approve -> ask")

        # 1. Localhost model displayed as balllvin/Demo-35B & selectable
        os.write(mfd, b"/model balllvin")
        floc = drain_pty(mfd, 0.25)
        out += floc
        check(b"balllvin/Demo-35B" in floc, "TUI /model balllvin shows localhost model as balllvin/Demo-35B")
        os.write(mfd, b"\r")
        floc2 = drain_pty(mfd, 0.25)
        out += floc2
        check(b"model -> loc:balllvin/Demo-35B" in floc2, "TUI /model Enter selects localhost model")

        # 1b. Subagent effort checks available levels on target model
        os.write(mfd, b"/subagent-effort ")
        fse = drain_pty(mfd, 0.25)
        out += fse
        check(b"low" in fse and b"high" in fse and b"xhigh" not in fse and b"max" not in fse,
              "TUI /subagent-effort dropdown restricts to model supported levels")
        os.write(mfd, b"\x15/subagent-effort max\r")
        fse2 = drain_pty(mfd, 0.25)
        out += fse2
        check(b"available: low, high" in fse2, "TUI /subagent-effort rejects unsupported effort")

        # 1c. Option-taking command fill-in & dropdowns (/mode, /variant, /max-agents)
        os.write(mfd, b"/mode ")
        fmd = drain_pty(mfd, 0.2)
        out += fmd
        check(b"always-approve" in fmd and b"dont-ask" in fmd, "TUI /mode dropdown shows options")
        os.write(mfd, b"\x15/var\r")
        fvr = drain_pty(mfd, 0.2)
        out += fvr
        check(b"nitro" in fvr and b"floor" in fvr and b"exacto" in fvr,
              "TUI partial /var Enter fills /variant and opens options")
        os.write(mfd, b"\x15/max-agents ")
        fma = drain_pty(mfd, 0.2)
        out += fma
        check(b"solo" in fma, "TUI /max-agents dropdown shows options")
        os.write(mfd, b"\x15")
        out += drain_pty(mfd, 0.1)

        # 2. Live /model search dropdown + Enter apply for cached OpenRouter model
        os.write(mfd, b"/model qwen")
        f1 = drain_pty(mfd, 0.25)
        out += f1
        check(b"qwen/qwen4-35b-a3b" in f1, "TUI /model qwen live dropdown shows cached model")
        os.write(mfd, b"\r")
        f2 = drain_pty(mfd, 0.25)
        out += f2
        check(b"model -> openrouter:qwen/qwen4-35b-a3b" in f2, "TUI /model Enter confirms new model")

        # 2. /max-agents value feedback & status bar indicator
        os.write(mfd, b"/max-agents 4\r")
        f3 = drain_pty(mfd, 0.25)
        out += f3
        check(b"max_agents -> 4" in f3 and b"agents " in f3, "TUI /max-agents 4 shows value & status bar")
        os.write(mfd, b"/max-agents off\r")
        f4 = drain_pty(mfd, 0.25)
        out += f4
        check(b"max_agents -> off (0)" in f4, "TUI /max-agents off confirms off (0)")

        # 3. Searchable /model picker modal
        os.write(mfd, b"/model\r")
        f5 = drain_pty(mfd, 0.25)
        out += f5
        check(b"Search:" in f5, "TUI /model modal has live search bar")
        os.write(mfd, b"qwen")
        f6 = drain_pty(mfd, 0.25)
        out += f6
        check(b"qwen/qwen4-35b-a3b" in f6, "TUI /model modal filters to qwen")
        os.write(mfd, b"\x1b")
        out += drain_pty(mfd, 0.15)
        os.write(mfd, b"\x1b")
        out += drain_pty(mfd, 0.15)

        os.write(mfd, b"/help\r")
        out += drain_pty(mfd, 0.25)
        os.write(mfd, b"\x1b/quit\r")
        dl = time.time() + 4.0
        while time.time() < dl:
            if select.select([mfd], [], [], 0.1)[0]:
                try:
                    c = os.read(mfd, 8192)
                    if not c:
                        break
                    out += c
                except OSError:
                    break
            elif proc.poll() is not None:
                break
    finally:
        os.close(mfd)
        rc = proc.wait(timeout=3)
    check(rc == 0 and len(out) > 100 and (b"\x1b[?1049l" in out or b"\x1b[?25h" in out), "TUI clean exit 0 & restore")


BENCH_HELPER_C = r"""
#define _GNU_SOURCE
#include <spawn.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
extern char **environ;
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pid_t pid = 0;
    if (posix_spawnp(&pid, argv[1], NULL, NULL, argv + 1, environ) != 0) return 127;
    int st = 0; struct rusage ru;
    wait4(pid, &st, 0, &ru);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
    printf("exit=%d wall_ms=%.2f maxrss_kb=%ld\n", WIFEXITED(st) ? WEXITSTATUS(st) : -1, ms, ru.ru_maxrss);
    return 0;
}
"""


def run_bench_one(helper, bin_path, args, env, cwd=None):
    r = subprocess.run([helper, bin_path] + args, env=env, cwd=cwd, capture_output=True, text=True, timeout=15)
    kv = dict(p.split("=", 1) for p in r.stdout.strip().split() if "=" in p)
    return float(kv.get("wall_ms", 0)), int(kv.get("maxrss_kb", 0))


def benchmark_binary(helper, bin_path, root, mock_port, tag):
    home, ws = os.path.join(root, f"bench_{tag}_home"), os.path.join(root, f"bench_{tag}_ws")
    os.makedirs(home, exist_ok=True)
    os.makedirs(ws, exist_ok=True)
    env = dict(make_env(home), TERM="xterm-256color")
    run_cmd(bin_path, ["providers", "add", "mock", "--base-url", f"http://127.0.0.1:{mock_port}/v1", "--models", "mock-1", "--no-key"], env=env)

    v_ms, v_rss = run_bench_one(helper, bin_path, ["--version"], env)
    _, s_rss = run_bench_one(helper, bin_path, ["sessions", "list", "--json"], env, cwd=ws)
    _, a_rss = run_bench_one(helper, bin_path, ["-p", "bench", "--provider", "mock", "-m", "mock-1", "--permission-mode", "always-approve"], env, cwd=ws)

    proc, mfd = spawn_tui_pty(bin_path, env, ws)
    time.sleep(0.5)
    tui_m = read_proc_metrics(proc.pid)
    try:
        os.write(mfd, b"/quit\r")
        proc.wait(timeout=2)
    except Exception:
        proc.kill()
        proc.wait()
    finally:
        os.close(mfd)

    pproc = subprocess.Popen([bin_path, "peerd", "--bind", f"127.0.0.1:{free_port()}"], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.4)
    peerd_m = read_proc_metrics(pproc.pid)
    pproc.terminate()
    pproc.wait(timeout=3)

    return {
        "bin_kb": f"{os.path.getsize(bin_path) / 1024.0:.0f}",
        "ver_ms": f"{v_ms:.1f}", "ver_rss_kb": str(v_rss), "sess_rss_kb": str(s_rss), "turn_rss_kb": str(a_rss),
        "tui_pss_kb": str(tui_m["pss_kb"]), "tui_anon_kb": str(tui_m["rss_anon_kb"]), "tui_thr": str(tui_m["threads"]),
        "peerd_vmd_kb": str(peerd_m["vm_data_kb"]), "peerd_pss_kb": str(peerd_m["pss_kb"]), "peerd_thr": str(peerd_m["threads"]),
    }


def test_benchmark(bin_path, baseline, root, mock_port):
    print("[5/5] Resource Benchmark Comparison...")
    hc, hb = os.path.join(root, "bench_helper.c"), os.path.join(root, "bench_helper")
    open(hc, "w").write(BENCH_HELPER_C)
    subprocess.run(["cc", "-O2", hc, "-o", hb], check=True)
    cur = benchmark_binary(hb, bin_path, root, mock_port, "new")
    base = benchmark_binary(hb, baseline, root, mock_port, "base") if os.path.exists(baseline) else None

    rows = [
        ("Binary size (KB)", "bin_kb"), ("--version wall (ms)", "ver_ms"),
        ("--version maxrss (KB)", "ver_rss_kb"), ("sessions maxrss (KB)", "sess_rss_kb"),
        ("tool-turn maxrss (KB)", "turn_rss_kb"), ("TUI idle PSS (KB)", "tui_pss_kb"),
        ("TUI idle RssAnon (KB)", "tui_anon_kb"), ("TUI idle Threads", "tui_thr"),
        ("peerd VmData (KB)", "peerd_vmd_kb"), ("peerd PSS (KB)", "peerd_pss_kb"), ("peerd Threads", "peerd_thr"),
    ]
    print(f"\n{'Metric':<24} {'Baseline':>12} {'Candidate':>12}\n" + "-" * 50)
    for label, key in rows:
        print(f"{label:<24} {(base[key] if base else 'N/A'):>12} {cur[key]:>12}")
    print()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="build/bscode")
    ap.add_argument("--baseline", default="/tmp/bscode-v2.0.0")
    args = ap.parse_args()
    args.bin = os.path.abspath(args.bin)
    if not os.path.exists(args.bin):
        print(f"ERROR: candidate binary not found: {args.bin}")
        return 1
    root = tempfile.mkdtemp(prefix="bs-e2e-")
    mock = MockLlmServer()
    try:
        test_cli_parity(args.bin, root, mock.port)
        test_headless_and_interop(args.bin, args.baseline, root, mock.port)
        test_peerd_e2e(args.bin, root, mock.port)
        test_tui_pty_smoke(args.bin, root)
        test_benchmark(args.bin, args.baseline, root, mock.port)
    finally:
        mock.close()
        shutil.rmtree(root, ignore_errors=True)
    print(f"E2E PASS: {PASS}, FAIL: {FAIL}")
    return 1 if FAIL else 0


if __name__ == "__main__":
    raise SystemExit(main())
