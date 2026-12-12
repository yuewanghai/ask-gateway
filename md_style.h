// md_style.h —— 对话页与右栏预览共用的一套排版
//
// 为什么单独抽出来：同一份 Markdown 在两个地方渲染（对话正文、预览面板），
// 之前各写一套字号，h1 是 17px 对 22px，读起来就不是一个模子。层级、行高、
// 代码块、列表缩进只在这里定义一次，两边引用同一串 CSS。
#pragma once

#include <QString>

inline QString mdCoreCss() {
    return QStringLiteral(R"MD(
.md{line-height:1.75}
.md p{margin:0 0 8px}
.md p:last-child{margin-bottom:0}
.md h1,.md h2,.md h3,.md h4{margin:10px 0 6px;line-height:1.4;font-weight:600}
.md h1{font-size:17px}
.md h2{font-size:15.5px}
.md h3{font-size:14px}
.md h4{font-size:13px}
.md ul,.md ol{margin:0 0 8px;padding-left:22px}
.md li{margin:2px 0}
.md code{background:#f2f3f6;border:1px solid #e6e8ee;border-radius:4px;padding:0 4px;
  font:12px "JetBrains Mono",Consolas,monospace;color:#3a4250}
.md pre{background:#f7f8fa;border:1px solid #e6e8ee;border-radius:8px;padding:10px 12px;
  margin:8px 0;overflow:auto;max-height:340px}
.md pre code{background:none;border:0;padding:0;font:12px/1.6 "JetBrains Mono",Consolas,monospace;
  color:#333a45;white-space:pre}
.md blockquote{margin:6px 0;padding:2px 0 2px 10px;border-left:2px solid #dfe3ea;color:#6b7280}
.md hr{border:0;border-top:1px solid #e9ebef;margin:10px 0}
.md table{border-collapse:collapse;margin:8px 0;font-size:12.5px}
.md th,.md td{border:1px solid #e6e8ee;padding:5px 9px;text-align:left}
.md th{background:#f7f8fa;font-weight:600}
.md a{color:#4e6ef2;text-decoration:none}
.md strong{font-weight:600}
)MD");
}

// 两个页面里的滚动条：Chromium 默认是 15px 的系统灰条，和整窗的浅色调完全不搭。
// 对话页（正文流）、预览页（md/html）、侧栏列表共用同一套 9px 细条。
inline QString uiScrollCss() {
    return QStringLiteral(R"CSS(
::-webkit-scrollbar{width:9px;height:9px}
::-webkit-scrollbar-track{background:transparent}
::-webkit-scrollbar-thumb{background:#d3d8e0;border-radius:5px;border:2px solid transparent;
  background-clip:content-box}
::-webkit-scrollbar-thumb:hover{background:#c2c8d2;background-clip:content-box}
::-webkit-scrollbar-corner{background:transparent}
)CSS");
}
