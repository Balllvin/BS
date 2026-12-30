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
import re
import select
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
import urllib.request

PASS = 0
FAIL = 0


def expected_version():
    hdr = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "src", "bs.h")
    m = re.search(r'#define\s+BS_VERSION\s+"([^"]+)"', open(hdr, encoding="utf-8").read())
    return m.group(1) if m else "2.2.1"


BS_VER = expected_version()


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
    for k in ("BS_PROVIDER", "BS_MODEL", "BS_HARNESS", "BS_PERMISSION_MODE", "BS_SANDBOX",
              "BS_SESSION_STORE", "OPENROUTER_API_KEY", "BS_OPENROUTER_API_KEY", "CI"):
        env.pop(k, None)
    return env


class MockLlmServer:
    """Local OpenAI-compatible SSE mock driving write->read->edit->bash->final."""

    def __init__(self):
        self.calls = 0
        self.last_req = None
        self.lock = threading.Lock()
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path == "/v1/last-req":
                    with outer.lock:
                        body = json.dumps(outer.last_req or {}).encode()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                if self.path == "/v1/models":
                    body = json.dumps({
                        "object": "list",
                        "data": [
                            {
                                "id": "mock-1",
                                "context_length": 262144,
                                "vision": True,
                                "input_modalities": ["text", "image", "pdf"],
                                "reasoning": {"thinks": True, "efforts": ["low", "high", "xhigh"]},
                            },
                            {
                                "id": "Demo-35B",
                                "context_length": 262144,
                                "vision": True,
                                "input_modalities": ["text", "image", "pdf"],
                                "reasoning": {"thinks": True, "efforts": ["low", "high"]},
                            },
                        ],
                    }).encode()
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
                    outer.last_req = req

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
    check(r.returncode == 0 and f"BS {BS_VER}" in r.stdout, f"--version prints BS {BS_VER}")
    r = run_cmd(bin_path, ["--help"], env=env)
    check(r.returncode == 0 and "--permission-mode" in r.stdout, "--help")
    vj = json.loads(run_cmd(bin_path, ["version", "--json"], env=env).stdout or "{}")
    check(vj.get("version") == BS_VER and vj.get("command") == "bscode", "version --json")

    r = run_cmd(bin_path, ["config", "show"], env=env, cwd=proj)
    cfg_j = json.loads(r.stdout or "{}")
    check(r.returncode == 0 and ("model" in cfg_j or "default_model" in cfg_j), "config show")
    check(cfg_j.get("compact_threshold", cfg_j.get("compactThreshold")) == 250000, "compactThreshold default 250000")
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

    json.dump([{"tag_name": "v9.9.0", "assets": []}], open(os.path.join(assets, "releases.json"), "w"))
    uj = json.loads(run_cmd(bin_path, ["update", "--check", "--json"], env=dict(env, BSCODE_ASSETS=assets)).stdout or "{}")
    check(uj.get("update_available") is True and uj.get("latest_version") == "9.9.0", "update --check")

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

    pdf_p = os.path.join(root, "sample.pdf")
    img_p = os.path.join(root, "sample.png")
    open(pdf_p, "wb").write(b"%PDF-1.4\n1 0 obj<</Type/Catalog>>endobj\n%%EOF\n")
    open(img_p, "wb").write(base64.b64decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNkYAAAAAYAAjCB0C8AAAAASUVORK5CYII="))
    r_pdf = run_cmd(bin_path, ["-p", "decline-test", "--provider", "mock", "-m", "mock-1", "-e", "x-high", "--pdf", pdf_p, "-i", img_p, "--permission-mode=ask", "--allow-declines", "--no-session", "--output-format", "json"], env=env, cwd=ws)
    check(r_pdf.returncode == 0 and json.loads(r_pdf.stdout or "{}").get("ok") is True, "headless -e x-high --pdf --image succeeds")
    last_req = json.loads(urllib.request.urlopen(f"http://127.0.0.1:{mock_port}/v1/last-req", timeout=3).read().decode())
    check(last_req.get("reasoning_effort") == "xhigh", "request payload carries reasoning_effort=xhigh")
    user_parts = next((m.get("content") for m in last_req.get("messages", []) if m.get("role") == "user" and isinstance(m.get("content"), list)), [])
    check(any(p.get("type") == "file" and str(p.get("file", {}).get("file_data", "")).startswith("data:application/pdf;base64,") for p in user_parts),
          "request payload carries base64 PDF file part")
    check(any(p.get("type") == "image_url" for p in user_parts), "request payload carries image_url part")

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

        with open(os.path.join(home, "peer-tokens.json"), "w") as f:
            json.dump({"token": tok, "fingerprint": fp, "peers": {"p1": {"token": tok, "fingerprint": fp, "url": f"https://127.0.0.1:{port}"}}}, f)
        with open(os.path.join(home, "config.json"), "r") as f:
            pcfg = json.load(f)
        pcfg["peers"] = {"p1": {"ssh": "127.0.0.1", "peerdUrl": f"https://127.0.0.1:{port}", "peerdFingerprint": fp}}
        pcfg.setdefault("providers", {})["p1-mock"] = {
            "baseURL": f"http://127.0.0.1:{mock_port}/v1",
            "models": ["mock-1"],
            "noKey": True,
            "sshTunnel": {"host": "p1", "remoteHost": "127.0.0.1", "remotePort": mock_port},
        }
        with open(os.path.join(home, "config.json"), "w") as f:
            json.dump(pcfg, f)
        r_ptun = run_cmd(bin_path, ["-p", "decline-test", "--provider", "p1-mock", "-m", "mock-1", "--permission-mode=ask", "--allow-declines", "--no-session", "--output-format", "json"], env=env, cwd=ws)
        check(r_ptun.returncode == 0 and json.loads(r_ptun.stdout or "{}").get("ok") is True, "headless turn routed over peerd-tls proxy with Bearer auth succeeds")
    finally:
        proc.terminate()
        proc.wait(timeout=5)


def read_proc_metrics(pid):
    m = {"threads": 0, "rss_anon_kb": 0, "vm_data_kb": 0, "pss_kb": 0}
    if sys.platform == "darwin":
        try:
            r_thr = subprocess.run(["ps", "-M", "-p", str(pid)], capture_output=True, text=True, timeout=3)
            lines = [ln for ln in r_thr.stdout.splitlines() if ln.strip()]
            if len(lines) > 1:
                m["threads"] = len(lines) - 1
            r_rss = subprocess.run(["ps", "-o", "rss=", "-p", str(pid)], capture_output=True, text=True, timeout=3)
            rss_s = r_rss.stdout.strip()
            if rss_s.isdigit():
                m["pss_kb"] = int(rss_s)
                m["rss_anon_kb"] = int(rss_s)
        except Exception:
            pass
        return m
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


class PtyScreen:
    """Minimal VT100/CSI cell buffer to reconstruct cell-diff TUI frames."""

    def __init__(self, rows=30, cols=100):
        self.rows = rows
        self.cols = cols
        self.r = 0
        self.c = 0
        self.grid = [[" "] * cols for _ in range(rows)]
        self._buf = ""

    def feed(self, data):
        if isinstance(data, (bytes, bytearray)):
            data = data.decode("utf-8", errors="replace")
        s = self._buf + data
        self._buf = ""
        i = 0
        n = len(s)
        while i < n:
            ch = s[i]
            if ch == "\x1b":
                if i + 1 >= n:
                    self._buf = s[i:]
                    break
                nx = s[i + 1]
                if nx == "[":
                    j = i + 2
                    while j < n and not (0x40 <= ord(s[j]) <= 0x7E):
                        j += 1
                    if j >= n:
                        self._buf = s[i:]
                        break
                    params = s[i + 2:j]
                    fin = s[j]
                    if fin in ("H", "f"):
                        parts = [int(p) if p.isdigit() else 1 for p in params.split(";")] if params else [1, 1]
                        self.r = max(0, min(self.rows - 1, (parts[0] if parts else 1) - 1))
                        self.c = max(0, min(self.cols - 1, (parts[1] if len(parts) > 1 else 1) - 1))
                    elif fin == "K":
                        for x in range(self.c, self.cols):
                            self.grid[self.r][x] = " "
                    elif fin == "J":
                        if params.startswith("2"):
                            self.grid = [[" "] * self.cols for _ in range(self.rows)]
                        else:
                            for x in range(self.c, self.cols):
                                self.grid[self.r][x] = " "
                            for y in range(self.r + 1, self.rows):
                                self.grid[y] = [" "] * self.cols
                    i = j + 1
                    continue
                if nx == "]":
                    bell = s.find("\x07", i + 2)
                    st = s.find("\x1b\\", i + 2)
                    if bell == -1 and st == -1:
                        self._buf = s[i:]
                        break
                    if bell != -1 and (st == -1 or bell < st):
                        i = bell + 1
                    else:
                        i = st + 2
                    continue
                i += 2
                continue
            if ch == "\r":
                self.c = 0
            elif ch == "\n":
                if self.r + 1 < self.rows:
                    self.r += 1
            elif ord(ch) >= 0x20 and ord(ch) != 0x7F:
                if 0 <= self.r < self.rows and 0 <= self.c < self.cols:
                    self.grid[self.r][self.c] = ch
                self.c += 1
            i += 1

    def text(self):
        return "\n".join("".join(row).rstrip() for row in self.grid)


def drain_pty(mfd, wait_s=0.2, screen=None):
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
    if screen is not None and buf:
        screen.feed(buf)
    return buf


def test_tui_pty_smoke(bin_path, root, mock_port):
    print("[4/5] TUI PTY Smoke...")
    home, ws, other_ws = os.path.join(root, "tui_home"), os.path.join(root, "tui_ws"), os.path.join(root, "tui_other_ws")
    img_dir = os.path.join(root, "img_tmp_dir")
    os.makedirs(os.path.join(home, "cache"), exist_ok=True)
    os.makedirs(ws, exist_ok=True)
    os.makedirs(other_ws, exist_ok=True)
    os.makedirs(img_dir, exist_ok=True)
    png_1x1 = base64.b64decode(
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNkYAAAAAYAAjCB0C8AAAAASUVORK5CYII="
    )
    img_path = os.path.join(img_dir, "shot 1.png")
    with open(img_path, "wb") as f:
        f.write(png_1x1)
    esc_img_path = img_path.replace(" ", "\\ ")
    pdf_path = os.path.join(img_dir, "doc 1.pdf")
    with open(pdf_path, "wb") as f:
        f.write(b"%PDF-1.4\n1 0 obj<</Type/Catalog>>endobj\n%%EOF\n")
    esc_pdf_path = pdf_path.replace(" ", "\\ ")
    with open(os.path.join(home, "config.json"), "w") as f:
        json.dump({
            "providers": {
                "loc": {
                    "baseURL": f"http://127.0.0.1:{mock_port}/v1",
                    "models": ["Demo-35B"],
                    "vision": ["Demo-35B"],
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
    env = make_env(home)
    r_seed = run_cmd(bin_path, ["-p", "decline-test", "--provider", "loc", "-m", "Demo-35B", "--permission-mode", "ask", "--allow-declines"], env=env, cwd=other_ws)
    check(r_seed.returncode == 0, "seed cross-project session for dashboard resume")

    proc, mfd = spawn_tui_pty(bin_path, dict(env, TERM="xterm-256color"), ws, rows=30, cols=100)
    scr = PtyScreen(30, 100)
    out = b""
    try:
        out += drain_pty(mfd, 0.5, scr)
        pm = read_proc_metrics(proc.pid)
        check(pm["threads"] == 1 and pm["pss_kb"] < 65536, f"TUI idle 1 thread & low RSS ({pm})")
        check(b"\x1b[48;2;10;10;10m" not in out, "TUI welcome avoids hardcoded black box fill")

        # 0. Direct Shift+Tab mode cycling including always-approve (no popup)
        modes_seen = []
        for _ in range(4):
            os.write(mfd, b"\x1b[Z")
            fm = drain_pty(mfd, 0.2, scr)
            out += fm
            modes_seen.append(fm)
        check(b"Leave plan mode?" not in b"".join(modes_seen) and b"Enter always-approve?" not in b"".join(modes_seen),
              "TUI Shift+Tab cycles without confirmation popups")
        check(b"mode -> plan" in modes_seen[0] and b"mode -> auto" in modes_seen[1]
              and b"mode -> always-approve" in modes_seen[2] and b"mode -> ask" in modes_seen[3],
              "TUI Shift+Tab cycles plan -> auto -> always-approve -> ask")

        # 1. Localhost model displayed as balllvin/Demo-35B & selectable (no provider: prefix, no [via direct])
        top_row = "".join(scr.grid[0])
        check((" SESSIONS " in top_row or " SESS " in top_row) and "[via direct]" not in top_row,
              "TUI top bar shows SESSIONS and omits [via direct]")
        os.write(mfd, b"/model balllvin")
        floc = drain_pty(mfd, 0.25, scr)
        out += floc
        check(b"balllvin/Demo-35B" in floc, "TUI /model balllvin shows localhost model as balllvin/Demo-35B")
        os.write(mfd, b"\r")
        floc2 = drain_pty(mfd, 0.25, scr)
        out += floc2
        check(b"model -> balllvin/Demo-35B" in floc2 and b"loc:balllvin" not in floc2,
              "TUI /model Enter selects localhost model without loc: prefix")

        # 1b. Subagent effort checks available levels on target model
        os.write(mfd, b"/subagent-effort ")
        fse = drain_pty(mfd, 0.25, scr)
        out += fse
        check(b"low" in fse and b"high" in fse and b"xhigh" not in fse and b"max" not in fse,
              "TUI /subagent-effort dropdown restricts to model supported levels")
        os.write(mfd, b"\x15/subagent-effort max\r")
        fse2 = drain_pty(mfd, 0.25, scr)
        out += fse2
        check(b"available: low, high" in fse2, "TUI /subagent-effort rejects unsupported effort")

        # 1c. Option-taking command fill-in & dropdowns (/mode, /variant, /max-agents)
        os.write(mfd, b"/mode ")
        fmd = drain_pty(mfd, 0.2, scr)
        out += fmd
        check(b"always-approve" in fmd and b"dont-ask" in fmd, "TUI /mode dropdown shows options")
        os.write(mfd, b"\x15/var\r")
        fvr = drain_pty(mfd, 0.2, scr)
        out += fvr
        vr_txt = scr.text()
        check("/variant" in vr_txt and "nitro" in vr_txt and "floor" in vr_txt and "exacto" in vr_txt,
              "TUI partial /var Enter fills /variant and opens options")
        os.write(mfd, b"\x15/max-agents ")
        fma = drain_pty(mfd, 0.2, scr)
        out += fma
        check(b"solo" in fma, "TUI /max-agents dropdown shows options")
        os.write(mfd, b"\x15")
        out += drain_pty(mfd, 0.1, scr)

        # 2. Live /model search dropdown + Enter apply for cached OpenRouter model
        os.write(mfd, b"/model qwen")
        f1 = drain_pty(mfd, 0.25, scr)
        out += f1
        check(b"qwen/qwen4-35b-a3b" in f1, "TUI /model qwen live dropdown shows cached model")
        os.write(mfd, b"\r")
        f2 = drain_pty(mfd, 0.25, scr)
        out += f2
        check(b"model -> openrouter:qwen/qwen4-35b-a3b" in f2, "TUI /model Enter confirms new model")

        # 2. /max-agents value feedback & status bar indicator
        os.write(mfd, b"/max-agents 4\r")
        f3 = drain_pty(mfd, 0.25, scr)
        out += f3
        check(b"max_agents -> 4" in f3 and b"agents " in f3, "TUI /max-agents 4 shows value & status bar")
        os.write(mfd, b"/max-agents off\r")
        f4 = drain_pty(mfd, 0.25, scr)
        out += f4
        check(b"max_agents -> off (0)" in f4, "TUI /max-agents off confirms off (0)")

        # 3. Searchable /model picker modal
        os.write(mfd, b"/model\r")
        f5 = drain_pty(mfd, 0.25, scr)
        out += f5
        check("/ type to filter" in scr.text(), "TUI /model modal has live search bar")
        os.write(mfd, b"qwen")
        f6 = drain_pty(mfd, 0.25, scr)
        out += f6
        check(b"qwen/qwen4-35b-a3b" in f6, "TUI /model modal filters to qwen")
        os.write(mfd, b"\x1b")
        out += drain_pty(mfd, 0.15, scr)
        os.write(mfd, b"\x1b")
        out += drain_pty(mfd, 0.15, scr)

        # 4. Top-right SESSIONS button toggle & cross-project resume (even in empty cwd)
        os.write(mfd, b"\x1b[<0;95;1M\x1b[<0;95;1m")
        fdash = drain_pty(mfd, 0.3, scr)
        out += fdash
        dash_txt = scr.text()
        check("Dashboard \u00b7 Sessions" in dash_txt and "decline-test" in dash_txt and "Resume in current folder" not in dash_txt,
              "TUI top-right SESSIONS click opens Dashboard in empty folder with cross-project sessions")
        os.write(mfd, b"\x1b[<0;95;1M\x1b[<0;95;1m")
        fdash_off = drain_pty(mfd, 0.2, scr)
        out += fdash_off
        dash_off_txt = scr.text()
        check("Dashboard \u00b7 Sessions" not in dash_off_txt and "Ctrl+F to filter sessions" not in dash_off_txt,
              "TUI second SESSIONS click toggles Dashboard off")
        os.write(mfd, b"/resume\r")
        fres_fb = drain_pty(mfd, 0.3, scr)
        out += fres_fb
        res_fb_txt = scr.text()
        check("No chats in this folder" in res_fb_txt and "decline-test" in res_fb_txt,
              "TUI /resume falls back to all folders when cwd has no chats")
        os.write(mfd, b"\x1b")
        out += drain_pty(mfd, 0.15, scr)
        os.write(mfd, b"\x1bOR")
        fdash_f3 = drain_pty(mfd, 0.25, scr)
        out += fdash_f3
        check("Dashboard" in scr.text(), "TUI F3 opens Dashboard")
        os.write(mfd, b"\x06")
        out += drain_pty(mfd, 0.1, scr)
        os.write(mfd, b"decline-test\r")
        fres = drain_pty(mfd, 0.4, scr)
        out += fres
        res_txt = scr.text()
        check("resumed session" in res_txt and "resume failed" not in res_txt, "TUI Dashboard resumes session from another folder cleanly")

        # Reset to fresh session on vision-capable localhost model in always-approve mode
        os.write(mfd, b"/new\r")
        out += drain_pty(mfd, 0.2, scr)
        os.write(mfd, b"/model balllvin\r")
        out += drain_pty(mfd, 0.2, scr)
        os.write(mfd, b"/mode always-approve\r")
        out += drain_pty(mfd, 0.2, scr)

        # 5. Image attachment via bracketed paste, unbracketed drag-drop, and typed path
        os.write(mfd, f"\x1b[200~{esc_img_path}\x1b[201~".encode())
        fimg1 = drain_pty(mfd, 0.25, scr)
        out += fimg1
        check(b"attached image" in fimg1 and b"1 image attached" in fimg1 and b"img_tmp_dir" not in fimg1,
              "TUI bracketed paste attaches image cleanly without leaking temp path")
        os.write(mfd, f"{esc_img_path} ".encode())
        fimg2 = drain_pty(mfd, 0.25, scr)
        out += fimg2
        check("2 images attached" in scr.text(), "TUI unbracketed drag-drop attaches second image")
        os.write(mfd, b"/image clear\r")
        fimg_clr = drain_pty(mfd, 0.2, scr)
        out += fimg_clr
        check(b"attachments cleared" in fimg_clr, "TUI /image clear removes pending images")

        # Slow-typed bare image path submit (must not trigger unknown command)
        for ch in (esc_img_path + "\r").encode():
            os.write(mfd, bytes([ch]))
            time.sleep(0.002)
        fimg3 = drain_pty(mfd, 0.6, scr)
        out += fimg3
        check(b"unknown command" not in fimg3 and b"[attached image]" in fimg3,
              "TUI bare image path submit attaches image instead of unknown command")

        # 5b. PDF attachment via bracketed paste, /image clear, and bare submit
        os.write(mfd, f"\x1b[200~{esc_pdf_path}\x1b[201~".encode())
        fpdf1 = drain_pty(mfd, 0.25, scr)
        out += fpdf1
        check(b"attached PDF" in fpdf1 and b"1 PDF attached" in fpdf1 and b"img_tmp_dir" not in fpdf1,
              "TUI bracketed paste attaches PDF cleanly")
        os.write(mfd, b"/image clear\r")
        out += drain_pty(mfd, 0.2, scr)
        for ch in (esc_pdf_path + "\r").encode():
            os.write(mfd, bytes([ch]))
            time.sleep(0.002)
        fpdf2 = drain_pty(mfd, 0.6, scr)
        out += fpdf2
        check(b"unknown command" not in fpdf2 and b"[attached PDF]" in fpdf2,
              "TUI bare PDF path submit attaches PDF instead of unknown command")

        # 6. Prompt box cursor, Ctrl+A/End, Ctrl+E thinking toggle, Up/Down multiline + bottom, Option word edit, SGR click
        os.write(mfd, b"alpha beta\x01X \x1b[F Z\r")
        fcur1 = drain_pty(mfd, 0.6, scr)
        out += fcur1
        check(b"X alpha beta Z" in fcur1 and b"expanded blocks" not in fcur1 and b"collapsed blocks" not in fcur1,
              "TUI Ctrl+A and End edit line without toggling blocks")
        os.write(mfd, b"\x05")
        fce1 = drain_pty(mfd, 0.2, scr)
        ce1_txt = scr.text()
        os.write(mfd, b"\x05")
        fce2 = drain_pty(mfd, 0.2, scr)
        ce2_txt = scr.text()
        out += fce1 + fce2
        check("thinking expanded" in ce1_txt and "thinking collapsed" in ce2_txt,
              "TUI Ctrl+E toggles thinking expanded/collapsed")

        os.write(mfd, b"line1\x1b\rline2\x1b\rline3")
        out += drain_pty(mfd, 0.15)
        os.write(mfd, b"\x1b[A\x1b[A\x1b[B\x1b[B\x1b[B!\r")
        fcur2 = drain_pty(mfd, 0.6)
        out += fcur2
        check(b"line3!" in fcur2, "TUI Up/Down navigates prompt lines and Down reaches bottom")

        os.write(mfd, b"hello world\x1bbmy \x1bf\x1b\x7f\x15")
        fword = drain_pty(mfd, 0.2)
        out += fword
        check(b"stashed draft" not in fword, "TUI Option+Left/Right/Backspace does not trigger Esc stash")

        os.write(mfd, b"abcdef")
        out += drain_pty(mfd, 0.15)
        # Click column 7 on prompt input row (row 28 for 1-line prompt in 30-row terminal)
        os.write(mfd, b"\x1b[<0;7;28M\x1b[<0;7;28m*\r")
        fclk = drain_pty(mfd, 0.6)
        out += fclk
        check(b"ab*cdef" in fclk, "TUI SGR mouse click in prompt box positions cursor accurately")

        # 7. /changelog works from workspace lacking CHANGELOG.md
        os.write(mfd, b"/changelog\r")
        fchg = drain_pty(mfd, 0.25)
        out += fchg
        check(f"v{BS_VER}".encode() in fchg or b"v2.2.0" in fchg, "TUI /changelog displays release notes from any folder")

        os.write(mfd, b"\x1b/help\r")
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

    # 8. Dashboard works with zero saved sessions globally
    empty_home, empty_ws = os.path.join(root, "tui_empty_home"), os.path.join(root, "tui_empty_ws")
    os.makedirs(empty_home, exist_ok=True)
    os.makedirs(empty_ws, exist_ok=True)
    proc_e, mfd_e = spawn_tui_pty(bin_path, dict(make_env(empty_home), TERM="xterm-256color"), empty_ws, rows=30, cols=100)
    scr_e = PtyScreen(30, 100)
    try:
        drain_pty(mfd_e, 0.4, scr_e)
        os.write(mfd_e, b"\x1bOR")
        drain_pty(mfd_e, 0.3, scr_e)
        empty_txt = scr_e.text()
        check("Dashboard \u00b7 Sessions" in empty_txt and "+ New session" in empty_txt,
              "TUI Dashboard works when zero sessions exist globally")
        os.write(mfd_e, b"\r")
        drain_pty(mfd_e, 0.15)
        os.write(mfd_e, b"/quit\r")
        drain_pty(mfd_e, 0.4)
    finally:
        os.close(mfd_e)
        rc_e = proc_e.wait(timeout=3)
    check(rc_e == 0, "TUI empty-global-sessions clean exit 0")

    # 9. /resume restores failed-turn error notice + queued prompts in UI
    q_ws = os.path.join(root, "tui_q_ws")
    q_store = os.path.join(root, "tui_q_store")
    os.makedirs(q_ws, exist_ok=True)
    os.makedirs(q_store, exist_ok=True)
    q_env = dict(make_env(home), TERM="xterm-256color", BS_SESSION_STORE=q_store)
    r_qs = run_cmd(bin_path, ["-p", "decline-test", "--provider", "loc", "-m", "Demo-35B",
                              "--permission-mode", "ask", "--output-format", "json"], env=q_env, cwd=q_ws)
    q_sid = json.loads(r_qs.stdout or "{}").get("sessionId", "")
    sfile = None
    for dp, _, fns in os.walk(q_store):
        if os.path.basename(dp) == q_sid and "session.v4.jsonl.zstd" in fns:
            sfile = os.path.join(dp, "session.v4.jsonl.zstd")
            break
    if sfile and shutil.which("zstd"):
        ev1 = json.dumps({"type": "turn/end", "seq": 99, "time": 1, "data": {"turn": 9, "reason": {"kind": "error", "code": "PROVIDER_ERROR", "message": "e2e resumed error"}}})
        ev2 = json.dumps({"type": "session/queue", "seq": 100, "time": 2, "data": {"items": ["resumed queued task"]}})
        z1 = subprocess.run(["zstd", "-q", "-c"], input=(ev1 + "\n").encode(), capture_output=True).stdout
        z2 = subprocess.run(["zstd", "-q", "-c"], input=(ev2 + "\n").encode(), capture_output=True).stdout
        with open(sfile, "ab") as sf:
            sf.write(z1 + z2)
        proc_q, mfd_q = spawn_tui_pty(bin_path, q_env, q_ws, rows=24, cols=100)
        try:
            fq = drain_pty(mfd_q, 0.5)
            os.write(mfd_q, b"/resume\r")
            fq += drain_pty(mfd_q, 0.3)
            os.write(mfd_q, b"\r")
            fq += drain_pty(mfd_q, 0.4)
            check(b"e2e resumed error" in fq and b"resumed queued task" in fq,
                  "TUI /resume restores error notice and queued prompt bar")
            os.write(mfd_q, b"/quit\r")
            drain_pty(mfd_q, 0.3)
        finally:
            os.close(mfd_q)
            proc_q.wait(timeout=3)
    else:
        check(bool(sfile), "TUI /resume locates seeded session store file")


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


def test_harnesses_e2e(bin_path, root, mock_port):
    print("[Harnesses] CLI, Headless & TUI E2E...")
    home, proj = os.path.join(root, "harness_home"), os.path.join(root, "harness_proj")
    os.makedirs(home, exist_ok=True)
    os.makedirs(proj, exist_ok=True)
    env = make_env(home)
    cfg_path = os.path.join(home, "config.json")
    proj_cfg_path = os.path.join(proj, ".bs", "config.json")

    run_cmd(bin_path, ["providers", "add", "mock", "--base-url", f"http://127.0.0.1:{mock_port}/v1", "--models", "mock-1", "--no-key"], env=env)

    # 1. list / list --json / doctor --json
    rl = run_cmd(bin_path, ["harness", "list"], env=env, cwd=proj)
    check(rl.returncode == 0 and "* native" in rl.stdout and "codex" in rl.stdout, "harness list shows active native & builtins")
    rj = json.loads(run_cmd(bin_path, ["harness", "list", "--json"], env=env, cwd=proj).stdout or "[]")
    names = {x.get("name"): x for x in rj if isinstance(x, dict)}
    check(set(("native", "pi", "oppi", "omp", "codex")).issubset(names.keys()) and names.get("native", {}).get("active") is True,
          "harness list --json contains builtins with active native")
    rd = json.loads(run_cmd(bin_path, ["harness", "doctor", "--json"], env=env, cwd=proj).stdout or "[]")
    dnames = {x.get("name"): x for x in rd if isinstance(x, dict)}
    check(dnames.get("native", {}).get("ready") is True and dnames.get("native", {}).get("detail") == "built-in",
          "harness doctor --json probes native built-in ready")

    # 2. Write mock pi-rpc and codex-rpc scripts
    mock_pi = os.path.join(root, "e2e_mock_pi.py")
    with open(mock_pi, "w", encoding="utf-8") as f:
        f.write(
            "#!/usr/bin/env python3\n"
            "import json, os, sys\n"
            "for raw in sys.stdin:\n"
            "    raw = raw.strip()\n"
            "    if not raw:\n"
            "        continue\n"
            "    msg = json.loads(raw)\n"
            "    if msg.get('type') == 'prompt':\n"
            "        rid = msg.get('id', '')\n"
            "        txt = f\"mypi-ok env={os.environ.get('TEST_ENV', '')} prompt={msg.get('message', '')}\"\n"
            "        sys.stdout.write(json.dumps({'type': 'response', 'id': rid, 'success': True}) + '\\n')\n"
            "        sys.stdout.write(json.dumps({'type': 'message_update', 'assistantMessageEvent': {'type': 'text_delta', 'delta': txt}}) + '\\n')\n"
            "        sys.stdout.write(json.dumps({'type': 'message_end', 'message': {'role': 'assistant', 'stopReason': 'stop', 'content': [{'type': 'text', 'text': txt}]}}) + '\\n')\n"
            "        sys.stdout.write(json.dumps({'type': 'agent_settled'}) + '\\n')\n"
            "        sys.stdout.flush()\n"
        )
    os.chmod(mock_pi, 0o755)

    mock_codex = os.path.join(root, "e2e_mock_codex.py")
    with open(mock_codex, "w", encoding="utf-8") as f:
        f.write(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for raw in sys.stdin:\n"
            "    raw = raw.strip()\n"
            "    if not raw:\n"
            "        continue\n"
            "    msg = json.loads(raw)\n"
            "    m, mid, params = msg.get('method', ''), msg.get('id'), msg.get('params') or {}\n"
            "    if m == 'initialize':\n"
            "        emit({'id': mid, 'result': {}})\n"
            "    elif m == 'thread/start':\n"
            "        emit({'id': mid, 'result': {'thread': {'id': 'e2e-thr-1'}, 'model': 'e2e-codex'}})\n"
            "    elif m == 'turn/start':\n"
            "        prompt = params['input'][0]['text']\n"
            "        emit({'id': mid, 'result': {'turn': {'id': 'e2e-turn-1'}}})\n"
            "        emit({'method': 'item/agentMessage/delta', 'params': {'delta': f'mycodex-ok prompt={prompt}'}})\n"
            "        emit({'method': 'turn/completed', 'params': {'turn': {'id': 'e2e-turn-1', 'status': 'completed'}}})\n"
        )
    os.chmod(mock_codex, 0o755)

    # 3. harness add mypi + persist + run headless json with TEST_ENV=ok
    r_add = run_cmd(bin_path, ["harness", "add", "mypi", "--protocol", "pi-rpc", "--cmd", mock_pi,
                               "--env", "TEST_ENV=ok", "--desc", "mock"], env=env, cwd=proj)
    check(r_add.returncode == 0, "harness add mypi succeeds")
    ucfg = json.loads(open(cfg_path, encoding="utf-8").read())
    hp = ucfg.get("harnesses", {}).get("mypi", {})
    check(hp.get("protocol") == "pi-rpc" and hp.get("command") == mock_pi
          and hp.get("env", {}).get("TEST_ENV") == "ok" and hp.get("description") == "mock",
          "harness add mypi persists config.json fields")
    rj2 = json.loads(run_cmd(bin_path, ["harness", "list", "--json"], env=env, cwd=proj).stdout or "[]")
    check(any(x.get("name") == "mypi" and x.get("protocol") == "pi-rpc" for x in rj2),
          "mypi appears in harness list --json")
    r_mypi = run_cmd(bin_path, ["-p", "--harness", "mypi", "--no-session", "--output-format", "json", "hello"], env=env, cwd=proj)
    j_mypi = json.loads(r_mypi.stdout or "{}") if r_mypi.returncode == 0 else {}
    check(r_mypi.returncode == 0 and j_mypi.get("ok") is True and j_mypi.get("harness") == "mypi"
          and j_mypi.get("text") == "mypi-ok env=ok prompt=hello",
          "headless -p --harness mypi returns ok, harness=mypi, TEST_ENV=ok")

    # 4. Pinning precedence: user -> project -> --harness CLI -> invalid exit 2
    check(run_cmd(bin_path, ["harness", "use", "mypi"], env=env, cwd=proj).returncode == 0, "harness use mypi (user)")
    check(json.loads(open(cfg_path, encoding="utf-8").read()).get("harness") == "mypi", "user config.json pinned to mypi")
    r_pin_u = run_cmd(bin_path, ["-p", "--no-session", "--output-format", "json", "pin-user"], env=env, cwd=root)
    j_pin_u = json.loads(r_pin_u.stdout or "{}") if r_pin_u.returncode == 0 else {}
    check(r_pin_u.returncode == 0 and j_pin_u.get("harness") == "mypi" and j_pin_u.get("text") == "mypi-ok env=ok prompt=pin-user",
          "user pin routes headless turn to mypi")

    check(run_cmd(bin_path, ["harness", "use", "native", "--project"], env=env, cwd=proj).returncode == 0,
          "harness use native --project")
    check(json.loads(open(cfg_path, encoding="utf-8").read()).get("harness") == "mypi",
          "project pin does not modify user config.json")
    check(json.loads(open(proj_cfg_path, encoding="utf-8").read()).get("harness") == "native",
          "project .bs/config.json pins native")
    r_pin_p = run_cmd(bin_path, ["-p", "--provider", "mock", "-m", "mock-1", "--permission-mode", "ask",
                                 "--allow-declines", "--no-session", "--output-format", "json", "decline-test"], env=env, cwd=proj)
    j_pin_p = json.loads(r_pin_p.stdout or "{}") if r_pin_p.returncode == 0 else {}
    check(r_pin_p.returncode == 0 and j_pin_p.get("ok") is True and j_pin_p.get("harness") == "native",
          "project pin overrides user pin to native")

    r_ovr = run_cmd(bin_path, ["-p", "--harness", "mypi", "--no-session", "--output-format", "json", "cli-ovr"], env=env, cwd=proj)
    j_ovr = json.loads(r_ovr.stdout or "{}") if r_ovr.returncode == 0 else {}
    check(r_ovr.returncode == 0 and j_ovr.get("harness") == "mypi" and j_ovr.get("text") == "mypi-ok env=ok prompt=cli-ovr",
          "--harness overrides both user and project pins")

    r_bad = run_cmd(bin_path, ["-p", "--harness", "nonexistent", "x"], env=env, cwd=proj)
    check(r_bad.returncode == 2 and "unknown harness" in r_bad.stderr, "invalid --harness exits 2")

    # 5. harness add mycodex + headless json run
    check(run_cmd(bin_path, ["harness", "add", "mycodex", "--protocol", "codex-rpc", "--cmd", mock_codex], env=env, cwd=proj).returncode == 0,
          "harness add mycodex succeeds")
    r_cx = run_cmd(bin_path, ["-p", "--harness", "mycodex", "--no-session", "--output-format", "json", "hi"], env=env, cwd=proj)
    j_cx = json.loads(r_cx.stdout or "{}") if r_cx.returncode == 0 else {}
    check(r_cx.returncode == 0 and j_cx.get("ok") is True and j_cx.get("harness") == "mycodex"
          and j_cx.get("text") == "mycodex-ok prompt=hi",
          "headless -p --harness mycodex returns ok and harness=mycodex")

    # 6. PTY TUI smoke: harness pill on top bar + /harness picker shows Scope: and mypi
    if hasattr(pty, "openpty"):
        mfd, sfd = pty.openpty()
        fcntl.ioctl(sfd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
        proc_h = subprocess.Popen(
            [bin_path, "--harness", "mypi"],
            stdin=sfd, stdout=sfd, stderr=sfd,
            env=dict(env, TERM="xterm-256color"), cwd=proj,
            preexec_fn=lambda: (os.setsid(), fcntl.ioctl(0, termios.TIOCSCTTY, 0)),
            close_fds=True,
        )
        os.close(sfd)
        try:
            f_top = drain_pty(mfd, 0.5)
            check(b" mypi " in f_top, "TUI --harness mypi shows mypi pill on top bar")
            os.write(mfd, b"/harness\r")
            f_pick = drain_pty(mfd, 0.3)
            check(b"Scope:" in f_pick and b"mypi" in f_pick, "TUI /harness picker shows Scope: and mypi")
            os.write(mfd, b"\x1b")
            drain_pty(mfd, 0.15)
            os.write(mfd, b"/quit\r")
            drain_pty(mfd, 0.3)
        finally:
            os.close(mfd)
            rc_h = proc_h.wait(timeout=3)
        check(rc_h == 0, "TUI --harness mypi clean exit 0")

    # 7. harness remove mypi resets active user harness to native, removing last drops "harnesses"
    check(run_cmd(bin_path, ["harness", "remove", "mypi"], env=env, cwd=proj).returncode == 0, "harness remove mypi")
    ucfg_after = json.loads(open(cfg_path, encoding="utf-8").read())
    check(ucfg_after.get("harness") == "native" and "mypi" not in ucfg_after.get("harnesses", {}),
          "harness remove mypi resets active harness to native and removes entry")
    check(run_cmd(bin_path, ["harness", "remove", "mycodex"], env=env, cwd=proj).returncode == 0, "harness remove mycodex")
    ucfg_empty = json.loads(open(cfg_path, encoding="utf-8").read())
    check("harnesses" not in ucfg_empty, "removing last custom harness drops harnesses key from config.json")

    # 8. Phase 2: harness init / list --json / test --json / -p / PTY badge
    r_init = run_cmd(bin_path, ["harness", "init", "myplug", "--color", "teal", "--reasoning", "drawer", "--badge", "MP"], env=env, cwd=proj)
    check(r_init.returncode == 0, "harness init myplug exits 0")
    plug_dir = os.path.join(home, "harnesses", "myplug")
    plug_manifest = os.path.join(plug_dir, "harness.json")
    plug_adapter = os.path.join(plug_dir, "adapter.py")
    check(os.path.isfile(plug_manifest) and os.path.isfile(plug_adapter) and os.access(plug_adapter, os.X_OK),
          "harness init creates harness.json and executable adapter.py")

    r_init_dup = run_cmd(bin_path, ["harness", "init", "myplug"], env=env, cwd=proj)
    check(r_init_dup.returncode != 0, "harness init refuses overwrite without --force")

    r_list_p = run_cmd(bin_path, ["harness", "list", "--json"], env=env, cwd=proj)
    rj_p = json.loads(r_list_p.stdout or "[]") if r_list_p.returncode == 0 else []
    mp_entry = next((x for x in rj_p if isinstance(x, dict) and x.get("name") == "myplug"), {})
    mp_ui = mp_entry.get("ui") or {}
    check(mp_entry.get("protocol") == "bs-jsonl" and mp_entry.get("source") == "plugin"
          and mp_ui.get("badge") == "MP" and mp_ui.get("color") == "teal" and mp_ui.get("reasoning") == "drawer",
          "harness list --json exposes myplug plugin metadata and ui fields")

    r_test_p = run_cmd(bin_path, ["harness", "test", "myplug", "--json"], env=env, cwd=proj)
    j_test_p = json.loads(r_test_p.stdout or "{}") if r_test_p.returncode == 0 else {}
    caps = set(j_test_p.get("capabilities") or [])
    check(r_test_p.returncode == 0 and j_test_p.get("ok") is True
          and {"thinking", "delta", "tool", "stats", "done"}.issubset(caps),
          "harness test myplug --json passes with required capabilities")

    r_run_p = run_cmd(bin_path, ["--harness", "myplug", "--reasoning", "drawer", "-p", "hello plugin"], env=env, cwd=proj)
    check(r_run_p.returncode == 0 and "echo: hello plugin" in r_run_p.stdout,
          "bscode --harness myplug --reasoning drawer -p outputs expected plugin text")

    if hasattr(pty, "openpty"):
        mfd, sfd = pty.openpty()
        fcntl.ioctl(sfd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
        proc_mp = subprocess.Popen(
            [bin_path, "--harness", "myplug", "--no-alt-screen"],
            stdin=sfd, stdout=sfd, stderr=sfd,
            env=dict(env, TERM="xterm-256color"), cwd=proj,
            preexec_fn=lambda: (os.setsid(), fcntl.ioctl(0, termios.TIOCSCTTY, 0)),
            close_fds=True,
        )
        os.close(sfd)
        try:
            f_mp = drain_pty(mfd, 0.5)
            check(b" MP " in f_mp, "TUI --harness myplug --no-alt-screen renders MP badge in top bar")
            os.write(mfd, b"/quit\r")
            drain_pty(mfd, 0.3)
        finally:
            os.close(mfd)
            rc_mp = proc_mp.wait(timeout=3)
        check(rc_mp == 0, "TUI --harness myplug clean exit 0")


def test_harness_lora_e2e(bin_path, root, mock_port):
    print("[LoRA] Per-Harness LoRA CLI, Headless & TUI E2E...")
    home, proj = os.path.join(root, "lora_home"), os.path.join(root, "lora_proj")
    os.makedirs(home, exist_ok=True)
    os.makedirs(proj, exist_ok=True)
    env = make_env(home)
    proj_cfg_path = os.path.join(proj, ".bs", "config.json")

    check(run_cmd(bin_path, ["providers", "add", "loc", "--base-url", f"http://127.0.0.1:{mock_port}/v1",
                             "--models", "Demo-35B", "--no-key"], env=env, cwd=proj).returncode == 0,
          "lora e2e providers add loc")
    check(run_cmd(bin_path, ["config", "set", "default_model", "loc:Demo-35B"], env=env, cwd=proj).returncode == 0,
          "lora e2e set default_model loc:Demo-35B")

    r_init = run_cmd(bin_path, ["harness", "init", "mylora", "--lora", "coder"], env=env, cwd=proj)
    check(r_init.returncode == 0, "harness init mylora --lora coder exits 0")
    r_lora = run_cmd(bin_path, ["harness", "lora", "mylora"], env=env, cwd=proj)
    check(r_lora.returncode == 0 and "coder" in r_lora.stdout and "Demo-35B:coder" in r_lora.stdout,
          "harness lora mylora shows coder and Demo-35B:coder")

    check(run_cmd(bin_path, ["harness", "lora", "mylora", "custom", "--project"], env=env, cwd=proj).returncode == 0,
          "harness lora mylora custom --project exits 0")
    pcfg = json.loads(open(proj_cfg_path, encoding="utf-8").read())
    check(pcfg.get("harnessLoras", {}).get("mylora") == "custom",
          "harness lora --project writes harnessLoras in .bs/config.json")
    j_proj = json.loads(run_cmd(bin_path, ["harness", "lora", "mylora", "--json"], env=env, cwd=proj).stdout or "{}")
    check(j_proj.get("lora") == "coder" and j_proj.get("override") == "custom"
          and j_proj.get("effective_lora") == "custom" and j_proj.get("effective_model") == "Demo-35B:custom",
          "harness lora mylora --json reflects project override")

    r_list = json.loads(run_cmd(bin_path, ["harness", "list", "--json"], env=env, cwd=proj).stdout or "[]")
    ml_row = next((x for x in r_list if isinstance(x, dict) and x.get("name") == "mylora"), {})
    check(ml_row.get("lora") == "coder" and ml_row.get("effective_lora") == "custom"
          and ml_row.get("effective_model") == "Demo-35B:custom",
          "harness list --json reports lora, effective_lora, effective_model")

    check(run_cmd(bin_path, ["harness", "lora", "mylora", "clear", "--project"], env=env, cwd=proj).returncode == 0,
          "harness lora mylora clear --project exits 0")
    j_clr = json.loads(run_cmd(bin_path, ["harness", "lora", "mylora", "--json"], env=env, cwd=proj).stdout or "{}")
    check(j_clr.get("lora") == "coder" and j_clr.get("effective_lora") == "coder"
          and j_clr.get("effective_model") == "Demo-35B:coder",
          "harness lora clear --project reverts to manifest lora")

    r_ovr = run_cmd(bin_path, ["--harness", "mylora", "--lora", "override", "-p", "hi", "--output-format", "json"],
                    env=env, cwd=proj)
    j_ovr = json.loads(r_ovr.stdout or "{}") if r_ovr.returncode == 0 else {}
    check(r_ovr.returncode == 0 and j_ovr.get("ok") is True and j_ovr.get("baseModel") == "Demo-35B"
          and j_ovr.get("lora") == "override" and j_ovr.get("model") == "Demo-35B:override",
          "headless --harness mylora --lora override emits baseModel, lora, model")

    # PTY top-bar smoke: adapted model displays and updates on /harness switch
    check(run_cmd(bin_path, ["harness", "init", "myother", "--lora", "alt"], env=env, cwd=proj).returncode == 0,
          "harness init myother --lora alt exits 0")
    if hasattr(pty, "openpty"):
        mfd, sfd = pty.openpty()
        fcntl.ioctl(sfd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 120, 0, 0))
        proc_l = subprocess.Popen(
            [bin_path, "--harness", "mylora"],
            stdin=sfd, stdout=sfd, stderr=sfd,
            env=dict(env, TERM="xterm-256color"), cwd=proj,
            preexec_fn=lambda: (os.setsid(), fcntl.ioctl(0, termios.TIOCSCTTY, 0)),
            close_fds=True,
        )
        os.close(sfd)
        scr_l = PtyScreen(30, 120)
        try:
            drain_pty(mfd, 0.5, scr_l)
            check("balllvin/Demo-35B:coder" in scr_l.text().splitlines()[0],
                  "TUI top bar displays adapted model for mylora")
            os.write(mfd, b"/harness myother --session\r")
            drain_pty(mfd, 0.35, scr_l)
            check("balllvin/Demo-35B:alt" in scr_l.text().splitlines()[0],
                  "TUI top bar updates adapted model on /harness switch")
            os.write(mfd, b"/quit\r")
            drain_pty(mfd, 0.3)
        finally:
            os.close(mfd)
            rc_l = proc_l.wait(timeout=3)
        check(rc_l == 0, "TUI --harness mylora clean exit 0")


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
        test_tui_pty_smoke(args.bin, root, mock.port)
        test_harnesses_e2e(args.bin, root, mock.port)
        test_harness_lora_e2e(args.bin, root, mock.port)
        test_benchmark(args.bin, args.baseline, root, mock.port)
    finally:
        mock.close()
        shutil.rmtree(root, ignore_errors=True)
    print(f"E2E PASS: {PASS}, FAIL: {FAIL}")
    return 1 if FAIL else 0


if __name__ == "__main__":
    raise SystemExit(main())
