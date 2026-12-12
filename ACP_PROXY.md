# acp-ask-proxy：把豆包的权限确认搬回本机桌面

## 它做什么

夹在「ACP 客户端」和 `doubao acp serve` 之间做中间人：

```
前端(任何 ACP 客户端) ──stdio──> doubao-acp ──stdio──> doubao acp serve
                                     │
                                     └──> askd / askwin（本机弹窗）
```

`session/request_permission` 被它拦下，转成桌面上的卡片由人点选，其余 JSON-RPC
消息原样双向透传。上游客户端根本收不到这条请求，也就不会在远端网页上再弹一次。

## 怎么接

把前端里"启动 agent"的命令从

```
doubao acp serve
```

换成

```
doubao-acp
```

需要传参就照常传，例如 `doubao-acp -- --model Auto`（`--` 之后的都透传给 doubao）。

包装器在 `~/.local/bin/doubao-acp`，已在 PATH 里。

## 判定逻辑

| 情况 | 处理 |
| --- | --- |
| 人点「允许这一次」 | 回 `allow_once`，会话内同 `key` 不再问（scope=session） |
| 人点「不执行」 | 回 `reject_once` |
| 人在窗口里选「以后都这样」 | 写进 `policy.json`，之后同 key 直接放行，不再弹 |
| 撞上拒绝清单 | 回 `reject_once`，日志记下理由 |
| 90 秒没人理 | 按**拒绝**处理（`ASK_PROXY_ON_TIMEOUT=allow` 可改成放行） |
| askd 没运行（退出码 4） | 不擅自决定，把请求原样转给前端，恢复原行为 |

`key` 默认按工具类型分：`acp.edit` / `acp.execute` / `acp.read`……
`ASK_PROXY_KEY=path` 改成按路径哈希分，粒度更细。

## 实测结论（2026-12-11，CLI 2.40.2）

- 端到端跑通：真实 ACP 会话里发出写文件请求 → 代理拦截 → 本地弹窗 → 允许 →
  文件落盘 → `stopReason: end_turn`。上游客户端全程没看到该请求。
- **ACP serve 退出不会带走常驻 service**。跑完核对：`--service-status` 仍是原来那个
  PID，时长连续。这与 TUI 不同，14:44 那次设备掉线是 TUI 特有的退出路径。
- 私有 mount namespace 隔离**不可用**：doubao 前台进程本质是共享 service 的客户端，
  私有 `/tmp` 后连不上 socket，直接报 `service_unavailable: 连接共享服务超时`。
  因此 `ASK_PROXY_ISOLATE` 默认关闭，仅在排查时才打开。
- 兜底：代理退出前会查一次 `--service-status`，发现没在跑就 `--service-start` 拉回来。

## 自测

```bash
cd "/home/yuewanghai/Documents/Voice stack/work/vs300/tools/ask-gateway"

python3 selftest_acp_proxy.py                 # 假 server，只验拦截层，不碰云端
python3 selftest_acp_proxy.py --real          # 真 doubao，会实际写 _e2e_work/t.txt
```

两种模式都用 `askwin --selftest` 自动点第一项，不需要人值守。

## 文件

| 文件 | 作用 |
| --- | --- |
| `acp_ask_proxy.py` | 代理本体，无第三方依赖 |
| `selftest_acp_proxy.py` | 拦截层自测 + 端到端自测 |
| `~/.local/bin/doubao-acp` | 命令行包装器 |

日志：`~/.local/share/ask-gateway/acp-proxy.log`，每次判定一行，含 key、决定、耗时。

## 已知边界

- 只接管 `session/request_permission`。MCP 调用审批走同一方法，同样被接管。
- 不改变 CLI 的 `--permission-mode`。若它以 `always_allow` 跑，根本不会发权限请求，
  这里也就无从拦截——想让它问，仍要把模式设成 `ask_always` 或 `ask_risky`。
- 前端如果是无界面的批处理（比如脚本直接吃 stdout），弹窗会等人；人不在就按超时拒绝。
  这类场景建议显式设 `ASK_PROXY_ON_TIMEOUT=reject`（默认值）并接受任务中断。