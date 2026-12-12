#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
acp-ask-proxy — ACP 中间人：把 doubao 的权限确认搬回本机桌面。

用法：
    acp_ask_proxy.py                 # 等价于 doubao acp serve
    acp_ask_proxy.py -- --model Auto # 透传 doubao 参数

夹在「ACP 客户端」与「doubao acp serve」之间：
    server 发出的 session/request_permission 被拦下，转成本机 askd 弹窗，
    由人点选；其余 JSON-RPC 消息原样双向透传。
    上游客户端不会收到这条请求，也就不会在远端网页上再弹一次。

环境变量：
    ASK_PROXY_BIN                  doubao 可执行文件
    ASK_PROXY_ASK                  askd 可执行文件
    ASK_PROXY_TIMEOUT_S            弹窗超时秒数，默认 90
    ASK_PROXY_ON_TIMEOUT           reject（默认）/ allow
    ASK_PROXY_BACKEND              askd（默认）/ askwin（自测，自动点第一项）
    ASK_PROXY_KEY                  kind（默认）/ path
    ASK_PROXY_LOG                  日志路径
"""

import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_BIN = os.path.expanduser("~/.local/share/doubao_cli/app/current/doubao")
LOG_PATH = os.environ.get("ASK_PROXY_LOG") or os.path.expanduser(
    "~/.local/share/ask-gateway/acp-proxy.log"
)

_log_lock = threading.Lock()
_write_lock = threading.Lock()


def log(msg):
    line = "%s %s\n" % (time.strftime("%Y-%m-%dT%H:%M:%S"), msg)
    with _log_lock:
        try:
            os.makedirs(os.path.dirname(LOG_PATH), exist_ok=True)
            with open(LOG_PATH, "a", encoding="utf-8") as f:
                f.write(line)
        except Exception:
            pass


def find_askd():
    env = os.environ.get("ASK_PROXY_ASK")
    if env and os.path.isfile(env) and os.access(env, os.X_OK):
        return env
    local = os.path.join(HERE, "askd")
    if os.path.isfile(local) and os.access(local, os.X_OK):
        return local
    return shutil.which("askd")


# ---------------------------------------------------------------- 后端：askd

def ask_via_askd(req, timeout_s):
    agw = find_askd()
    if not agw:
        return None, "no-askd"
    try:
        p = subprocess.run(
            [agw, "--send", "-"],
            input=json.dumps(req, ensure_ascii=False),
            capture_output=True, text=True, timeout=timeout_s + 30,
            env=dict(os.environ, ASK_ORIGIN="cli"),
        )
    except subprocess.TimeoutExpired:
        return None, "askd-timeout"
    if p.returncode == 4:
        return None, "daemon-down"
    lines = [x for x in (p.stdout or "").splitlines() if x.strip()]
    if not lines:
        return None, "empty(rc=%d)" % p.returncode
    try:
        ans = json.loads(lines[-1])
    except Exception:
        return None, "bad-json"
    return ans, "rc=%d" % p.returncode


# ------------------------------------------------------------- 后端：askwin

def ask_via_askwin(req, timeout_s):
    """自测用：直接拉起 askwin，自动点第一个选项，不需要人。"""
    binpath = os.path.join(HERE, "askwin")
    if not os.path.isfile(binpath):
        return None, "no-askwin"
    rq = tempfile.mktemp(suffix=".json")
    an = tempfile.mktemp(suffix=".json")
    with open(rq, "w", encoding="utf-8") as f:
        json.dump(req, f, ensure_ascii=False)
    env = dict(os.environ, ASK_SELFTEST="1", ASK_REVOKE_MS="0", ASK_IGNORE_IDLE="1")
    try:
        subprocess.run(
            [binpath, rq, an, "--timeout", str(timeout_s), "--selftest"],
            env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            timeout=timeout_s + 30,
        )
        with open(an, encoding="utf-8") as f:
            return json.load(f), "askwin"
    except Exception as e:
        return None, "askwin-fail:%s" % e
    finally:
        for p in (rq, an):
            try:
                os.unlink(p)
            except Exception:
                pass


# ------------------------------------------------------------------ 请求构造

KIND_TEXT = {
    "read":    ("读取文件", "只读取内容，不改动任何东西。", "yes"),
    "edit":    ("修改文件", "写回文件内容，原内容会被覆盖。", "partial"),
    "write":   ("写入文件", "新建或覆盖目标文件。", "partial"),
    "execute": ("执行命令", "在本机跑一条命令，影响范围取决于命令本身。", "partial"),
    "fetch":   ("访问网络", "向外部地址发起请求。", "yes"),
    "search":  ("检索内容", "只读检索，不改动任何东西。", "yes"),
    "think":   ("内部推理", "不触碰本机任何资源。", "yes"),
}


def pick_option(options, want):
    """在 server 给的 options 里挑一个 id。want=allow|reject"""
    cands = []
    for o in options or []:
        if not isinstance(o, dict):
            continue
        oid = o.get("optionId") or ""
        kind = (o.get("kind") or "").lower()
        cands.append((oid, kind))
    if want == "allow":
        order = ["allow_once", "allow_always", "allow"]
    else:
        order = ["reject_once", "reject_always", "reject"]
    for name in order:
        for oid, kind in cands:
            if kind == name or oid == name:
                return oid
    prefix = "allow" if want == "allow" else "reject"
    for oid, kind in cands:
        if kind.startswith(prefix) or oid.startswith(prefix):
            return oid
    return None


def build_request(msg):
    params = msg.get("params") or {}
    tc = params.get("toolCall") or {}
    kind = (tc.get("kind") or "other").lower()
    title = tc.get("title") or kind
    raw = tc.get("rawInput") or {}
    locs = []
    for l in tc.get("locations") or []:
        if isinstance(l, dict) and l.get("path"):
            locs.append(l["path"])

    verb, impact, reversible = KIND_TEXT.get(
        kind, ("调用工具", "这一步会改动本机资源。", "partial")
    )

    key = "acp." + kind
    if os.environ.get("ASK_PROXY_KEY") == "path" and locs:
        key += "." + hashlib.sha1(locs[0].encode("utf-8")).hexdigest()[:8]

    target = locs[0] if locs else "（未指明目标）"
    head = "豆包要%s：%s" % (verb, os.path.basename(target.rstrip("/")) or target)
    detail = "工具：%s\n类型：%s\n目标：%s\n参数：%s" % (
        title, kind, ", ".join(locs) or target,
        json.dumps(raw, ensure_ascii=False)[:800],
    )

    return {
        "headline": head[:200],
        "detail": detail[:4000],
        "why": "这次工具调用需要人拍板。原本的确认框弹在远端网页上，改到本机桌面。",
        "impact": impact,
        "reversible": reversible,
        "mode": "choice",
        "level": "L1",
        "key": key,
        "session": "acp-" + (params.get("sessionId") or "unknown"),
        "timeout_s": int(os.environ.get("ASK_PROXY_TIMEOUT_S", "90")),
        "source": "acp-proxy",
        # 关掉 askd 的 10 分钟去重：否则用户选了「仅这一次」，
        # 同内容的请求仍会在窗口内被复用答案、不再弹窗，once 语义被破坏。
        "dedup_window_s": 0,
        "blocks": [{
            "type": "choice_cards",
            "items": [
                {"id": "allow", "label": "允许这一次",
                 "consequence": "立刻执行这次工具调用"},
                {"id": "reject", "label": "不执行",
                 "consequence": "这次调用被拒，豆包会换个做法或停下来"},
            ],
        }],
    }


# ------------------------------------------------------------------ 权限处理

def handle_permission(msg, write_child):
    params = msg.get("params") or {}
    options = params.get("options") or []
    req = build_request(msg)
    want_allow_id = pick_option(options, "allow")
    want_reject_id = pick_option(options, "reject")
    if not want_allow_id and not want_reject_id:
        log("skip: no usable option ids %s" % json.dumps(options, ensure_ascii=False)[:200])
        return False

    backend = os.environ.get("ASK_PROXY_BACKEND", "askd")
    t0 = time.time()
    if backend == "askwin":
        ans, why = ask_via_askwin(req, req["timeout_s"])
    else:
        ans, why = ask_via_askd(req, req["timeout_s"])
    dt = int((time.time() - t0) * 1000)

    if ans is None:
        log("fallback upstream (%s) key=%s" % (why, req["key"]))
        return False

    status = ans.get("status")
    choice = ans.get("choice")
    if status is None and choice is not None:
        status = "ok"   # askwin 直接写答案文件，没有 status 包装

    if status == "denied":
        allowed = False
        note = "deny:%s" % (ans.get("reason") or "")
    elif status == "ok":
        allowed = (choice == "allow")
        note = "choice=%s scope=%s" % (choice, ans.get("scope"))
    else:
        # 超时 / 重复 / 非法：按安全默认处理，不再往上游抛
        allowed = os.environ.get("ASK_PROXY_ON_TIMEOUT", "reject") == "allow"
        note = "status=%s -> %s" % (status, "allow" if allowed else "reject")

    oid = want_allow_id if allowed else want_reject_id
    if not oid:
        log("no option id for decision, fallback upstream")
        return False

    reply = {
        "jsonrpc": "2.0",
        "id": msg.get("id"),
        "result": {"outcome": {"outcome": "selected", "optionId": oid}},
    }
    write_child(json.dumps(reply, ensure_ascii=False) + "\n")
    log("permission kind=%s key=%s -> %s (%s, %dms)" % (
        req["key"], req["key"], oid, note, dt))
    return True


# --------------------------------------------------------------------- 主循环

def ensure_isolated():
    """把自身 re-exec 进私有 mount namespace。

    doubao 的 socket 目录是 /tmp/dcli-<uid>，路径写死。与常驻 service 共用同一份时，
    本进程退出会把整套 service 一起 shutdown（实测 14:44 那次设备掉线就是这么来的）。
    私有 /tmp 后它自建一套 socket，退出只影响自己。
    """
    if os.environ.get("ASK_PROXY_ISOLATED") == "1":
        return
    if os.environ.get("ASK_PROXY_ISOLATE") != "1":
        # 实测：私有 /tmp 后 doubao 连不上共享 service，报 service_unavailable。
        # 隔离只在明确要求时启用，默认共用 /tmp，靠退出兜底把 service 拉回来。
        return
    unshare = shutil.which("unshare")
    if not unshare:
        log("no unshare available, running in shared /tmp (risky)")
        return
    env = dict(os.environ, ASK_PROXY_ISOLATED="1")
    script = ('mount -t tmpfs tmpfs /tmp 2>/dev/null || exit 9; exec "$@"')
    argv = [unshare, "-rm", "--propagation", "private", "bash", "-c", script, "bash",
            sys.executable, os.path.abspath(__file__)] + sys.argv[1:]
    try:
        os.execvpe(unshare, argv, env)
    except Exception as e:
        log("exec unshare failed: %s" % e)


def ensure_service_alive():
    """退出前兜底：前台进程结束有可能把常驻 service 一起关掉（实测发生过）。"""
    binpath = os.environ.get("ASK_PROXY_BIN") or DEFAULT_BIN
    if not os.path.isfile(binpath):
        return
    try:
        r = subprocess.run([binpath, "--service-status"], capture_output=True,
                           text=True, timeout=30)
        if "运行中" in (r.stdout or ""):
            return
        log("service not running, restarting")
        subprocess.run([binpath, "--service-start"], capture_output=True,
                       text=True, timeout=120)
    except Exception as e:
        log("ensure_service_alive failed: %s" % e)


def main():
    ensure_isolated()
    argv = sys.argv[1:]
    if argv and argv[0] == "--":
        argv = argv[1:]
    binpath = os.environ.get("ASK_PROXY_BIN") or DEFAULT_BIN
    cmd = [binpath] + (argv or ["acp", "serve"])
    if not os.path.isfile(binpath):
        sys.stderr.write("找不到 doubao 可执行文件：%s\n" % binpath)
        return 3

    log("start: %s" % " ".join(cmd))
    child = subprocess.Popen(
        cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=None, text=True, bufsize=1,
    )

    def write_child(line):
        with _write_lock:
            try:
                child.stdin.write(line)
                child.stdin.flush()
            except Exception as e:
                log("write child failed: %s" % e)

    def up_to_child():
        for line in sys.stdin:
            if not line.strip():
                continue
            write_child(line if line.endswith("\n") else line + "\n")
        try:
            child.stdin.close()
        except Exception:
            pass

    def child_to_up():
        for line in child.stdout:
            raw = line.rstrip("\n")
            if not raw.strip():
                continue
            try:
                msg = json.loads(raw)
            except Exception:
                sys.stdout.write(raw + "\n")
                sys.stdout.flush()
                continue
            if msg.get("method") == "session/request_permission" and "id" in msg:
                try:
                    done = handle_permission(msg, write_child)
                except Exception as e:
                    log("handle error: %s" % e)
                    done = False
                if done:
                    continue
            sys.stdout.write(raw + "\n")
            sys.stdout.flush()

    t1 = threading.Thread(target=up_to_child, daemon=True)
    t2 = threading.Thread(target=child_to_up, daemon=True)
    t1.start()
    t2.start()

    try:
        rc = child.wait()
    except KeyboardInterrupt:
        child.terminate()
        rc = 130
    log("exit rc=%s" % rc)
    ensure_service_alive()
    return rc


if __name__ == "__main__":
    sys.exit(main())