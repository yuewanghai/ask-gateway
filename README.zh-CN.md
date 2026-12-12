# ask-gateway

**把 AI Agent 悬在半空里的那个决定，落成一个真实的桌面弹窗，而不是一个卡死的进程。**

[English](README.md) | [简体中文](README.zh-CN.md)

Agent 干活时总会撞上需要人来定的地方：两条路选哪条、这份文件要不要覆盖、这笔钱该不该花。但 CLI 里的 Agent 没法问——非交互模式下确认提示被自动拒绝，任务就直接停了。

`ask-gateway` 给这个问题一个落点：一个原生桌面窗口、一个托盘待办、一张可以等待（也可以回来再答）的票据。

**它是本机的决策服务，不是一段提示词。** 形态上它看起来像一个 Skill 加一个 MCP 工具，真正承担语义的是进程外的 `askd`：票据、超时、待答箱、去重、审计都在那里；Skill 与 MCP 只是它暴露给不同客户端的两个接口。

四条边界：

- **收窄，不扩张。** 它把一段自由对话压成一次可裁决的提问：有选项、有依据、有时限、有作用域。不是给模型更多发挥空间，而是让它把问题问到能被回答为止。
- **只管输入。** Ask 把人的决定要回来；把 Agent 的输出摆出来是客户端的事（Baozi 做那个），两者方向相反。
- **不授权。** 权限问“能不能”、凭据问“你是谁”、Ask 问“选哪个”，三条通道三种生命周期，互不替代。
- **形态跟着决定走。** 取舍用对照、改动用 diff、参数用向导、不可逆用按住。形式是为了让判断有据可依，不是为了好看。

```
agent ──MCP/CLI──▶ askd ──▶ askwin（弹窗）──▶ 答案
                    │
                    └────▶ asktray（待办、备忘录、审计）
```

![Ask：两条路都能到终点时，把取舍摆出来](docs/screenshots/01-choice.png)

## 三个程序

| 程序 | 职责 |
|---|---|
| `askd` | 守护进程。持有 UNIX socket、票据、任务备忘录、去重、审计日志、内置守门，以及 MCP server（`--mcp`）。 |
| `askwin` | 弹窗本体。Qt6 + QWebEngine，无边框，3px 时间条，选项卡，备注框，两档作用域。 |
| `asktray` | 托盘：待办入口、角标、本任务备忘录（可逐条撤销）、策略台账、守门开关。 |

没有 Python，没有 Node，没有 Electron。三个 C++ 程序，只依赖 Qt6。

## 两个决定了全部设计的取舍

**一、窗口的存活绑在“还有人在等”上，而不是绑在时钟上。**

- 计时到零 → 先关窗，再返回 `timeout`。
- 任何交互（点击、按键、聚焦）都会冻住计时；剩余时长被**存下来**，不是重置。
- 停止交互 `idle_grace_s`（默认 180 秒）后，从**剩余的那一段**继续走。
- 调用方 socket 断开 → 立刻杀掉窗口，票据转 `expired`。

迟到的答案不是答案。留一个僵尸窗口去接收它，只会制造“有人答过”的假象。

**二、作用域只有两档，而且都不永久。**

- `once` —— 仅这一次（默认）。
- `session` —— 本任务内不再问这一处；存在守护进程内存里，重启即清，托盘可撤。
- 老调用方传 `always` 仍然接受，但降级为 `session`，并回一条 `note` 说明原因。窗口本身永远不写永久规则。

Ask 问的是**还没有固定答案**的事。把它变成永久策略，等于造了一条没有台账的规则——半年后没人说得清是哪一次点击写进去的。

由此推论：**权限、提权、账号密码，一律不走 Ask。** Ask 问“选哪个”，权限问“能不能”，凭据问“你是谁”。三条通道，三种生命周期。

## 构建

需要 C++17 编译器、Qt 6（Core/Gui/Widgets/Network/WebEngine/WebChannel）、`libX11`、`libXss`，以及 `/usr/lib/qt6` 下的 `moc`。

```bash
./build.sh            # → askd、askwin、asktray
./package_deb.sh      # → ask-gateway_<ver>_amd64.deb
sudo dpkg -i ask-gateway_0.9.9_amd64.deb
systemctl --user restart askd.service
```

构建是自包含的：Qt WebEngine 头文件已随仓库放在 `.qt-headers/`，因此不需要装 `-dev` 包，只要有运行时库和 `moc`。

## 使用

```bash
askd --daemon                      # 起守护进程（或用 systemd --user 单元）
askd --send request.json           # 提问并等待答案
askd --health                      # 守护状态
askd --tickets                     # 待答 / 延后票据
askd --sessions                    # 本任务备忘录
askd --forget <key>                # 撤销一条备忘录（同时清掉它的去重记录）
askd --mcp                         # 给 Agent 宿主用的 stdio MCP server
```

最小请求：

```json
{
  "op": "ask",
  "timeout_s": 90,
  "request": {
    "headline": "如何落地这次改动",
    "detail": "两条路都能到，差别在代价。",
    "mode": "confirm",
    "key": "deploy.strategy",
    "blocks": [
      { "type": "choice_cards",
        "items": [
          { "id": "a", "label": "就地改", "consequence": "不动拷贝，风险集中在一处" },
          { "id": "b", "label": "先备份再改", "consequence": "多一步拷贝，回滚容易" }
        ] }
    ]
  }
}
```

## 文件与路径

| 路径 | 内容 |
|---|---|
| `/run/user/<uid>/askd.sock` | 守护进程 socket（`$XDG_RUNTIME_DIR/askd.sock`） |
| `~/.config/ask-gateway/config.json` | 配置（空闲宽限、守门开关等） |
| `~/.config/ask-gateway/policy.json` | 权限规则——由宿主写入，**Ask 的作用域永远不碰它** |
| `~/.config/ask-gateway/mcp.json` | MCP 注册 |
| `~/.local/share/ask-gateway/answers.jsonl` | 审计：每一次提问与答案 |
| `~/.local/share/ask-gateway/dedup.json` | 指纹 → 近期答案，600 秒窗口 |
| `~/.local/share/ask-gateway/tickets/` | 延后票据 |

## 已知限制

- 只支持 Linux/X11。在 Deepin 23 上开发和验证；WebEngine 窗口要求有图形会话。
- 同一决策点一次只有一个弹窗；相同指纹的并发请求走去重，不会排两次队。
- `install.sh enable|disable|status|register|unregister` 负责用户级 systemd 单元与 MCP 注册，二进制按脚本所在目录解析，先跑 `./build.sh` 即可。
- 没有移动端，没有云端看板，没有多审批人会签。这些是有意不做，不是待办。

## 姊妹项目

- **[Baozi](https://github.com/yuewanghai/baozi)** —— 豆包 CLI 的桌面会话窗。它把“选哪个”
  的问题交给这里，把“能不能”的问题（权限）留在自己窗口里弹。两个项目都是 MIT。

## 链接

- 仓库：https://github.com/yuewanghai/ask-gateway
- 问题反馈：https://github.com/yuewanghai/ask-gateway/issues
- 截图：`docs/screenshots/`

## 许可

MIT，见 [LICENSE](LICENSE)。Copyright (c) 2026 yuewanghai。
