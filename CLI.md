# ask-gateway 命令行形态

这份文档是**给宿主程序和排障用**的。模型侧默认走 MCP 工具，不需要读它；
只有宿主确实没有 MCP 通道（或你在手工调试）时才用下面的命令。

`SKILL.md` 只描述工具语义与边界，命令行语法全部收在这里，是为了避免两件事：
模型看到 `askd --send` 就绕过 MCP 直接起 shell；以及两份文档各改一半、互相漂移。

## 定位与自检

```bash
AGW=$(command -v askd 2>/dev/null) || AGW=/usr/bin/askd
ASK_ORIGIN=cli "$AGW" --health      # 期望 {"status":"ok",...,"askwin_exists":true}
```

- 同目录应有 `askwin`（由 askd 拉起，不要直调）与可选 `asktray`。
- 需要 `DISPLAY` 与真实桌面会话；云主机、无头容器、SSH 远端不可用。
- `systemctl --user is-active askd.service` 可查常驻宿主。

## `--send`：走常驻 daemon

```bash
ASK_ORIGIN=cli "$AGW" --send - <<'JSON'
{"headline":"选哪条路","detail":"一句话背景与代价","mode":"choice","timeout_s":120,
 "blocks":[{"type":"choice_cards","items":[
   {"id":"keep","label":"保留现状","consequence":"不动代码，继续下一项","recommended":true},
   {"id":"ext","label":"扩范围","consequence":"多一轮编译与验证"}]}]}
JSON
```

走 socket 发给 daemon，多个请求在 daemon 内排队串行，不会同时弹两个窗。daemon 未运行返回退出码 4。

**`ASK_ORIGIN` 是必填的**：0.9.10 起 `--send` 缺少该环境变量直接返回退出码 6 与
`{"status":"error","code":"no_origin"}`。它不是安全边界（同一用户照样能设），
目的是让"顺手在 shell 里调"变成一个需要显式声明的动作，把默认路径留给 MCP。
宿主集成请在自己进程里设置，不要指望用户环境里有。

**加 `--linger` 才算真的问到人**：`--send req.json --linger 180` 在窗口到点没人答时不立刻返回，
而是继续等这张票（用户可能正在待答箱里补答）。人答了就把答案当本次结果返回
（`via:"pending"`，附带 `initial:"timeout"`）；等满才回 `status=timeout`。默认 0，即到点就返回。

## `--ask`：本进程自己拉起 askwin

```bash
"$AGW" --ask /tmp/req.json      # 也支持 --ask - 从 stdin 读第一个完整 JSON
```

不依赖 daemon，适合一次性调试。代价是每次一个新进程，而且**不走策略、去重、票据、会话授权**，
同一个决策点会重复问。它仍然过拒绝清单和内置守卫（破坏性命令照样被拦）。
`--ask` 不生成票据，没有"超时后回头接答案"；带 `--linger` 的 `--ask` 会自动改走 daemon。

## 把超时的答案接回来

```bash
"$AGW" --await <票据id> --timeout 600    # 只轮询，不重开窗
```

## 退出码

| 码 | 含义 |
|----|------|
| 0 | 正常（`status=ok`） |
| 2 | 请求非法（headline 缺失、字段越界等，stderr 说明原因），或 `status=unsure` |
| 3 | 超时、重复、票据已作废或非 ok |
| 4 | `--send` 时 daemon 未运行 |
| 5 | 被本地拒绝清单拦下（`status=denied`） |
| 6 | `--send` 未声明 `ASK_ORIGIN`（0.9.10 起） |

## 给不支持 MCP 的宿主接

宿主自己能起子进程、能读写 stdin/stdout，就能直接用 `askd --mcp` 当 MCP 服务器：
在会话的 `mcpServers` 里声明 `{"command":"/usr/bin/askd","args":["--mcp"]}` 即可，不需要额外适配层。

如果宿主连 MCP 都不支持，只剩两条路：调 `--send`（记得设 `ASK_ORIGIN`），或者在宿主里
自己实现渲染器角色、走 askd 的渲染器注册表（见仓库 `docs/`）。后者是给 GUI 宿主准备的，
不是给脚本用的。