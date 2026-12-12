#!/usr/bin/env bash
# install.sh —— ask-gateway 的安装/自启/客户端注册（纯 C++，无 Python 依赖）
#
#   tools/askd/install.sh enable       # 守护开机自启（systemd --user，图形会话内）
#   tools/askd/install.sh disable      # 停用自启并删除单元
#   tools/askd/install.sh status       # systemd 状态 + 宿主 health
#   tools/askd/install.sh register     # 注册到可用客户端（Skill / MCP 配置）
#   tools/askd/install.sh unregister   # 撤销注册
#
# 设计要点：
#   * After/PartOf=graphical-session.target —— 没有图形会话不启动，否则 WebEngine 必白屏。
#   * 单元与 MCP 配置都指向同一个二进制 tools/askd/askd，不再有 Python。
set -u
CMD="${1:-status}"
DIR="$(cd "$(dirname "$0")" && pwd)"
BIN="$DIR/askd"
UNIT_DIR="$HOME/.config/systemd/user"
UNIT="$UNIT_DIR/askd.service"
TRAY_BIN="$DIR/asktray"
TRAY_UNIT="$UNIT_DIR/asktray.service"
SKILL_DIR="$HOME/Doubao/skills/ask-gateway"
MCP_CFG="$HOME/.config/ask-gateway/mcp.json"

write_unit() {
  mkdir -p "$UNIT_DIR"
  cat > "$UNIT" <<EOF
[Unit]
Description=ask-gateway daemon (askd, C++)
After=graphical-session.target
PartOf=graphical-session.target

[Service]
Type=simple
ExecStart="$BIN" --daemon
Restart=on-failure
RestartSec=2
StartLimitBurst=5
Environment=DISPLAY=:0

[Install]
WantedBy=graphical-session.target
EOF

  cat > "$TRAY_UNIT" <<EOF
[Unit]
Description=ask-gateway tray (asktray, C++)
After=graphical-session.target
PartOf=graphical-session.target

[Service]
Type=simple
ExecStart="$TRAY_BIN"
Restart=on-failure
RestartSec=2
Environment=DISPLAY=:0

[Install]
WantedBy=graphical-session.target
EOF
}

case "$CMD" in
  enable)
    [ -x "$BIN" ] || { echo "先编译：bash build.sh" >&2; exit 2; }
    write_unit
    systemctl --user daemon-reload
    systemctl --user enable --now askd.service
    [ -x "$TRAY_BIN" ] && systemctl --user enable --now asktray.service
    sleep 1
    systemctl --user --no-pager status askd.service | head -4
    systemctl --user --no-pager status asktray.service | head -4
    ;;
  disable)
    systemctl --user stop asktray.service 2>/dev/null
    systemctl --user disable asktray.service 2>/dev/null
    systemctl --user stop askd.service 2>/dev/null
    systemctl --user disable askd.service 2>/dev/null
    rm -f "$UNIT" "$TRAY_UNIT"
    systemctl --user daemon-reload
    echo "已关闭自启并删除单元（二进制未删）"
    ;;
  status)
    systemctl --user --no-pager status askd.service 2>/dev/null | head -6
    systemctl --user --no-pager status asktray.service 2>/dev/null | head -4
    echo "---"
    "$BIN" --health || echo "宿主未运行"
    ;;
  register)
    [ -x "$BIN" ] || { echo "先编译：bash build.sh" >&2; exit 2; }

    # 1) Skill：豆包 CLI 每次会话自动注入 skills 目录，模型无需被提示就知道该用弹窗
    mkdir -p "$SKILL_DIR"
    cp "$DIR/SKILL.md" "$SKILL_DIR/SKILL.md"
    echo "skill 写入 $SKILL_DIR/SKILL.md"

    # 2) MCP：写成通用 fragment；检测到 Claude Code 就直接注册到 user scope
    mkdir -p "$(dirname "$MCP_CFG")"
    cat > "$MCP_CFG" <<EOF
{
  "mcpServers": {
    "ask-gateway": {
      "type": "stdio",
      "command": "$BIN",
      "args": ["--mcp"]
    }
  }
}
EOF
    echo "MCP fragment 写入 $MCP_CFG"
    if command -v claude >/dev/null 2>&1; then
      claude mcp remove ask-gateway -s user >/dev/null 2>&1 || true
      claude mcp add ask-gateway -s user -- "$BIN" --mcp >/dev/null 2>&1 \
        && echo "已注册到 Claude Code (user scope)" \
        || echo "Claude Code 注册失败，可手动执行：claude mcp add ask-gateway -s user -- \"$BIN\" --mcp"
    else
      echo "未发现 claude CLI；把 $MCP_CFG 里的 mcpServers 合并进你所用的客户端配置即可。"
    fi
    ;;
  unregister)
    rm -rf "$SKILL_DIR"
    rm -f "$MCP_CFG"
    command -v claude >/dev/null 2>&1 && claude mcp remove ask-gateway -s user >/dev/null 2>&1 || true
    echo "已撤销 skill 与 MCP 注册"
    ;;
  *) echo "用法: install.sh enable|disable|status|register|unregister" >&2; exit 2;;
esac
