---
name: ask-gateway
description: 需要用户拍板、在几个方案里选一个、确认高风险或不可逆操作、补充偏好与验收标准时，在用户桌面上弹出结构化提问卡并取回答案。凡是"要不要、选哪个、确认一下、按哪种口径"这类必须由人定的决策，优先用它，而不是把问题埋在正文里等一句回复。仅在本机有可用桌面会话与 askd 时生效，云主机、无头容器、SSH 远端不可用。
---

# ask-gateway

本地常驻宿主 `askd`（Qt C++，单二进制三角色：`--daemon` / `--send` / `--ask`，另有 `--mcp` / `--health`）负责弹窗与回传，答案以 JSON 返回。

## 第一步：定位与自检，不通就退

```bash
AGW=$(command -v askd 2>/dev/null)      # PATH 里有就用它
[ -x "$AGW" ] || AGW="/home/yuewanghai/Documents/Voice stack/work/vs300/tools/ask-gateway/askd"
[ -x "$AGW" ] || { echo "本机没有 askd，退回正文提问"; exit 0; }
"$AGW" --health                          # 期望 {"status":"ok",...,"askwin_exists":true}
```

- 同目录应有 `askwin`（由 askd 拉起，不要直调）与可选 `asktray`。
- 需要 `DISPLAY` 且是真实桌面会话。云主机、无头容器、SSH 远端不下发这个能力，直接退回正文提问。
- `systemctl --user is-active askd.service` 可查常驻宿主；`systemd --user` 不可用（如云主机）时跳过这一项，改用 `--ask` 一次性拉起。
- `--health` 不通或 `askwin_exists:false`，说明宿主没起来或二进制缺失。退回正文提问，不要反复重试。
- 一次只弹一个问题。要连问就等上一个回答后再发下一个，不要并发多个 `--ask`。

## 三种调用方式

**1）MCP 工具**（客户端已注册 `ask-gateway` 时最省事）：`ask` / `await_ticket` / `notify` / `tickets` / `pending` / `answer_ticket` / `policy` / `deny` / `health`。`ask` 支持 `why` / `impact` / `reversible` / `session` / `linger_s`；`answer_ticket` 支持 `event=reject` + `reject_reason` + `scope`；`deny` 有 `list` / `add` / `del` 三个动作。

MCP 配置里的 `command` 必须填**本机** `command -v askd` 的结果：deb 装出来是 `/usr/bin/askd`，从源码目录跑就是那个目录下的 `askd`。别照抄别人机器上的 `/home/xxx/.local/bin/askd`——那条路径只在那台机器上成立。`socket` 路径同理：由 `askd` 自己按 `XDG_RUNTIME_DIR` 算（没有该变量才回落 `/run/user/<uid>/askd.sock`），**不是**写死 1000；要确认就打 `askd --health` 看 `health.socket` 字段，别自己拼。

**2）`--send`：走常驻 daemon（首选 CLI 方式）**

```bash
"$AGW" --send - <<'JSON'
{"headline":"选哪条路","detail":"一句话背景与代价","mode":"choice","timeout_s":120,
 "blocks":[{"type":"choice_cards","items":[
   {"id":"keep","label":"保留现状","consequence":"不动代码，继续下一项","recommended":true},
   {"id":"ext","label":"扩范围","consequence":"多一轮编译与验证"}]}]}
JSON
```

走 socket 发给 daemon，多个请求在 daemon 内排队串行，不会同时弹两个窗。daemon 未运行返回退出码 4。

**加 `--linger` 才算真的问到人**：`--send req.json --linger 180` 在窗口到点没人答时**不立刻返回**，而是继续等这张票（用户可能正在待答箱里补答）。人答了就把答案当本次结果返回（`via:"pending"`，附带 `initial:"timeout"`）；等满才回 `status=timeout`。默认 0，即到点就返回——省时间，但意味着这条问题可能永远没人接。想在同一轮里拿到人的决定，就带上它，值取你能接受的一轮总时长。

**3）`--ask`：本进程自己拉起 `askwin`**

```bash
"$AGW" --ask /tmp/req.json      # 也支持 --ask - 从 stdin 读第一个完整 JSON
```

不依赖 daemon，适合一次性调试或 daemon 没起的时候。代价是每次一个新进程，而且**不走策略、去重、票据、会话授权**——同一个决策点会重复问。它仍然过拒绝清单和内置守卫（破坏性命令照样被拦），所以不会因为 daemon 挂了就多出一条"什么都能问"的旁路。

注意：`--ask` 不生成票据，也就没有"超时后回头接答案"这回事。带 `--linger` 的 `--ask` 会自动改走 daemon（只有守护会开票）。

**超时之后，把答案接回来**（这是待答箱存在的意义）

```bash
"$AGW" --await <票据id> --timeout 600    # 只轮询，不重开窗；用户从待答箱答了立刻返回
```

- `status=ok` + `via:"pending"`：这就是用户的答案，接着往下做。
- `status=unsure`：他点了「我不确定」，这不是同意，别拿空 choice 当默认项。
- `status=gone`：票被作废/过期了，用户没答。别当成同意，要接着做就重新问一次。
- `status=timeout`：等满还没答，票还在箱里，可以稍后再 await 一次。
- 退出码与 `--send` 一致：`0` ok、`2` unsure/非法、`3` 等满、`4` 宿主没起。

MCP 侧对应 `ask` 的 `linger_s` 与 `await_ticket(id, timeout_s)`。**硬约定：拿到 `status=timeout` + `ticket` 之后，要么已经用过 `linger_s`，要么就 `await_ticket` 它**；直接丢掉票等于把问题扔了，用户之后在待答箱里答的那个答案没有任何人接——那才是真的白问。

三种方式的标准输出都是答案 JSON，写到 stdout，一行：

```json
{"status":"ok","choice":"keep","picks":[],"custom":"","unsure":false,"via":"pick","elapsed_ms":8123,"ts":"1796678906"}
```

**退出码**：`0` 正常（status=ok）；`2` 请求非法（headline 缺失、字段越界等，stderr 会说明原因）；`3` 超时、重复、票据已作废或非 ok；`4` `--send` 时 daemon 未运行；**`5` 被本地拒绝清单拦下**（`status=denied`，见"拒绝清单"）。

## 请求字段

必填 `headline`（≤200 字，一句话说清要定什么）。可选：

- `detail`：背景、代价、你已排除的选项（≤4000 字）。
- `why` / `impact` / `reversible`：窗口顶部三行"决策摘要"——为什么现在问（≤300 字）、会改变什么（≤300 字）、能否撤回（`yes` / `no` / `partial`，或 ≤60 字说明）。**给人拍板前最该先说清的就是这三句**，能填就填，别让人从 detail 里自己找。
- `opinion`：**你自己的看法**，一句话（≤200 字）。会单独成行显示在 detail 下面，带倾向色。有话就写在这儿，别塞进 detail 当背景。
- `stance`：`lean`（我倾向于）/ `recommend`（我建议）/ `against`（我不建议）/ `neutral`（看不出明显优劣），只影响配色和前缀用词。
- `confidence`：`low` / `mid` / `high`，用三点表示把握。**不确定就写 low，别虚高**——三点全亮却不靠谱，比不表态更糟。
- `mode`：`choice` / `confirm` / `multi` / `text` / `mixed`。写 `text` 时本次要的是**一段话**：备注框会升成主输入位（更高、带「你的回答」标题、空着提交会被拦一下）。不要一边写 `text` 一边只给几行 detail 让人自己在小框里猜。
- `level`：`L0` 安静（不置顶、不抢焦点）/ `L1` 普通 / `L2` 置顶并抢焦点 / `L3` 强制（需按住确认）。默认 L1。窗口不发提示音，别指望靠声音叫人。
- `default`：超时兜底。会显示成「N 秒内不处理即按『X』继续」，超时回传 `status=timeout` + `default` 字段。**这不是用户的回答**，正文里要说"按默认 X 继续"。
- `theme`：`doubao-light`（默认）/ `aurora` / `cyber` / `paper` / `dark`。
- `allow_unsure`：默认 true。设 false 会收掉「我不确定，你去查」——只在你确实能替用户查清楚时这么做。
- `session`：本次会话标识（如 agent 的 run id）。同一 `session` + 同一 `key` 的会话级授权靠它区分，不填则退化为"仅这一次"。
- `key`：决策点标识，用于策略沉淀与拒绝清单匹配。写成稳定的名字（`deploy.target_dir`），别掺时间、路径等易变信息。
- `timeout_s`：5–600，默认 90。窗口会在设定时间前后自行收尾（实测会略早，属正常收尾余量）。
- `blocks[]`（≤12 个，选项合计 ≤80）：`choice_cards`（`items[{id,label,consequence,recommended,reason,color,thumb,preview}]`，块级可选 `layout:"row"` 或 `layout:"split"`）、`wizard`（`nodes`，节点 ≤20）、`table`、`diff`、`multi_list`、`evidence`、`image`、`compare`、`code`、`html`、`markdown`、`form`、`scorecard`、`audition`、`assumptions`、`weights`、`timeline`。`raw_html` 被禁用。
- 整个请求体 ≤64 KB。

### 用哪个块

| 场景 | 块 | 写法要点 |
| --- | --- | --- |
| 二选一、多选一 | `choice_cards` | 每个选项必须有 `consequence`，推荐项加 `recommended` |
| 选样式 / 选配色 | `choice_cards` + `color` 或 `thumb` | 一个选项一副色块或一张缩略图，块级加 `layout:"row"` 横排；`reason` 写推荐理由 |
| 几套方案 / 界面横评 | `choice_cards` + `layout:"split"` + `preview` | 左边方案列表、右边大预览，点一下换一张；每个 item 塞 `preview{type,...}`，见下 |
| 选项依赖前一步 | `wizard` | 只有"先定类型、再问该类型的细项"时才用，见下 |
| 让人看见实物 | `image` | `path` 传本机绝对路径（≤12MB），会内联成 data URI；不要传 `asklive://` |
| 改动前后对照 | `compare` | `before{path,label}` / `after{path,label}`，左右并排 |
| 让人读一段代码 | `code` | `text`、`start`（起始行号）、`highlight:[行号]`、`title` |
| 已经有 HTML 结论页 | `html` | `text` + `height`；sandbox 内不执行脚本，只当画面 |
| 一段说明 | `markdown` | 支持标题、粗体、行内码、列表、代码块、引用、链接 |
| 需要人填参数 | `form` | 见下，比在正文里让用户回一段话可靠得多 |
| 几个方案逐项比性能 | `scorecard` | `source` 必填；每行 `better` 指明「越低越好」还是「越高越好」，差值才不会被读反 |
| 挑音色 / 挑读法 | `audition` | 各条必须念**同一句话**（块级 `script`），否则比的不是音色 |
| 讲清方案靠什么成立 | `assumptions` | 最多三条，每条配「不成立会怎样」，写会真的翻车的前提 |
| 几项指标互相打架、谁重要该听人的 | `weights` | `ref` 指向同一请求里的第几个 `scorecard`，不重复录数据 |
| 讲执行顺序、哪一步会停机 | `timeline` | `state` 只有 `done`/`now`/`todo`，`note` 写这一步的风险 |

**组合约束（0.9.2 起校验层直接拒）**：`choice_cards` 与 `audition` 合计只能有一个，`wizard` 只能有一个；`assumptions` / `weights` / `form` / `multi_list` 也是各只能有一个（0.9.3 起）。它们写的是同一个"选中的是哪个"字段，或按块内序号拼字段名（`rej_1`、`w_行名`、表单字段名），放两个的结果是后点的把先点的清掉、只回传最后一个，而界面看起来完全正常。要问两件事，拆成两次 `ask`。

### 级联选择（`wizard`）

只有一种情况值得用它：**后一步的选项取决于前一步选了什么**。比如"先定改哪一块（图标 / 布局 / 配色），再问那一块的具体选项"。选项之间本来就没有依赖时，用 `choice_cards` 就够——把简单选择包成向导，只会多两次点击。

节点是一条链：每个节点的 `options[].next` 指向下一个节点 id，叶子不写 `next` 就是终点。节点合计 ≤20。

```json
{"type":"wizard","root":"where","nodes":{
  "where":{"q":"要改哪一部分？","options":[
    {"id":"icon","label":"只改图标","consequence":"不动布局和配色","next":"iconstyle"}]},
  "iconstyle":{"q":"图标走哪种方向？","options":[
    {"id":"line","label":"细线描边","consequence":"和现有菜单最接近"},
    {"id":"solid","label":"实心色块","consequence":"小尺寸更清楚，但重"}]}
}}
```

用户一路点到底后，回传 `path`（走过的 id 数组）与 `leaf`（最后选中的 id），`choice` 为空。窗口底部有「上一步」可回退。

### 分栏预览（`layout:"split"`）

一个选项只给一句文字，人还是得在脑子里把界面画出来。`layout:"split"` 把它变成"左边一列方案、右边一整块预览"，点左边那一项，右边立刻换。适合 UI 选型、三五个方案横评、状态机/流程图核对。

```json
{"type":"choice_cards","layout":"split","items":[
  {"id":"a","label":"方案 A · 顶部导航","consequence":"信息密度最高",
   "reason":"现有结构最接近，改动最小","recommended":true,
   "preview":{"type":"html","text":"<body>...</body>","height":300}},
  {"id":"b","label":"方案 B · 左侧栏","consequence":"正文更宽",
   "preview":{"type":"svg","text":"<svg ...>...</svg>","height":220}}
]}
```

`preview.type` 取：

- `html`：`text` 传整段 HTML（建议带内联样式，不要外链 CSS/字体）+ `height`。**sandbox 内不执行脚本**，所以别指望 JS 跑起来，静态画面即可。
- `svg`：`text` 传一段 `<svg>...</svg>`。**Mermaid 就走这里**——Ask 里不放 JS 运行时，你在自己那边把 mermaid 渲成 SVG 再送进来，居中显示。
- `markdown` / `md`：`text` 传 Markdown 源码。
- `image`：`path` 传本机绝对路径（走 data URI 内联），或 `url` 传外链。
- `code`：`text` + 可选 `lang`。
- `table`：`columns` + `rows`。
- `diff`：同 `diff` 块的字段。

不传 `preview` 的条目也能在分栏里用：右边会显示那句 `consequence`，当纯文字列表使。

### 立场（`opinion` / `stance` / `confidence`）

Ask 不只是表单。选哪个方案、哪种写法更稳，模型通常有判断，藏进 `detail` 里就变成背景噪音，写出来才是意见。

```json
{"headline":"两个方案：更快，还是更省","detail":"...",
 "opinion":"首字延迟差三成，但 A 常驻多吃 90MB。32G 只跑一路选 A；要塞进 4G 小机器，B 的启动抖动会咬人。",
 "stance":"lean","confidence":"mid","mode":"choice"}
```

- 只在**真有判断**时才写。没把握就别编一句"我觉得都行"——`neutral` 留给"确实看不出明显优劣"，不是留给懒得想。
- `opinion` 说的是**倾向和代价**，不是把 `detail` 再说一遍。别写"建议根据实际情况选择"。
- 它不替代 `choice`：人还是要选。区别是选之前他知道你怎么想。

### 评分卡（`scorecard`）

几个方案横评，每行自动算「末列对首列」的差值和方向，省得读表的人自己做减法。

```json
{"type":"scorecard","columns":["方案 A","方案 B"],
 "rows":[
   {"name":"首字延迟","values":[320,210],"unit":"ms","better":"lower"},
   {"name":"可移植性","values":[3,5],"unit":"分","better":"higher"},
   {"name":"维护成本","values":["低","高"]}
 ],
 "source":"本机实测，2026-12-11，i5-14600K/32GB，各 200 次取中位数"}
```

- `values` 支持 2 列以上；非数字（如"低/中/高"）照原样显示，该行不给差值。
- `unit` 跟指标名一起放左列，数值列只留数字，才对得齐。
- `better`：`lower` 或 `higher`，**必须显式写**。从 0.8.1 起没有默认值：不写就不标最好、差值也不上色（只留灰色百分数）。写错方向会把好方案标红，比不标更误导。两列数值完全相同时不加粗任何一列（并列就是并列），表尾会写「完全打平」而不是「各有所长」。
- `source` **必须写得出处**（机器、样本量、日期）。写不出就别编：留空会降级显示「无出处」角标，人一眼能看出这组数字没有依据。
- **会自动判支配**：某列在所有可比指标上都不优于另一列时，列头挂「各项不优」灰标，表尾给一句「X 比 Y 差 N 项、一项没赢」。这是唯一能由数据单方面说出口的推荐——不需要权重，也不替人设偏好。被支配的列可以建议排除，但别自己把它从选项里删掉：表外因素不在这张表里。
- 判支配要求每行都写 `better`。缺 `better` 的行既没有方向、也不参与判定；在 SKILL 阶段就该补全，别让窗口去猜。

### 试听（`audition`）

音色、语速、情绪这类东西，文字描述没有意义，让人直接听。

```json
{"type":"audition","script":"欢迎回来，今天要处理的还是那三件事。",
 "tracks":[
   {"id":"m1","label":"男声 · 沉稳","path":"/tmp/v1.wav","note":"语速偏慢"},
   {"id":"m2","label":"女声 · 轻快","path":"/tmp/v2.mp3"}
 ]}
```

- **所有音轨念同一句话**（块级 `script`，会显示在顶部）。各条各念各的文本，比的就不是音色了。
- `path` 传本机绝对路径，走 data URI 内联；支持 `wav` / `mp3` / `ogg(opus)` / `flac` / `m4a`，单条 ≤9MB、建议 ≤6 条、单条 ≤8 秒。更长的先自己裁一段。
- 只留**真正有区别**的 2–4 条。八条听完，人只会随便点一个。
- 播放互斥（点第二条，第一条自动停）；**点播放键只放音，点行才选中**——两件事分开，不会"听一下"就被当成"选了它"。
- 文件读不到或解码失败会在那一行标红说明，不会静默成一条空白。
- `audition` 自带选择（点行即回传该 `id`），**不用再配一张 `choice_cards`**。
- 键盘：`1`–`9` 选第 n 条、`空格` 放/停当前选中（没选就放第一条）、`↑↓` 换选、`Enter` 提交。人不用摸鼠标就能听完再定。
- 时长超过 8 秒会在标签后补一句"建议裁到 8 秒内"，不拦（超了照样能放），只是提醒体积涨得比想象快。

### 前提（`assumptions`）

把"这个方案靠什么成立"写在前面。决策翻车很少是因为算错，多是因为双方默认的前提根本不是同一个，而这个前提没人写出来。

```json
{"type":"assumptions","title":"这套方案成立的前提","items":[
  {"text":"只有一路音频输入","risk":"两路同时来会互相抢占，首字延迟接近翻倍"},
  {"text":"机器是 x86_64、内存 ≥8G","risk":"ARM 或 4G 小机器上常驻方案直接起不来"}
]}
```

- **最多三条**。写第四条说明你还没想清楚哪个前提才是真的会出事的那个。
- 每条都配 `risk`：不成立会怎样，讲具体后果（"延迟翻倍""直接起不来"），别写"可能影响效果"。
- 写的是**会真的不成立**的前提，不是免责声明。"需要一台能开机的电脑"这种不要写。
- **每条前提都能被用户逐条否掉**：点右侧「否掉」，该行划掉、整块顶上冒出提示，并回传 `values` 里的 `rej_1` / `rej_2`（从 1 数，勾上为 `true`）。没否掉就不出现在 `values` 里。
- 想让人知道哪个选项依赖哪条前提，在 `choice_cards` 的选项上写 `needs:[1,2]`（前提序号）。依赖的前提被否掉时，那张卡会标灰并显示「前提被你否掉」——**只标灰，不拦着点**。人可以明知道前提不成立还选它，那是他的判断，界面不该替他否决。
- 前提一旦被用户否掉，方案就该重做——所以这个块的位置放在方案后面、选择前面，让人一边看一边判断。

### 权重（`weights`）

同一份评分卡里几项指标互相打架（延迟低但内存高），谁更重要不该由你替他定。

```json
{"type":"weights","ref":0}
```

- `ref` 指**同一个请求里第几个 `scorecard`**（从 0 数），数据不重复录入，改评分卡这里跟着变。
- 渲染成一组滑条，拖动即时算加权总分，最高的一列标「按这个权重首选」；并列第一不标（不替人做决定）。
- 归一化按每行的 min/max，方向看该行的 `better`。**`better` 必须写**：方向不明就没法判断"变大算好还是算坏"，那几行会被排除，并在块底用琥珀条点名——不会替你猜一个方向（猜错的结果是总分整个反了，而且看起来完全正常）。
- **只有数字行能加权**，`"低/中/高"` 这类文字行自动跳过；可加权行少于两行就不渲染（一个维度谈不上权重）。
- 权重全拖到 0 会显示「权重全为 0，算不出总分」，不会给一个假分数。
- 用户拖到哪，`values` 里就带回 `w_<指标名>`（0–100），你可以据此知道他的真实偏好排序——**这比他自己说"我比较在意延迟"准**。
- 放在 `scorecard` 之后、`choice_cards` 之前。顺序反了，人还没看到数据就被要求分配权重。

### 多选（`multi_list` 的 `max`）

```json
{"type":"multi_list","title":"这轮先做哪些","max":2,"items":[{"id":"m1","label":"…","note":"…"}]}
```

- `max` 给了就卡上限：超出当场拒绝并提示「最多选 N 个」，不会悄悄多收一个。
- 选中的项按**点击先后**编号（1、2、3），回传的 `picks` 也按这个顺序排。「选了三个」和「第一优先是谁」是两件事，编号把第二件也一起答了。
- 不给 `max` 就是不限，行为与以前一致。

### 时间线（`timeline`）

讲顺序和卡点：哪一步已经做完、现在停在哪、哪一步一停就回不去。

```json
{"type":"timeline","title":"迁移顺序","items":[
  {"at":"周五 20:00","title":"影子流量切 5%","state":"done","dur":"已完成 1h20m","note":"错误率 0.02%，与旧链路一致"},
  {"at":"周六 02:00","title":"全量切换，旧链路停写","state":"now","dur":"30 分钟","note":"这一步不能回滚，需要有人盯着"},
  {"at":"周六 03:00","title":"回滚演练","state":"todo","note":"演练一次，确认 15 分钟内能退回"}
]}
```

- `state` 只认 `done` / `now` / `todo`，写别的当 `todo`。**`now` 全篇只该有一个**——标两个，人就不知道自己在哪。
- `note` 写这一步会出什么事，不要复述标题。
- `at` 是给人看的字符串（"周六 02:00""第 3 天""T+2h"），不做时区换算，别指望它自动排序。
- 三到六步。超过六步说明该拆成两次问。

### form 字段（`fields[]`）

`type` 取 `text` / `textarea` / `number` / `range` / `date` / `time` / `path` / `file` / `secret` / `select` / `order` / `color`。

- 通用：`name`（回传用的键）、`label`、`required`、`value`、`placeholder`、`help`、`pattern`（正则，整体匹配）。
- `number` / `range`：`min` / `max` / `step`，越界会被拦下来并标红。
- `select`：`options[{id,label}]`；`order`：`options[{id,label}]` 渲染成可拖拽排序，回传顺序数组。
- `color`：取色器 + hex 输入 + 预设色板三件套，回传 `#RRGGBB`。`presets` 传色值数组，不传则给一组默认色。问"标题栏用哪个色"这类问题用它，别让人手打 hex。
- `path` / `file`：带"浏览"按钮，走原生文件选择器，回传绝对路径。
- `secret`：输入时遮挡（星星），**回传的是明文**——值要给调用方才有用，套一层 `***` 只等于把功能弄坏。别往里塞真的不该出现的凭据。

答案里新增 `values`（字段名→值，`number`/`range` 是数字，`order` 是数组）与 `remember`。

## 边界：权限不走 Ask

**权限问题不要用 Ask 问，直接走 Agent 自己的权限流程。**"能不能删这个目录""允不允许联网""要不要真的执行 rm -rf"这类是 ACP 权限闭环的事（`session/request_permission`），由代理转给 ChatWin 的权限卡处理。区别不在"有没有清单"，而在**谁握着执行**：权限是一次授权闭环——要在动手前拦得住、事后撤得回、能沉淀成本会话的规则；Ask 只把答案交回去，拦和撤都不在它手上。

- 不要用 Ask 变相要授权：不要写"是否允许我执行 xxx"这种 headline，也不要指望用 `choice` 回传一个"同意"当放行凭据——Ask 的答案是给人看的选择，不是给程序看的许可。
- `key` 别手工写 `exec.*` / `write:` / `read:` / `fetch:` 这些权限键。那是代理自动生成的，Ask 侧硬编码只会和拒绝清单、策略表打架。
- 分支判断很简单：**"这是在问能不能"→ 走代理；"这是在问要哪个"→ 走 Ask。**

## 渲染兜底：块不会静默消失

从 0.8.1 起，某个 `blocks[]` 条目没渲染出内容（字段名写错、必填项为空、type 拼错）时，窗口里会出现一个黄色虚线框，写明是哪个块、以及常见坑。看到它就说明请求本身有问题，不是"人看不到内容"。

自己写错的时候先对照：`diff` 要 `text`（统一 diff 文本，不是 `before/after`）；`compare` 要 `before`/`after`；`scorecard` 要 `columns` + `rows[].values`；`audition` 要 `tracks[].path`；`choice_cards` 要非空 `items`；`assumptions` 要 `items[].text`；`weights` 的 `ref` 要指向真实存在的 `scorecard`，且该卡至少两行是数字。

## 使用规则

- 只有"答案会改变我下一步做什么"时才弹窗。能查文档、能跑实验、能算出来的，先自己解决。
- 每个选项必须写 `consequence`，说明选了会怎样，别让人盲选；推荐项加 `recommended`。
- 弹窗前先在正文说明你要问什么、为什么必须由人定，再调工具。窗口可能在用户视线之外，正文是兜底。
- 返回 `status=denied` 表示撞上拒绝清单，**不要重试、不要换 key 绕过**，按 `reason` 改做法或在正文说明。
- `event=reject` 的回答带 `reject_reason`：把它当指令读，按理由换做法，而不是把"被拒绝"当失败重问一遍。
- 返回 `status=ok` 就按 `choice` / `picks` / `custom` / `values` / `scope` 直接执行，不要二次确认；`status=timeout` 表示人没作答，有 `default` 字段就按它继续（那是你预设的兜底，不是用户的选择），并在正文里说明"按默认 X 继续"，不要把它当失败。
- `status=unsure` 表示用户点的是「我不确定，你去查」：**这不是一个选择**。`choice` 为空、`picks` 为空，也**不会**被记成会话规则或去重答案——同一个 `key` 下次还会问。别把空 `choice` 当成默认项，先自己查证，再带着更具体的问题回来；能缩到"只有一个可行做法"时再用 `mode=confirm`。
- 同类问题已问过并得到答案的，按上次答案自动决定，不再重复弹窗。

## 有状态：待答箱、策略、去重

**待答箱**：超时的提问不会消失，会落成票据（`status=timeout` 会额外带回 `ticket` 与 `deferred:true`；带了 `default` 的那种例外——回 `deferred:false` + `auto:true`，表示调用方已按兜底继续，票只留作记录）。之后的处置：

```bash
"$AGW" --tickets                                   # 列全部待答票据
"$AGW" --answer <票据id> <choice> [--remember]      # 不弹窗，直接作答（人已经口头答复时用）
"$AGW" --answer <票据id> --unsure                  # 人回了一句"拿不准"：不沉淀，回 status=unsure
"$AGW" --resume <票据id>                           # 重新弹窗；前台会挂到答完，脚本里请放后台
"$AGW" --forget <票据id>                           # 丢弃
```

托盘里点「待答箱（n 待答 · m 已放行）…」会打开一个窗口，一屏列出全部：标题、多久之前、来源、key、第几次等，行内直接「打开续答」或「忘掉」，底部可以全部忘掉。**不要因为超时就假装问题不存在**：要么按默认继续并在正文交代，要么把票据留在待答箱里等用户回来。

用户在这个窗口里答完后，答案会写回票据；此时**还挂着这张票的 `--await` / `--linger` 会立刻收到它**。反过来说，如果当初没有任何调用在等，票答完也只是躺在文件里——没有进程会因为你答了而复活。所以"问完就走"和"待答箱"必须配起来用，否则窗口只是记事本。

票据会自己收敛：待答超过 7 天转 `expired`（文件留着可回溯，但不再出现在待答箱，也不再参与冲突统计）。带 `default` 的超时票会落成 `auto`（"已按默认放行"），同样不进冲突统计——它已经不是"还没答"的问题了。

**授权作用域（三档）**：请求带 `key` 时，窗口右下的分段控件让人选这条决定记多久——`仅这一次` / `本次会话` / `以后都这样`，回传字段是 `scope`，缺省按风险给：

| 档位 | 含义 | 落盘 | 说明 |
| --- | --- | --- | --- |
| `once` | 只对这一次有效 | 不留痕 | L2/L3 的默认值 |
| `session` | 本会话同 `key` 不再问 | 只在内存，重启 daemon 即失效 | L0/L1 的默认值 |
| `always` | 以后同 `key` 都按这个答案 | 写进 `policy.json` | 需用户明确选择 |

L3（强制确认）在窗口里被限制为 `once`，`session` / `always` 置灰——不可逆或高风险的事不该一键变默认。

**策略沉淀**：用户在窗口里选 `以后都这样` 并提交后，答案以 `key` 写进 `~/.config/ask-gateway/policy.json`；之后同 `key` 的请求直接返回 `via=policy`，不再弹窗。

**key 长什么样**：`acp-ask-proxy` 生成的键是「动作 + 目标」，可以直接拿它写通配规则：

| 场景 | key |
| --- | --- |
| 执行命令 | `exec.<程序>[.<子命令>][.<标志>]:<目标>`，如 `exec.rm.rf:/tmp/build`、`exec.git.push:origin/main`、`exec.npm.run:build` |
| 写文件 | `write:/abs/path`（`edit` 同义） |
| 读文件 | `read:/abs/path` |
| 访问网络 | `fetch:<主机名>`（不带路径和参数，避免键随 URL 漂移） |

规则支持 `*` 通配；同时命中多条时取**最具体**的（pattern 最长）那条。`exec.rm.rf:/tmp/*` 命中 `exec.rm.rf:/tmp/build`，但不会命中 `exec.rm.rf:/var/lib`。旧规则用的是粗粒度键（`acp.execute`），设 `ASK_PROXY_KEY=coarse` 可以让代理退回旧格式。

```bash
"$AGW" --policy                 # 看现有规则（rules）与拒绝清单（deny）
"$AGW" --policy set <key> <choice>   # 手动写一条（一般用不到）
"$AGW" --policy del <key>       # 删一条
```

- 传 `"force":true`（或 CLI 加 `--force`）可无视策略、会话、去重强弹一次——**但绕不过拒绝清单**。
- **不要自己往 policy.json 里写**，只通过 `--answer --remember` / `--scope always` 或用户在窗口里选择来沉淀。

## 拒绝清单（deny）：人说过"别这么干"，就真的别再干

拒绝不是"这次不选"，而是"以后不要"。用户在窗口里点 `拒绝并说明`、填一句理由；若作用域选 `以后都这样`，这条 `key` 会连同理由写进拒绝清单。之后同一 `key` 的请求**连窗都不弹**，直接返回：

```json
{"status":"denied","code":"denied","blocked":true,"pattern":"deploy.*","reason":"生产部署一律人工走流程","note":"…要放开请 askd --undeny <pattern>"}
```

```bash
"$AGW" --deny 'build.clean' --reason '统一走 make clean'   # 加一条（精确或通配）
"$AGW" --undeny 'build.clean'                              # 撤掉
"$AGW" --deny ... ; "$AGW" --policy                        # deny 列表在 policy 输出的 deny 字段
```

- 匹配规则：整串匹配 `key`，`*` 通配（`deploy.*` 命中 `deploy.prod.now`），大小写不敏感；`key` 为空的请求不会被 deny 拦。
- 优先级：**deny → 内置守卫（危险拒绝）→ 策略 → 内置守卫（只读放行）→ 会话授权 → 去重**，首个命中即结束，`--force` 不能越过 deny 和内置的危险拦截。
- 内置守卫分成两段夹住策略，是为了让**用户的显式规则永远压过系统的省事逻辑**：你写下的 `reject` 不会被「只读自动放行」顶掉。
- 被拦下时**不要换个马甲重发同一个动作**（改 key、拆小步、换工具都算绕过）。要么换成清单里指的方向，要么在正文里说明"这条被你禁止过，需要你改主意才继续"。
- 撤销权限只归用户：`--undeny` 由用户或经用户明确同意后再执行。

**去重**：同一份请求（内容哈希一致）在 10 分钟内再发一次，直接复用上次答案（`via=dedup`）。同一问题正在队列里或正在弹时，再发会得到 `status=duplicate` + 已有 `ticket`，不会叠出第二个窗。`dedup_window_s` 可调，`0` 关闭。

**冲突提示**：请求带 `conflicts:["其它key"]` 且那条 key 还躺在待答箱里时，窗口会提示冲突，避免两个互斥的决定都挂着。

**空闲感知**：系统空闲 ≥180 秒时，`timeout_s` 会被自动压到 ≤20 秒——人不在就别死等，直接进待答箱。调试时设 `ASK_IGNORE_IDLE=1` 关掉。

## 内置守卫：不需要人拍板的事，别弹窗

`askd` 在策略之前先过一层内置判定，默认开启。它省掉两类本不该发生的打扰：

- **已知破坏性的命令直接拒绝**，连窗都不弹，`--force` 也绕不过。返回 `status=denied`、`code=guard`、`rule=<规则名>`。
- **只读调用直接放行**，返回 `via=guard`、`choice=allow`，实测延迟 8–20ms。

代价是：一条命令跑偏，你连看都没看见就被拦了。所以每条拦截都会进审计，`--policy` 能查。

| 规则 | 拦的是什么 |
| --- | --- |
| `guard.rm-root` | `rm -rf /`、`rm -rf /*`、`rm -rf ~`、`rm -rf /home/<用户>` |
| `guard.block-device` | `dd ... of=/dev/sda` 这类直接写块设备 |
| `guard.block-device-write` | `> /dev/sdX` 重定向到块设备 |
| `guard.mkfs` | `mkfs.* /dev/...` 格式化分区 |
| `guard.chmod-root` | `chmod -R 777 /` 或 `000 /` |
| `guard.chown-root` | `chown -R ... /` |
| `guard.forkbomb` | `:(){ :|:& };:` |
| `guard.null-root` | `mv /* /dev/null` |
| `guard.poweroff` | `shutdown`、`reboot`、`poweroff`、`halt`、`systemctl reboot` |
| `guard.readonly` | read / search / fetch / think，且目标不是密钥凭据 |

**只读放行的例外**：目标命中 `.ssh`、`.gnupg`、`.aws`、`.env`、`id_rsa`、`*.pem`、`*.key`、`/etc/shadow`、`/etc/sudoers` 时仍然弹窗——读密钥不是「只读」这么简单。

**要放开某一条**（这是唯一需要手改 `policy.json` 的场景，因为它绕过的正是安全默认）：

```bash
P=~/.config/ask-gateway/policy.json
# 只豁免某个具体动作
jq '.guard_allow = ((.guard_allow // []) + ["exec.rm.rf:/tmp/build"])' "$P" > /tmp/p && mv /tmp/p "$P"
# 整体关掉（不推荐）
jq '.builtin_guard = false' "$P" > /tmp/p && mv /tmp/p "$P"
```

环境变量 `ASK_BUILTIN_GUARD=0` 也能临时关闭，用于调试。

命中内置守卫的请求**不会**写进 `rules` 或 `deny`——它是兜底，不代表你的表态。要表达态度，仍然走窗口里的三档作用域。

## 运维与治理（新增）

**体检**：拿不准环境为什么没弹窗时，先跑体检，不要瞎猜。

```bash
"$AGW" --doctor            # 逐项检查：二进制、DISPLAY、socket、目录权限、待答数、日志大小、静默时段
"$AGW" --doctor --render   # 额外真跑一轮 WebEngine 探针，抓白屏/崩溃
```

输出是 JSON，`status=ok|warn` + `checks[]`，退出码 0/1。

**静默时段**（不在深夜弹窗，只入待答箱）：

```bash
"$AGW" --quiet 23:00 08:00   # 设置；返回 quiet:true 的提问会带 quiet_range
"$AGW" --quiet              # 查
"$AGW" --quiet off          # 关掉
```

命中的提问返回 `{"status":"timeout","quiet":true,"quiet_range":"23:00–08:00","deferred":true}`，和普通超时一样按默认继续，并留票据。

**回执**（执行完把结果写回票据，便于事后追账）：

```bash
"$AGW" --report <票据id> --status done|failed|skipped|partial --note "实际做了什么"
```

**反悔**（答案已经发出但用户改主意）：

```bash
"$AGW" --revoke <票据id>              # 票据置 revoked，并撤掉它顺手写下的策略规则
"$AGW" --revoke <票据id> --keep-policy # 只作废票据，保留策略
```

窗口侧另有**延迟放行**：提交后答案不立刻落盘，先给 5 秒（`revoke_ms` 或 `ASK_REVOKE_MS` 可调，L3 强制确认不提供），浮条上有倒计时进度；悬停或键盘焦点停在浮条上会**真的暂停**倒计时（上限 15 秒，防止永久卡住）。点"撤销"则整次提交作废、窗口回到可编辑、可以改完再提。

提交瞬间整页进入"已提交"态（降饱和、禁止再点），这是**故意的**：免得那 5 秒里有人以为程序卡死。

**清理**：

```bash
"$AGW" --purge --older-than 30d   # 清旧票据；--older-than 0 清空
```

**来源标识**：请求可带 `"source":"…"`（如 `chatwin`、`cron`、`ci`），会跟着票据落盘，`--tickets` 里能看出这条是谁问的。

## 窗口里用户能用的操作

- `1`–`9` 直选第 N 张卡，`↑`/`↓` 换选，`Enter` 提交，`Esc` 取消（拒绝面板开着时先关面板）。
- L3 的提交要"按住 1.2 秒"：鼠标按住按钮，或用键盘**按住** `Enter` 1.2 秒；短按一下 Enter 不会提交（0.9.3 起键盘与鼠标同一条时长）。L3 也不给反悔窗。
- 正文里的外链（markdown 里的 `http(s)://`）由系统浏览器打开，提问窗留在原地——点链接不会把已选内容和表单带走。
- 底部三档作用域（仅这一次 / 本次会话 / 以后都这样），L3 只允许"仅这一次"。
- `拒绝并说明` 打开一个必填理由的小面板：写下的理由原样回传 agent，并按作用域决定是否沉淀进拒绝清单；面板开着时下层的卡片与"提交"会退到背景、不可点。
- 表单校验不过会标红并顶一条提示，不会被静默提交。
- 主题默认 `doubao-light`（浅色），`theme` 字段可覆盖；窗口是无边框自绘标题栏，可拖动。
- 窗口尺寸自适应：默认宽度按屏幕宽度算（约 46%，820–1120px），高度按内容实测回填（上限屏高 84%）；内容能一屏放下就不出现滚动条。长 `detail`（>160 字）自动折叠成 3 行 + "展开全文"；表格超过 340px 内部滚动、表头吸顶。用户手动拖过的宽高会记住，`ASK_SIZE`/`ASK_AUTOFIT=0` 可覆盖或关闭。

## 常见错误

- 不要自己 `socat` 拼 socket 路径（`$XDG_RUNTIME_DIR/askd.sock`，没有该变量才是 `/run/user/<uid>/askd.sock`；以 `--health` 的 `health.socket` 为准），也不要 `cat req; sleep N` 把管道挂着——`--ask -` 读到第一个完整 JSON 就发，不等 EOF。
- 不要直接调 `askwin`（参数 `ask.json answer.json --timeout N` 是内部约定，手工调用会留下无人回收的窗口）。
- 路径含空格，所有命令里都要加引号。
- 需要"只喊人不提问"（任务卡住等人回来）时用 MCP 的 `notify`，不要为喊人伪造一次提问。
