#!/usr/bin/env bash
# package_deb.sh —— 把 askd / askwin / asktray 打成一个最小 DEB
#
#   ./package_deb.sh            构建 ask-gateway_<ver>_amd64.deb
#
# 设计取舍：
#   * 与 chatwin 的包保持同一套命名与依赖写法（Qt6 包名双写 t64 兼顾 deepin 23 / Debian 13）。
#   * qwebchannel.js 放 /usr/lib/ask-gateway，askwin 里有回退查找，装到 /usr/bin 也能渲染富界面。
#   * systemd 单元随包进 /usr/lib/systemd/user/；用户级安装脚本会把它复制到
#     ~/.config/systemd/user/ 以便在无法 sudo 的机器上也能开机自启。
set -eu

VER="0.9.12"
DIR="$(cd "$(dirname "$0")" && pwd)"
ICONDIR="${ICONDIR:-/tmp/asicon}"
ROOT="/tmp/askdeb/ask-gateway"
OUT="$DIR/ask-gateway_${VER}_amd64.deb"

for b in askd askwin asktray; do
    [ -x "$DIR/$b" ] || { echo "缺少 $DIR/$b，先跑 build.sh" >&2; exit 1; }
done
[ -f "$DIR/qwebchannel.js" ] || { echo "缺少 $DIR/qwebchannel.js" >&2; exit 1; }
for s in 16 24 32 48 64 128 256 512; do
    [ -f "$ICONDIR/icon_${s}.png" ] || { echo "缺少图标 $ICONDIR/icon_${s}.png" >&2; exit 1; }
done

rm -rf "$ROOT"
mkdir -p "$ROOT/DEBIAN" "$ROOT/usr/bin" "$ROOT/usr/lib/ask-gateway" \
         "$ROOT/usr/share/applications" "$ROOT/usr/share/metainfo" \
         "$ROOT/usr/share/ask-gateway" \
         "$ROOT/usr/lib/systemd/user"

install -m 755 "$DIR/askd"   "$ROOT/usr/bin/askd"
install -m 755 "$DIR/askwin" "$ROOT/usr/bin/askwin"
install -m 755 "$DIR/asktray" "$ROOT/usr/bin/asktray"
install -m 644 "$DIR/qwebchannel.js" "$ROOT/usr/lib/ask-gateway/qwebchannel.js"
# 技能文档随包走：避免三份 SKILL.md 各自漂移，也避免源码树与安装版描述不一致
if [ -f "$DIR/SKILL.md" ]; then
    install -m 644 "$DIR/SKILL.md" "$ROOT/usr/share/ask-gateway/SKILL.md"
fi
if [ -f "$DIR/CLI.md" ]; then
    install -m 644 "$DIR/CLI.md" "$ROOT/usr/share/ask-gateway/CLI.md"
fi
if [ -f "$DIR/docs/RENDERER.md" ]; then
    install -m 644 "$DIR/docs/RENDERER.md" "$ROOT/usr/share/ask-gateway/RENDERER.md"
fi
install -m 644 "$DIR/io.github.yuewanghai.askgateway.metainfo.xml" \
    "$ROOT/usr/share/metainfo/io.github.yuewanghai.askgateway.metainfo.xml"

# 体积优先：三个都是动态链接，strip 不影响运行
for b in askd askwin asktray; do
    strip --strip-unneeded "$ROOT/usr/bin/$b" 2>/dev/null || true
done

for s in 16 24 32 48 64 128 256 512; do
    d="$ROOT/usr/share/icons/hicolor/${s}x${s}/apps"
    mkdir -p "$d"
    install -m 644 "$ICONDIR/icon_${s}.png" "$d/ask-gateway.png"
done

cat > "$ROOT/usr/share/applications/ask-gateway.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=Ask
GenericName=Decision Gateway
Name[zh_CN]=Ask 决策网关
Comment=Put questions that need a human decision onto the desktop
Comment[zh_CN]=把需要人拍板的问题弹到桌面
Exec=asktray
Icon=ask-gateway
Terminal=false
Categories=Utility;
Keywords=ask;decision;gateway;
DESKTOP
chmod 644 "$ROOT/usr/share/applications/ask-gateway.desktop"

cat > "$ROOT/usr/lib/systemd/user/askd.service" <<'UNITD'
[Unit]
Description=ask-gateway daemon (askd, C++)
After=graphical-session.target
PartOf=graphical-session.target

[Service]
Type=simple
ExecStart=/usr/bin/askd --daemon
Restart=always
RestartSec=2
StartLimitBurst=5
Environment=DISPLAY=:0

[Install]
WantedBy=graphical-session.target
UNITD

cat > "$ROOT/usr/lib/systemd/user/asktray.service" <<'UNITT'
[Unit]
Description=ask-gateway tray (asktray, C++)
After=graphical-session.target
PartOf=graphical-session.target

[Service]
Type=simple
ExecStart=/usr/bin/asktray
Restart=on-failure
RestartSec=2
Environment=DISPLAY=:0

[Install]
WantedBy=graphical-session.target
UNITT
chmod 644 "$ROOT/usr/lib/systemd/user/askd.service" "$ROOT/usr/lib/systemd/user/asktray.service"

cat > "$ROOT/DEBIAN/postinst" <<'POSTINST'
#!/bin/sh
set -e
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
  gtk-update-icon-cache -q -t -f /usr/share/icons/hicolor 2>/dev/null || true
fi

# 升级后必须让新二进制接管：dpkg 只换文件，老进程还挂着被删除的 inode，
# 于是模型拿到新版 tools/list 说明、背后却是上一版实现。
# postinst 以 root 运行，不能直接 systemctl --user，要切回触发安装的那个用户。
TU=""
if [ -n "${PKEXEC_UID:-}" ]; then TU="$(id -un "$PKEXEC_UID" 2>/dev/null || true)"; fi
if [ -z "$TU" ] && [ -n "${SUDO_USER:-}" ]; then TU="$SUDO_USER"; fi
if [ -z "$TU" ] || [ "$TU" = "root" ]; then
  TU="$(stat -c %U /run/user/*/ 2>/dev/null | grep -v '^root$' | head -1 || true)"
fi

if [ -n "$TU" ] && [ "$TU" != "root" ]; then
  TUID="$(id -u "$TU" 2>/dev/null || true)"
  RT="/run/user/$TUID"
  if [ -n "$TUID" ] && [ -d "$RT" ]; then
    ASCMD='export XDG_RUNTIME_DIR='"$RT"' DBUS_SESSION_BUS_ADDRESS=unix:path='"$RT"'/bus; systemctl --user daemon-reload; systemctl --user try-restart askd.service; systemctl --user try-restart asktray.service'
    if command -v runuser >/dev/null 2>&1; then
      runuser -u "$TU" -- /bin/sh -c "$ASCMD" >/dev/null 2>&1 || true
    else
      su -s /bin/sh -c "$ASCMD" - "$TU" >/dev/null 2>&1 || true
    fi
  fi
fi
exit 0
POSTINST
chmod 755 "$ROOT/DEBIAN/postinst"

SIZE="$(du -sk --exclude=DEBIAN "$ROOT" | cut -f1)"

cat > "$ROOT/DEBIAN/control" <<CONTROL
Package: ask-gateway
Version: ${VER}
Section: utils
Priority: optional
Architecture: amd64
Depends: libqt6core6 | libqt6core6t64, libqt6gui6 | libqt6gui6t64, libqt6widgets6 | libqt6widgets6t64, libqt6network6 | libqt6network6t64, libqt6webenginewidgets6 | libqt6webenginewidgets6t64, libqt6webenginecore6 | libqt6webenginecore6t64, libqt6webchannel6 | libqt6webchannel6t64, libx11-6, libxss1
Suggests: baozi
Installed-Size: ${SIZE}
Homepage: https://github.com/yuewanghai/ask-gateway
Maintainer: yuewanghai <yuewanghai@users.noreply.github.com>
Description: Ask - desktop decision gateway
 askd is a local daemon that turns "the agent needs a human decision"
 into a desktop dialog, a tray entry and a pending inbox, so an agent
 can keep working other branches while the answer is pending.
 askwin renders the dialog, asktray provides the tray icon, the corner
 chip and the menu.
CONTROL

chmod 644 "$ROOT/DEBIAN/control"
[ -f "$ROOT/DEBIAN/md5sums" ] && rm -f "$ROOT/DEBIAN/md5sums"

dpkg-deb --root-owner-group --build "$ROOT" "$OUT" >/dev/null
echo "built: $OUT"
ls -lh "$OUT" | awk '{print $5, $9}'
dpkg-deb -I "$OUT" | sed -n '1,18p'