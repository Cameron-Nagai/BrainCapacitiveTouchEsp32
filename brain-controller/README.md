# Brain Controller

Standalone replacement for the Node-RED "Brain" flow, with a web UI for
editing every OSC message it sends. Zero dependencies — just Node.js.

```
node server.js        # then open http://localhost:8088
```

Or double-click **Brain Controller.app** — it opens a Terminal window
running the server and launches the web UI in your browser. Closing the
Terminal window stops the server. Works on Intel and Apple Silicon Macs
(finds node in PATH, Homebrew, nvm, or Volta).

## What it does

```
UDP :9000 ──▶ decode OSC ──▶ node state (debounce/offline) ──▶ rules ──▶ OSC out
```

- Listens on UDP **9000** for the boards' `/crt/<id>/touch ,i`
  (1 = hand on, 0 = off, repeated every 1 s by the firmware).
- **Node state** — same behaviour as the Node-RED "Podium State" node:
  hand-on applies instantly; hand-off waits `releaseGraceMs` (500 ms); a
  board silent for `offlineMs` (5 s) while "on" is forced off and logged.
- **Rules** — every state change (and every resend) fires:
  - *Node rules*: per-node messages on `on` / `off` / `change` / `state`
    events. `state` fires on every emit; `on`/`off` fire on every emit
    while the condition holds, or only on the transition when **edge** is
    checked. `change` fires only on transitions.
  - *Count rules*: fire on every emit when the number of active nodes N
    matches the `when` field (`*`, `3`, `1,3`, `1-3`, `>=4`, `<2`).

## Web UI

- **Nodes** — live state plus sim on/off buttons (no hardware needed; sim
  nodes are exempt from the offline watchdog until a real packet arrives).
- **Settings** — ports, node count, timing knobs.
- **Targets** — named `{ip, port}` receivers; rules reference these names.
- **Node rules / Count rules** — add/remove rows, per-row enable, typed
  args (int/float/string/bool) with template values.
- **Test send** — fire an arbitrary OSC message at any target.
- **Log** — live stream of everything sent.

**Save config** persists to `config.json` and applies immediately
(changing `uiPort` or `resendIntervalS` needs a restart).

## Template variables

Usable in rule addresses and arg values:

| Var              | Meaning                                   |
|------------------|-------------------------------------------|
| `{i}`            | node id (node rules)                       |
| `{state}`        | 0/1 current state of that node             |
| `{n}`            | number of nodes currently on               |
| `{ncap}`         | min(n, 4) — scenes are defined for 0–4     |
| `{finale}`       | 1 when all nodes on                        |
| `{4-n}`, `{n*2}` | arithmetic on n                            |
| `{v?a:b}`        | ternary — `a` if v truthy else `b`         |

Example — Resolume clip per node (idle=clip 1, touch=clip 2):
`event=change`, address `/composition/layers/{i}/clips/{state?2:1}/connect`

## Default config

`config.json` ships mirroring the Node-RED flow: targets state/brain/eyes/
crt/podiums/pulse/resolume (ports 8000–8005 + 7000), per-node
`/podium/{i}/screen`, `/pulse/{i}/mode`, Resolume clip connects, and
count rules for `/brain/n`, `/brain/level`, `/brain/scene`,
`/eyes/stress`, `/finale`.

## API

`GET /api/state` · `GET|POST /api/config` · `POST /api/sim {node,touched}` ·
`POST /api/send {target,address,args}` · `POST /api/resend` ·
`GET /api/events` (SSE) · `GET /api/log`
