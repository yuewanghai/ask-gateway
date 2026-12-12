#!/usr/bin/env bash
# build.sh —— ask-gateway 独立构建（askd / askwin / asktray）
#
# 自包含：源码、qwebchannel.js、Qt WebEngine 头（.qt-headers）都在本目录。
# 与 chatwin-poc 无耦合，互不影响。
set -eu
DIR="$(cd "$(dirname "$0")" && pwd)"
HDRROOT="$DIR/.qt-headers"
SYS=/usr/include/x86_64-linux-gnu/qt6
EXT="$HDRROOT/usr/include/x86_64-linux-gnu/qt6"
MOC="$(find /usr/lib/qt6 /usr/lib/x86_64-linux-gnu/qt6 -name moc -type f 2>/dev/null | head -1)"
# 注意：目录含空格，必须用数组展开，否则会被 shell 按空格切成多个参数
INCS=(-I"$DIR" -I"$SYS" -I"$SYS/QtCore" -I"$SYS/QtGui" -I"$SYS/QtWidgets" -I"$SYS/QtNetwork" \
      -I"$EXT" -I"$EXT/QtWebEngineWidgets" -I"$EXT/QtWebEngineCore" -I"$EXT/QtWebChannel")
LIBS_WEB="-l:libQt6WebEngineWidgets.so.6 -l:libQt6WebEngineCore.so.6 -l:libQt6Widgets.so.6 -l:libQt6Gui.so.6 -l:libQt6Network.so.6 -l:libQt6Core.so.6 -lX11"

[ -n "$MOC" ] || { echo "找不到 moc" >&2; exit 1; }
"$MOC" "$DIR/bridge.h" -o "$DIR/bridge.moc"
"$MOC" "$DIR/askd.cpp" -o "$DIR/askd.moc"

echo "[1/3] askwin"
g++ -std=c++17 -fPIC -O2 -Wall -Wextra "${INCS[@]}" -o "$DIR/askwin" "$DIR/askwin.cpp" $LIBS_WEB -l:libQt6WebChannel.so.6

echo "[2/3] askd"
g++ -std=c++17 -fPIC -O2 -Wall -Wextra "${INCS[@]}" -o "$DIR/askd" "$DIR/askd.cpp" \
  -l:libQt6Core.so.6 -l:libQt6Network.so.6 -l:libQt6Gui.so.6 -lX11 -l:libXss.so.1

echo "[3/3] asktray"
g++ -std=c++17 -fPIC -O2 -Wall -Wextra "${INCS[@]}" -o "$DIR/asktray" "$DIR/asktray.cpp" \
  -l:libQt6Widgets.so.6 -l:libQt6Gui.so.6 -l:libQt6Network.so.6 -l:libQt6Core.so.6 -lX11

echo "built: askd $(stat -c%s "$DIR/askd") B, askwin $(stat -c%s "$DIR/askwin") B, asktray $(stat -c%s "$DIR/asktray") B"
