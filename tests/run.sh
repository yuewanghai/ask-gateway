#!/usr/bin/env bash
# tests/run.sh —— ask-gateway 回归用例（0.9.3 起）
#
#   bash tests/run.sh            # 全部（含 GUI 用例，需要 DISPLAY）
#   bash tests/run.sh --no-gui   # 只跑不需要窗口的
#
# 原则：所有用例都在临时 XDG 目录 + 独立 socket 里跑，
# 不碰真实的票据、策略、审计与去重表；跑完删掉临时目录。
set -u
DIR="$(cd "$(dirname "$0")/.." && pwd)"
FX="$DIR/tests/fixtures"
T="$(mktemp -d "${TMPDIR:-/tmp}/askgw-test.XXXXXX")"
export XDG_DATA_HOME="$T/data"
export XDG_CONFIG_HOME="$T/config"
export ASKD_SOCK="$T/askd.sock"
export DISPLAY="${DISPLAY:-:0}"
export ASK_DUMP_HTML="$T/out/dump.html"
mkdir -p "$XDG_DATA_HOME" "$XDG_CONFIG_HOME/ask-gateway" "$T/out"
DATA="$XDG_DATA_HOME/ask-gateway"
TICKETS="$DATA/tickets"

GUI=1
[ "${1:-}" = "--no-gui" ] && GUI=0
PASS=0; FAIL=0; SKIP=0
ok(){ printf '  \033[32m✓\033[0m %s\n' "$1"; PASS=$((PASS+1)); }
no(){ printf '  \033[31m✗\033[0m %s\n     ↳ %s\n' "$1" "$2"; FAIL=$((FAIL+1)); }
skip(){ printf '  \033[33m-\033[0m %s（跳过：%s）\n' "$1" "$2"; SKIP=$((SKIP+1)); }

assert_jq(){ # $1 json, $2 jq expr, $3 名称
  if printf '%s' "$1" | jq -e "$2" >/dev/null 2>&1; then ok "$3"
  else no "$3" "expr=$2  json=$(printf '%s' "$1" | tr -d '\n' | head -c 320)"; fi
}
assert_rc(){ # $1 实际, $2 期望, $3 名称
  if [ "$1" = "$2" ]; then ok "$3"; else no "$3" "rc=$1，期望 $2"; fi
}

"$DIR/askd" --daemon >"$T/daemon.log" 2>&1 &
DPID=$!
cleanup(){
  [ -n "${WPID:-}" ] && kill "$WPID" 2>/dev/null
  kill "$DPID" 2>/dev/null
  wait "$DPID" 2>/dev/null
  rm -rf "$T"
}
trap cleanup EXIT
for _ in $(seq 1 60); do [ -S "$ASKD_SOCK" ] && break; sleep 0.1; done
if [ ! -S "$ASKD_SOCK" ]; then echo "守护起不来："; cat "$T/daemon.log"; exit 1; fi

echo "环境：$T"

# ---------------------------------------------------------------- T1
echo
echo "T1  「我不确定」不是答案：不沉淀、不去重、不给 choice"
( "$DIR/askd" --send "$FX/unsure.json" >"$T/out/t1.json" 2>"$T/out/t1.err" ) &
SPID=$!
sleep 3
ID="$("$DIR/askd" --tickets 2>/dev/null | jq -r '.pending[]|select(.state=="running")|.id' | head -1)"
if [ -z "$ID" ]; then
  no "T1 拿到正在弹的票据" "没有 running 票据，见 $T/daemon.log"
  kill "$SPID" 2>/dev/null
else
  "$DIR/askd" --answer "$ID" --unsure >"$T/out/t1ans.json" 2>/dev/null
  wait "$SPID"
  R="$(cat "$T/out/t1.json")"
  assert_jq "$R" '.status=="unsure"' "回传状态是 unsure（不是一个 ok 的空答案）"
  assert_jq "$R" '(.choice|length)==0' "choice 被清空（没把选中的 a 当成答案）"
  assert_jq "$R" '((.picks//[])|length)==0' "picks 被清空"
  ST="$(jq -r '.state // "missing"' "$TICKETS/$ID.json" 2>/dev/null)"
  [ "$ST" = "unsure" ] && ok "票据落到 unsure，不进待答箱" || no "票据落到 unsure" "state=$ST"
  [ -s "$DATA/dedup.json" ] && no "没写去重表" "$(cat "$DATA/dedup.json" | head -c 200)" || ok "没写去重表"
  H="$("$DIR/askd" --health 2>/dev/null)"
  assert_jq "$H" '(.health.session_rules//0)==0' "会话里没有留下规则"

  # 同一个请求再发一次：必须重新问，而不是秒回上次的 a
  jq '.timeout_s=5' "$FX/unsure.json" >"$T/out/t1b_req.json"
  R2="$("$DIR/askd" --send "$T/out/t1b_req.json" 2>/dev/null)"
  assert_jq "$R2" '.status=="timeout"' "同 key 再问会重新弹窗（超时），不是 via=session/dedup"
fi

# ---------------------------------------------------------------- T2
echo
echo "T2  同类块各限一个：两块 assumptions 直接拒绝"
OUT="$("$DIR/askd" --send "$FX/two_blocks.json" 2>/dev/null)"; RC=$?
assert_rc "$RC" 2 "拒绝时退出码 2"
assert_jq "$OUT" '.code=="bad_request" and (.error|test("assumptions"))' "错误里点名 assumptions，让人知道怎么改"

# ---------------------------------------------------------------- T3
echo
echo "T3  票据回收：7 天前的待答票标成 expired"
mkdir -p "$TICKETS"
NOW="$(date +%s)"
cat >"$TICKETS/old0001.json" <<EOF
{"id":"old0001","hash":"h-old","ask":{"headline":"很老的问题","key":"t.old"},
 "state":"deferred","ts":$((NOW-8*86400)),"waits":1}
EOF
"$DIR/askd" --tickets >/dev/null 2>&1
ST="$(jq -r '.state' "$TICKETS/old0001.json")"
[ "$ST" = "expired" ] && ok "超过 TTL 的票转为 expired（文件仍在，可回溯）" || no "TTL 生效" "state=$ST"
ST2="$("$DIR/askd" --tickets 2>/dev/null | jq -r '[.pending[]|select(.id=="old0001")]|length')"
[ "$ST2" = "0" ] && ok "expired 不再出现在待答箱" || no "expired 不进待答箱" "count=$ST2"

# ---------------------------------------------------------------- T4
echo
echo "T4  冲突只报真的没答的：已按 default 放行的票不算"
cat >"$TICKETS/auto0001.json" <<EOF
{"id":"auto0001","hash":"h-auto","ask":{"headline":"老问题，当时按默认走了","key":"t.conf","mode":"text"},
 "key":"t.conf","state":"auto","default":"继续","ts":$NOW}
EOF
rm -f "$T/out/dump.html"
OUT="$("$DIR/askd" --send "$FX/conflict.json" 2>/dev/null)"
if [ -f "$T/out/dump.html" ] && grep -q "待答箱里还有没答的相关决定" "$T/out/dump.html"; then
  no "auto 票不弹冲突警告" "窗口里仍挂着「待答箱里还有没答的相关决定」"
else
  ok "auto 票不弹冲突警告（窗口里没有冲突横幅）"
fi

# ---------------------------------------------------------------- T5
echo
echo "T5  静默时段：默认兜底要交底，不能只说一句没人答"
cat >"$XDG_CONFIG_HOME/ask-gateway/settings.json" <<'EOF'
{"quiet_hours":{"from":"00:00","to":"23:59"}}
EOF
OUT="$("$DIR/askd" --send "$FX/quiet.json" 2>/dev/null)"
assert_jq "$OUT" '.status=="timeout" and .quiet==true' "静默时段只入箱、不弹窗"
assert_jq "$OUT" '.default=="继续" and (.note|test("兜底"))' "回传 default + 说明「这是预设兜底」"
rm -f "$XDG_CONFIG_HOME/ask-gateway/settings.json"

# ---------------------------------------------------------------- T6
echo
echo "T6  L3：回车也要按住，不能一按就过"
if [ "$GUI" = 0 ]; then skip "L3 回车" "--no-gui"
else
  rm -f "$T/out/l3.json"
  "$DIR/askwin" "$FX/l3.json" "$T/out/l3.json" --timeout 25 >"$T/out/l3.log" 2>&1 &
  WPID=$!
  sleep 4
  W="$(xdotool search --name "L3 回归" 2>/dev/null | tail -1)"
  if [ -z "$W" ]; then no "L3 窗口出现" "xdotool 没找到窗口"; else
    xdotool windowactivate --sync "$W" 2>/dev/null; sleep 0.4
    xdotool keydown Return; sleep 0.35; xdotool keyup Return; sleep 0.8
    [ -f "$T/out/l3.json" ] && no "短按回车不提交" "0.35 秒就写出了答案" \
                            || ok "短按回车不提交（0.35 秒被丢弃）"
    xdotool keydown Return; sleep 1.7; xdotool keyup Return; sleep 1.2
    if [ -f "$T/out/l3.json" ]; then
      ok "按住 1.7 秒才提交"
      assert_jq "$(cat "$T/out/l3.json")" '.grace_ms==0' "L3 提交不提供反悔窗（grace_ms=0）"
    else
      no "按住 1.7 秒才提交" "仍然没有答案文件"
    fi
  fi
  kill "$WPID" 2>/dev/null; WPID=
fi

# ---------------------------------------------------------------- T7
echo
echo "T7  点外链不把提问窗带走"
if [ "$GUI" = 0 ]; then skip "外链导航" "--no-gui"
else
  rm -f "$T/out/nav.json"
  "$DIR/askwin" "$FX/link.json" "$T/out/nav.json" --timeout 8 --navtest >"$T/out/nav.log" 2>&1
  RC=$?
  if [ "$RC" = 0 ] && grep -q "asklive://local" "$T/out/nav.log"; then
    ok "点完链接窗口还停在 asklive://（外链交给了系统浏览器）"
  else
    no "点完链接窗口没被导航走" "rc=$RC  $(grep NAVTEST "$T/out/nav.log" | tr '\n' ' ')"
  fi
  [ -f "$T/out/nav.json" ] && no "导航测试不产出答案" "answer 文件被写了" || ok "导航测试不产出答案"
fi

# ---------------------------------------------------------------- T8
echo
echo "T8  待答箱窗口：一屏列出全部"
if [ "$GUI" = 0 ]; then skip "待答箱窗口" "--no-gui"
else
  cat >"$TICKETS/dfr0001.json" <<EOF
{"id":"dfr0001","hash":"h-d1","ask":{"headline":"配色选哪一个：标题栏用红还是绿","key":"ui.title_color","source":"doubao"},
 "key":"ui.title_color","state":"deferred","ts":$((NOW-300)),"waits":1}
EOF
  cat >"$TICKETS/dfr0002.json" <<EOF
{"id":"dfr0002","hash":"h-d2","ask":{"headline":"这份清单要不要按地区再拆一层","key":"doc.split","source":"doubao"},
 "key":"doc.split","state":"deferred","ts":$((NOW-7200)),"waits":2}
EOF
  "$DIR/asktray" --pending >"$T/out/tray.log" 2>&1 &
  WPID=$!
  sleep 4
  W="$(xdotool search --name "待答箱" 2>/dev/null | tail -1)"
  if [ -n "$W" ]; then
    ok "待答箱窗口打开了"
    ffmpeg -loglevel error -draw_mouse 0 -f x11grab -video_size 2560x1440 -i :0 -frames:v 1 \
      -y "$DIR/tests/last-pending.png" >/dev/null 2>&1 && ok "整屏截图：tests/last-pending.png"
  else
    no "待答箱窗口打开了" "没找到窗口，见 $T/out/tray.log"
  fi
  kill "$WPID" 2>/dev/null; WPID=
fi

# ---------------------------------------------------------------- T9
echo
echo "T9  窗口超时后人在待答箱补答，--linger 的调用拿到答案"
jq -n '{headline:"T9 要不要继续",options:["继续","停"],timeout_s:5}' >"$T/out/t9.json"
( "$DIR/askd" --send "$T/out/t9.json" --linger 30 >"$T/out/t9r.json" 2>"$T/out/t9r.err"; echo $? >"$T/out/t9rc" ) &
SPID=$!
sleep 8
ID="$("$DIR/askd" --tickets 2>/dev/null | jq -r '.pending[]|select((.headline//"")|startswith("T9"))|.id' | head -1)"
if [ -z "$ID" ]; then
  no "T9 超时后票据落进待答箱" "没有票据，见 $T/out/t9r.err"
  kill "$SPID" 2>/dev/null
else
  ok "T9 超时后票据落进待答箱"
  "$DIR/askd" --answer "$ID" 继续 >/dev/null 2>&1
  wait "$SPID"
  R="$(cat "$T/out/t9r.json")"
  assert_jq "$R" '.status=="ok" and .via=="pending" and .choice=="继续"' "--linger 把补答的答案交给了调用方"
  assert_jq "$R" '.initial=="timeout"' "回传里标了 initial=timeout（原本已经超时）"
  assert_rc "$(cat "$T/out/t9rc")" 0 "退出码 0"
fi

# ---------------------------------------------------------------- T10
echo
echo "T10 --await 单独等一张已挂起的票"
jq -n '{headline:"T10 要不要继续",options:["继续","停"],timeout_s:5}' >"$T/out/t10.json"
"$DIR/askd" --send "$T/out/t10.json" >/dev/null 2>&1
ID="$("$DIR/askd" --tickets 2>/dev/null | jq -r '.pending[]|select((.headline//"")|startswith("T10"))|.id' | head -1)"
if [ -z "$ID" ]; then
  no "T10 拿到挂起票据" "没有票据"
else
  ( "$DIR/askd" --await "$ID" --timeout 20 >"$T/out/t10r.json" 2>/dev/null; echo $? >"$T/out/t10rc" ) &
  SPID=$!
  sleep 2
  "$DIR/askd" --answer "$ID" 停 >/dev/null 2>&1
  wait "$SPID"
  R="$(cat "$T/out/t10r.json")"
  assert_jq "$R" '.status=="ok" and .via=="pending" and .choice=="停"' "--await 等到并回传答案"
  assert_rc "$(cat "$T/out/t10rc")" 0 "退出码 0"
fi

# ---------------------------------------------------------------- T11
echo
echo "T11 --await 等满没人答：给 timeout，不是假答案"
jq -n '{headline:"T11 没人会答",options:["甲","乙"],timeout_s:5}' >"$T/out/t11.json"
"$DIR/askd" --send "$T/out/t11.json" >/dev/null 2>&1
ID="$("$DIR/askd" --tickets 2>/dev/null | jq -r '.pending[]|select((.headline//"")|startswith("T11"))|.id' | head -1)"
if [ -z "$ID" ]; then
  no "T11 拿到挂起票据" "没有票据"
else
  "$DIR/askd" --await "$ID" --timeout 3 >"$T/out/t11r.json" 2>/dev/null; RC=$?
  assert_rc "$RC" 3 "等满退出码 3"
  assert_jq "$(cat "$T/out/t11r.json")" '.status=="timeout" and (.choice//"")==""' "回 timeout 且不带 choice"
fi

echo
echo "================ $PASS 通过 · $FAIL 失败 · $SKIP 跳过 ================"
[ "$FAIL" = 0 ] || exit 1