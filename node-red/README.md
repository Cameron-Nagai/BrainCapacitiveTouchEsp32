# Brain — Node-RED control flow

One tab ("Brain") that turns the four M5Stack touch boards into OSC cues for
the sculpture's apps. Core nodes only — no extra palette installs needed.

## What it does

```
udp in :9000 ──▶ Parse OSC ──▶ Podium State ──▶ Scene Logic ──▶ Route + Encode OSC ──▶ udp out
```

- **OSC in** — listens on UDP **9000** for the boards' `/crt/<id>/touch ,i`
  (1 = hand on, 0 = off, repeated every 1 s by the firmware).
- **Podium State** — debounces: hand-on applies instantly; hand-off waits a
  500 ms grace (a `1` cancels it); a board silent for >5 s while "on" is forced
  off and logged. Emits `{topic:"state", N, podiums:[e1..e4]}` only on change.
- **Scene Logic** — maps the 4-bit touch vector to the show state. Finale
  holds while N=4. A `resend` inject (once at 2 s, then every 10 s) re-emits
  the full scene so late-starting apps catch up.
- **Route + Encode OSC** — encodes each cue as an OSC 1.0 packet and sends it
  to the target's ip/port.

## OSC emitted

| Target  | Default port | Addresses                                                        |
|---------|--------------|------------------------------------------------------------------|
| state   | 8000         | `/brain/n` int · `/finale` 0/1                                   |
| brain   | 8001         | `/brain/scene` idle/stress3/stress2/stress1/finale · `/brain/level` int |
| eyes    | 8002         | `/eyes/stress` 4→0 · `/eyes/scene` panic/stress3/…/finale        |
| crt     | 8003         | `/crt/bank/<1-4>` 0/1 · `/crt/banks_off` int                     |
| podiums | 8004         | `/podium/<1-4>/screen` 1=on, 0=off                                |
| pulse   | 8005         | `/pulse/<1-4>/mode` "white" / "heartbeat"                        |

## Config to edit

The `TARGETS` block at the top of **Route + Encode OSC** — one `{ip, port}`
per receiving app. Timing knobs (`RELEASE_GRACE_MS`, `OFFLINE_MS`,
`WATCHDOG_MS`) are at the top of **Podium State**.

## Testing without hardware

The "Sim P1 ON…P4 OFF" injects on the left feed fake touches straight into
Podium State, and "Resend scene" forces a re-emit. Debug nodes show parsed
touches and state changes (enable "scene out" to see the routed cues).

## Import / run

- Editor: menu → Import → paste `flows.json` → Deploy, or
- headless: `node-red -u <userDir> -p 1880 flows.json`

Point the boards at the Mac's IP, UDP port 9000.
