# 商店投递材料 · Ask（ask-gateway）

deepin 社区投递系统（appdelivery.deepin.org.cn）需要的字段都在这里，复制即可。

## 基本信息

| 字段 | 内容 |
|---|---|
| 应用名称 | Ask |
| 包名 | ask-gateway |
| 版本 | 0.9.9 |
| 适配系统 | deepin 23 / x86_64 |
| 分类 | 实用工具 → 桌面辅助（次选：开发工具） |
| 官网 / 源码 | https://github.com/yuewanghai/ask-gateway |
| 维护者 | yuewanghai |
| 联系邮箱 | yuewanghai@users.noreply.github.com |

## 一句话介绍（≤100 字）

把需要人拍板的决定弹到桌面上：带时间条的对话框、待答箱、本任务备忘录，作用域只有两档且都不永久。

## 应用详情（≤1000 字）

Ask 是给 AI Agent 用的本机决策服务。它不是一段提示词，也不是一个聊天窗：票据、超时、待答箱、去重、审计都在 askd 里，Skill 与 MCP 只是它暴露给不同客户端的两个接口。

Agent 干活时总会撞上需要人定的地方：两条路选哪条、这份文件要不要覆盖、这笔钱该不该花。但命令行里的 Agent 没法问——非交互模式下确认提示被自动拒绝，任务就直接停了。Ask 给这个问题一个落点。

它由三个程序组成：askd 是守护进程，管票据、待答箱、去重与审计；askwin 是弹窗本体，无边框、带 3px 时间条；asktray 是托盘，放未答的问题和本任务备忘录。没有 Python、没有 Node、没有 Electron，只依赖 Qt 6。

两条设计上的取舍决定了全部行为。

第一，窗口的存活绑在“还有人在等”上，不绑在时钟上。计时到零先关窗再返回超时；任何交互都会冻住计时并保存剩余时长；停止交互一段时间后从剩余那一段继续；调用方断开连接就立刻关窗，不留僵尸窗口去接一个已经没人要的答案。

第二，作用域只有两档：仅这一次、本任务内不再问。都不写永久规则，重启即清，托盘里可以逐条撤销。Ask 问的是还没有固定答案的事，把它固化成永久策略等于造一条没有台账的规则。

它做的是收窄而不是扩张：把一段自由对话压成一次可裁决的提问——有选项、有依据、有时限、有作用域，让 Agent 把问题问到能被回答为止。它也只管输入：把人的决定要回来；把 Agent 的输出摆出来是客户端的事（Baozi 做那个）。问题形态跟着决定的性质走：取舍用对照、改动用 diff、参数用向导、不可逆用按住。

由此推论：权限、提权、账号密码一律不走 Ask。Ask 问“选哪个”，权限问“能不能”，凭据问“你是谁”，三条通道三种生命周期。

接入方式有两种：命令行 `askd --send req.json`，或给支持 MCP 的 Agent 宿主注册 stdio server。问题类型覆盖选择卡、代码 diff、表格、对照、多行文本、密钥输入等；高危动作用 L3 标记，必须按住 1.2 秒确认。

## 英文简介

Ask is a local decision gateway for AI agents. When an agent hits a point that
needs a human, Ask turns it into a real desktop dialog with a time bar and keeps a
tray inbox for the questions nobody answered yet. Scope has exactly two values,
once and this-task, and neither writes a permanent rule. Permissions and
credentials never go through Ask.

## 截图（3 张，1050×700，均取自真实运行）

1. `docs/screenshots/01-choice.png` — 两条路都能到终点时，把取舍摆出来
2. `docs/screenshots/02-text.png` — 需要一句话回答时，预填默认值
3. `docs/screenshots/03-l3.png` — 不可撤回的动作要求按住确认

## 隐私说明

- 全部数据留在本机：配置在 `~/.config/ask-gateway/`，问答审计在 `~/.local/share/ask-gateway/answers.jsonl`，票据在同目录 `tickets/`。没有任何联网上报，也不含统计 SDK。
- 审计文件记录的是问题标题、答案与时间，供事后追查“这条规则是谁点的”；删除该文件即清空历史。
- 本任务备忘录只在 askd 内存里，进程重启即清空。
- 应用监听本机 UNIX socket（`$XDG_RUNTIME_DIR/askd.sock`），仅当前用户可访问，不监听任何网络端口。

## 审核提示（给审核同学）

1. 单独安装即可运行：托盘会出现图标，`askd --health` 能看状态。用 `askd --send request.json` 可以直接弹一张卡，不用装 Agent。
2. 包内只有 askd、askwin、asktray 三个二进制、桌面项与图标；`postinst` 只刷新图标缓存。
3. 应用的定位是“给 Agent 用的中间件”，普通用户不接 Agent 时看到的是一个待答箱，这属于预期行为，详见详情文案第二段。
4. 开机自启不是安装包做的：`install.sh enable` 才会写 systemd 用户单元，默认不启用。

## 姊妹项目

- Baozi（豆包 CLI 的桌面会话窗）：https://github.com/yuewanghai/baozi —— 它把需要“决定”的问题交给 Ask，需要“权限”的问题自己弹卡。