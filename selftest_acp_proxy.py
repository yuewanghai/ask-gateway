#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
selftest_acp_proxy.py — 用假 ACP server 验证 acp_ask_proxy 的拦截层。

不启动 doubao，只验证：
  1. session/request_permission 被 proxy 拦下，不转发给上游客户端
  2. 本地弹窗的决定被正确翻译成 optionId 回给 server
  3. 其他消息（initialize / session/new / prompt 结果）仍正常透传

用法：python3 selftest_acp_proxy.py [--backend askd|askwin]
"""

import json
import os
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PROXY = os.path.join(HERE, "acp_ask_proxy.py")

MOCK = r'''#!/usr/bin/env python3
import json, sys

def out(o):
    sys.stdout.write(json.dumps(o, ensure_ascii=False) + "\n")
    sys.stdout.flush()

sid = "mock-session-1"
prompt_id = None

for line in sys.stdin:
    line = line.strip()
    if not line:
        continue
    try:
        m = json.loads(line)
    except Exception:
        continue

    if m.get("method") == "initialize":
        out({"jsonrpc": "2.0", "id": m["id"], "result": {"protocolVersion": 1, "agentCapabilities": {}}})
    elif m.get("method") == "session/new":
        out({"jsonrpc": "2.0", "id": m["id"], "result": {"sessionId": sid}})
    elif m.get("method") == "session/prompt":
        prompt_id = m["id"]
        out({"jsonrpc": "2.0", "id": 100, "method": "session/request_permission", "params": {
            "sessionId": sid,
            "toolCall": {"toolCallId": "tc-1", "title": "写入文件", "kind": "edit",
                         "rawInput": {"path": "/tmp/mock/target.txt", "content": "hi"},
                         "locations": [{"path": "/tmp/mock/target.txt"}]},
            "options": [
                {"optionId": "allow_once", "kind": "allow_once", "name": "允许一次"},
                {"optionId": "reject_once", "kind": "reject_once", "name": "拒绝"},
            ],
        }})
    elif m.get("id") == 100 and ("result" in m or "error" in m):
        outcome = (m.get("result") or {}).get("outcome") or {}
        out({"jsonrpc": "2.0", "id": prompt_id,
             "result": {"stopReason": "end_turn", "mock_decision": outcome.get("optionId")}})
'''


def main():
    backend = "askwin"
    if "--backend" in sys.argv:
        backend = sys.argv[sys.argv.index("--backend") + 1]
    real = "--real" in sys.argv

    mock_path = tempfile.mktemp(suffix="_mock_acp.py")
    with open(mock_path, "w", encoding="utf-8") as f:
        f.write(MOCK)
    os.chmod(mock_path, 0o755)

    work = os.path.join(HERE, "_e2e_work")
    if real:
        os.makedirs(work, exist_ok=True)

    logf = os.path.join(HERE, "acp-proxy-selftest.log")
    env = dict(os.environ)
    env.update({
        "ASK_PROXY_BACKEND": backend,
        "ASK_PROXY_TIMEOUT_S": "90",
        "ASK_PROXY_LOG": logf,
    })
    if not real:
        env["ASK_PROXY_BIN"] = mock_path
        env["ASK_PROXY_NO_ISOLATE"] = "1"

    p = subprocess.Popen(
        [sys.executable, PROXY], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=open(os.path.join(HERE, "acp-proxy-selftest.err"), "w"),
        text=True, bufsize=1, env=env,
    )

    seen = {"perm": False, "prompt_result": None, "sid": None}
    done = threading.Event()

    def pump():
        for line in p.stdout:
            line = line.strip()
            if not line:
                continue
            try:
                m = json.loads(line)
            except Exception:
                continue
            if m.get("method") == "session/request_permission":
                seen["perm"] = True
            if m.get("id") == 3:
                seen["prompt_result"] = m.get("result")
                done.set()
            if m.get("id") == 2 and isinstance(m.get("result"), dict):
                seen["sid"] = m["result"].get("sessionId")

    threading.Thread(target=pump, daemon=True).start()

    def send(o):
        p.stdin.write(json.dumps(o, ensure_ascii=False) + "\n")
        p.stdin.flush()

    sid = "mock-session-1"
    send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
          "params": {"protocolVersion": 1, "clientInfo": {"name": "selftest", "version": "0.1"}}})
    time.sleep(0.6)
    send({"jsonrpc": "2.0", "id": 2, "method": "session/new",
          "params": {"cwd": work if real else "/tmp", "mcpServers": []}})
    for _ in range(60):
        if seen.get("sid"):
            break
        time.sleep(0.5)
    if real:
        sid = seen.get("sid") or ""
        print("session:", sid or "(未拿到)")
    text = ("在当前目录创建 t.txt，内容写 ok" if real else "写个文件")
    if "--prompt" in sys.argv:
        text = sys.argv[sys.argv.index("--prompt") + 1]
    send({"jsonrpc": "2.0", "id": 3, "method": "session/prompt",
          "params": {"sessionId": sid,
                     "prompt": [{"type": "text", "text": text}]}})

    done.wait(150)
    p.kill()

    ok = True
    if seen["perm"]:
        print("FAIL: 权限请求泄漏到了上游客户端")
        ok = False
    else:
        print("PASS: 权限请求被 proxy 拦下")

    if real:
        target = os.path.join(work, "t.txt")
        if os.path.isfile(target):
            print("PASS: 被放行的写操作真的落盘 -> %s" % target)
        else:
            print("FAIL: 目标文件没生成 %s" % target)
            ok = False
        if (seen["prompt_result"] or {}).get("stopReason"):
            print("PASS: prompt 正常收尾 %s" % (seen["prompt_result"] or {}).get("stopReason"))
        else:
            print("WARN: prompt 没有 stopReason %r" % (seen["prompt_result"],))
    else:
        res = seen["prompt_result"] or {}
        dec = res.get("mock_decision")
        if dec == "allow_once":
            print("PASS: 本地弹窗决定被正确回传 -> %s" % dec)
        else:
            print("FAIL: 回传的 optionId 是 %r" % dec)
            ok = False

    try:
        with open(logf, encoding="utf-8") as f:
            print("--- proxy log ---")
            print(f.read().strip())
            print("-----------------")
    except Exception:
        pass

    try:
        os.unlink(mock_path)
    except Exception:
        pass

    print("RESULT:", "OK" if ok else "BROKEN")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())