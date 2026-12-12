# ask-gateway

**A local desktop gateway that turns an AI agent's pending decision into a real dialog — instead of a hung process.**

[English](README.md) | [简体中文](README.zh-CN.md)

AI agents hit points where they need a human: which of two approaches, whether to overwrite a file, whether to spend the money. A CLI agent cannot ask — in non-interactive mode its confirmation prompt is auto-declined and the task simply stops.

`ask-gateway` gives that question a place to land: a native desktop window, a tray inbox, and a ticket the caller can wait on (or come back to).

**It is a local decision service, not a prompt.** It looks like a Skill plus an MCP
tool, but the semantics live in `askd`, outside the agent's process: tickets,
timeouts, the tray inbox, dedup and audit. The Skill and the MCP server are just
the two interfaces it exposes to different clients.

Four boundaries:

- **It narrows; it does not expand.** A free-form conversation is compressed into one
  decidable question: options, evidence, a deadline, a scope. This is not room for the
  model to riff — it is pressure to ask something that can actually be answered.
- **Input only.** Ask brings a human decision back. Putting the agent's output on
  screen is the client's job (that is Baozi); the two point in opposite directions.
- **It grants nothing.** Permissions ask "may I", credentials ask "who are you", Ask
  asks "which one" — three channels, three lifecycles, none a substitute for another.
- **Form follows the decision.** A trade-off gets a comparison, a change gets a diff, a
  parameter gets a wizard, an irreversible act gets a hold. The form exists so the
  judgement has something to stand on, not to look good.

```
agent ──MCP/CLI──▶ askd ──▶ askwin (dialog)  ──▶ answer
                    │
                    └────▶ asktray (inbox, memo, audit)
```

![Ask: two roads to the same place, put the trade-off on the table](docs/screenshots/01-choice.png)

## Components

| Binary | Role |
|---|---|
| `askd` | Daemon. Owns the UNIX socket, tickets, session memo, dedup, audit log, built-in guard, and the MCP server (`--mcp`). |
| `askwin` | The dialog. Qt6 + QWebEngine, frameless, 3px time bar, choice cards, remark box, two scope segments. |
| `asktray` | Tray icon: pending inbox, corner chip, "this task's memo" with per-entry revoke, policy ledger, guard switch. |

No Python, no Node, no Electron. Three C++ binaries against Qt6.

## The two decisions that shape everything

**1. The window's lifetime is bound to "somebody is still waiting", not to a clock.**

- Timer hits zero → close the window first, then return `timeout`.
- Any interaction (click, keystroke, focus) freezes the timer; the remaining time is stored, not reset.
- After `idle_grace_s` (default 180) with no interaction, it resumes from the **remaining** amount.
- If the caller's socket disconnects, the window is killed immediately and the ticket becomes `expired`.

A late answer is not an answer. Keeping a zombie window around to collect it only produces the illusion that someone answered.

**2. Scope has exactly two values, and neither of them is permanent.**

- `once` — this one time (default).
- `session` — don't ask again for this decision point **in this task**; stored in the daemon's memory, gone after restart, revocable from the tray.
- `always` is still accepted from legacy callers but downgraded to `session`, with a `note` explaining why. The window never writes a permanent rule.

Ask asks about things that have no fixed answer yet. Turning that into a permanent policy creates a rule with no ledger — six months later nobody can say which click wrote it.

Corollary: **permissions, privilege escalation and credentials never go through Ask.** Ask asks "which one"; permissions ask "may I"; credentials ask "who are you". Three different channels, three different lifetimes.

## Build

Requires a C++17 compiler, Qt 6 (Core/Gui/Widgets/Network/WebEngine/WebChannel), `libX11`, `libXss`, and Qt's `moc` somewhere under `/usr/lib/qt6`.

```bash
./build.sh            # → askd, askwin, asktray
./package_deb.sh      # → ask-gateway_<ver>_amd64.deb
sudo dpkg -i ask-gateway_0.9.9_amd64.deb
systemctl --user restart askd.service
```

The build is self-contained: Qt WebEngine headers are vendored under `.qt-headers/`, so you do not need the `-dev` packages, only the runtime libraries and `moc`.

## Run

```bash
askd --daemon                      # start the daemon (or use the systemd user unit)
askd --send request.json           # ask and wait for the answer
askd --health                      # daemon state
askd --tickets                     # pending / deferred tickets
askd --sessions                    # this task's memo
askd --forget <key>                # revoke one memo entry (also clears its dedup record)
askd --mcp                         # stdio MCP server for agent hosts
```

A minimal request:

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

## Files and paths

| Path | What |
|---|---|
| `/run/user/<uid>/askd.sock` | Daemon socket (`$XDG_RUNTIME_DIR/askd.sock`) |
| `~/.config/ask-gateway/config.json` | Settings (idle grace, guard on/off, etc.) |
| `~/.config/ask-gateway/policy.json` | Permission rules — written by the host app, **never** by Ask scopes |
| `~/.config/ask-gateway/mcp.json` | MCP registration |
| `~/.local/share/ask-gateway/answers.jsonl` | Audit: every question and answer |
| `~/.local/share/ask-gateway/dedup.json` | Fingerprint → recent answer, 600s window |
| `~/.local/share/ask-gateway/tickets/` | Deferred tickets |

## Limitations

- Linux/X11 only. Developed and tested on Deepin 23; the WebEngine window expects a graphical session.
- One dialog at a time per decision point; concurrent identical fingerprints are deduplicated rather than queued twice.
- `install.sh enable|disable|status|register|unregister` drives the user-level systemd units and the MCP registration; it resolves binaries next to itself, so run `./build.sh` first.
- No mobile client, no cloud dashboard, no multi-approver sign-off. Those are deliberate omissions, not backlog.

## Related project

- **[Baozi](https://github.com/yuewanghai/baozi)** — the desktop window for the Doubao
  CLI. It sends questions of the *which one* kind here, and keeps *may I* questions
  (permissions) in its own window. Both are MIT.

## Links

- Repository: https://github.com/yuewanghai/ask-gateway
- Issues: https://github.com/yuewanghai/ask-gateway/issues
- Screenshots: `docs/screenshots/`

## License

MIT — see [LICENSE](LICENSE). Copyright (c) 2026 yuewanghai.
