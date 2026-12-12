# 渲染器协议（renderer）

同一台机器上可以有多个宿主想画 Ask 的卡片。引擎只出一个：**一个守护进程、一份票据与策略，多个外观**。
渲染器角色就是这条路径：宿主注册之后，`askd` 把卡片数据推给它，由它自己画窗口；没有注册者时，照旧拉起 `askwin`。

协议跑在 `/run/user/<uid>/askd.sock` 上，行分隔 JSON，和现有 `op` 消息同一条 socket，不额外开端口。

## 1. 注册

```json
→ {"op":"renderer.hello","proto":1,"client":"baozi","version":"0.9.19",
   "pid":12345,"caps":["choice_cards","form","scorecard"],"visible":true}
← {"status":"ok","role":"primary","proto":1,
   "caps":["choice_cards","form"],
   "askd_version":"0.9.11","askd_caps":[...]}
```

- `proto` 可以写单个整数，也可以写区间 `proto_min` / `proto_max`。`askd` 拿自己的 `current` 去取交集，**空集直接拒绝**：
  `{"status":"error","code":"proto",...}`，宿主应当退回自己的兜底渲染，不要硬画。
- `caps` 是宿主声明自己支持的块类型，`askd` 只保留自己也会的（交集）。交集之外的块在推送前会被降级（见第 4 节）。
- **单渲染器**：第一个注册成功的是 `primary`，后来者拿 `{"status":"busy","holder":"<占用者 client>"}` 并被断开。
  两个宿主同时画同一张卡只会让人更迷惑。
- `visible:false` 表示宿主当前无窗口（最小化/后台），`askd` 照常推送，但宿主要自己保证落一份到待答箱。
- 这条连接**常驻**，回完 hello 不会断开；后面所有报文都走它。

## 2. 推送

```json
{"event":"ask","ticket":"<票据id>","proto":1,"deadline_ms":20000,
 "payload":{ 原样的 ask 请求体 },
 "meta":{"source":"askd"}}
```

`payload` 就是 MCP `ask` 工具的入参（`headline` / `detail` / `why` / `impact` / `mode` / `level` / `blocks[]` / `key` / `session` / `default` …），一字不改。
`deadline_ms` 是这张卡的存活时长，宿主自己画倒计时。

关闭卡片：`{"event":"close","ticket":"..."}`，出现在超时或调用方先走的时候。收到就该撤窗，不要等。

## 3. 应答

```json
← {"op":"renderer.answer","ticket":"...","raw":{"choice":"c2","event":"pick","scope":"once"}}
← {"op":"renderer.cancel","ticket":"...","reason":"dismiss"}
```

- 宿主只回**原始选择**：`choice` / `picks` / `custom` / `values` / `unsure` / `event` / `reject_reason` / `scope`。
- `scope` 的落地、去重、票据状态、审计、`rej_*` / `w_*` 字段拼装，全部留在 `askd`。宿主不要自己决定"记住多久"。
- `renderer.cancel` 是"人把卡片关了"，**不是作答**：不算同意也不算拒绝，`askd` 把票转待答箱，用户还能从托盘补答。
- 重复或过期的 `ticket` 会被直接丢弃，宿主不必重试。

调用方拿到的结构不变（`status` / `via` / `choice` / `elapsed_ms` …），只是 `via` 变成 `renderer`——这样审计里能分清"谁画的卡"。

## 4. 降级与失效

| 情况 | 行为 |
| :-- | :-- |
| `proto` 区间无交集 | 拒绝注册，宿主用自身兜底 |
| 已有 primary | 回 `busy` 并断开新连接 |
| 心跳 30s 无任何报文 | 注销渲染器，后续卡片回 `askwin` |
| 推送后宿主断开（崩溃） | 票据作废，调用方拿 `status=error, code=renderer_lost`，由模型决定是否重问 |
| 宿主主动 `renderer.bye` | 注销，后续回 `askwin` |
| 推送时已经没注册者 | 直接走 `askwin`，行为与没有这个特性时一致 |

心跳：宿主每 10 秒发一次 `{"op":"renderer.ping"}`，`askd` 回 `{"status":"ok","pong":true}`。
任何报文都会重置计时，所以只要在推卡片、回答案，不发 ping 也不会被误判。

## 5. 实现状态

- `askd` 侧：完成，0.9.11 起可用。`health` 里多一个 `renderer` 字段，能看到当前注册者、协议版本与协商后的 caps；
  0.9.12 起 `askd --doctor` 多一行 `renderer`，直接打印谁注册着（没人注册不判失败，那是正常的兜底状态）。
- `askwin`：不注册，它是"没人注册时的兜底路径"，不占 primary。
- Baozi 侧：0.9.19 起已接入（`baozi_ask.{h,cpp}`）。窗口即卡片，`askd` 重启后 5 秒内自动重连。

## 6. 一份最小可用客户端

```python
import json, socket
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect("/run/user/1000/askd.sock")
s.sendall((json.dumps({"op":"renderer.hello","proto":1,"client":"demo"})+"\n").encode())
f = s.makefile("rwb")
print(json.loads(f.readline()))          # ok / primary
while True:
    m = json.loads(f.readline())
    if m.get("event") == "ask":
        print(m["payload"]["headline"])
        f.write((json.dumps({"op":"renderer.answer","ticket":m["ticket"],
                             "raw":{"choice":"keep"}})+"\n").encode()); f.flush()
```