# Brain — Interactive Sculpture Control

An interactive sculpture about screen addiction: a 14 ft LED brain on a pedestal,
two spherical LED eyes, a wall of CRT TVs, and four podiums. Visitors calm the
brain by placing a hand over the handprint on each podium.

This repo holds the two pieces of software that connect the podium hand sensors
to the show-control applications:

| Folder | What it is |
|---|---|
| [`cores3-eth-test/`](cores3-eth-test/) | PlatformIO firmware for the four M5Stack CoreS3 SE boards (one per podium). Reads the capacitive touch sensor and sends OSC over Ethernet. |
| [`node-red/`](node-red/) | Node-RED flow that receives the four touch streams, applies the interaction logic (N = 0..4 hands), and emits OSC cues to the brain / eyes / CRT / podium / pulse-line applications. |
| [`open-stage-control/`](open-stage-control/) | Open Stage Control 1.6.1 session (`crt-boards.json`) giving per-board and all-board faders/buttons for the OSC controls on UDP 9001, plus `make_layout.py` that generates it. |

---

## 1. System overview

```
 Podium 1..4                       Show computer (Mac, 192.168.0.39)
 ┌───────────────────────┐          ┌──────────────────────────────────────────┐
 │ AT42QT1011 touch pad  │          │  Node-RED  (UDP :9000 in)                │
 │        │ OUT          │   PoE    │     │                                    │
 │ M5Stack CoreS3 SE     │ Ethernet │     ▼                                    │
 │  + Base LAN PoE W5500 │─────────▶│  Parse OSC → Podium State → Scene Logic  │
 │                       │  switch  │                                  │       │
 │ /crt/<id>/touch 0|1   │          │                       Route + Encode OSC │
 └───────────────────────┘          │                 │   │   │   │   │   │    │
                                    │   127.0.0.1: 8000 8001 8002 8003 8004 8005
                                    │          state brain eyes crt podiums pulse
                                    └──────────────────────────────────────────┘
```

1. Each CoreS3 board powers an AT42QT1011 capacitive sensor and reads its
   output. On every change (and once per second as a keep-alive) it sends an
   OSC message `/crt/<id>/touch ,i 0|1` over UDP to the Mac on port **9000**.
2. Node-RED debounces the four streams into a single state
   `N` (number of hands on, 0..4) plus a per-podium on/off vector.
3. Node-RED maps that state onto the interaction logic sheet and sends OSC
   cues to each receiving application on `127.0.0.1`.

### Interaction logic (from the logic sheet)

| N | Podiums off | CRT banks off | Pulse lines | Brain | Eyes |
|---|---|---|---|---|---|
| 0 | 0 | 0 | White, all 4 | Chaotic misfiring (`idle`) | Panic, bloodshot (stress 4) |
| 1 | 1 | 1 | 1 heartbeat, 3 white | Slower misfiring (`stress3`) | Stress 3 |
| 2 | 2 | 2 | 2 heartbeat, 2 white | Less misfiring (`stress2`) | Stress 2 |
| 3 | 3 | 3 | 3 heartbeat, 1 white | Calm, more colour (`stress1`) | Stress 1 |
| 4 | 4 | 4 (all) | 4 heartbeat, synced | Black → rainbow (`finale`) | Black → opening eye → nature (stress 0) |

Podium *i*, pulse line *i* and CRT bank *i* are tied together: when a hand is on
podium *i*, its screen goes off, its pulse line switches to heartbeat, and CRT
bank *i* goes off. The finale holds for as long as all four hands stay on and
ends the moment one lifts.

---

## 2. Network

Direct wired link, all static. `192.168.0.1` is the router/gateway:

| Device | IP | Notes |
|---|---|---|
| Router / gateway | `192.168.0.1` | Boards' static config uses this as gateway/DNS |
| Mac wired adapter (`en8`, USB 10/100/1000 LAN) | `192.168.0.39/24` | Set manually in System Settings → Network |
| Podium 1 board | `192.168.0.201` | MAC `02:00:C3:53:00:01` |
| Podium 2 board | `192.168.0.202` | MAC `02:00:C3:53:00:02` |
| Podium 3 board | `192.168.0.203` | MAC `02:00:C3:53:00:03` |
| Podium 4 board | `192.168.0.204` | MAC `02:00:C3:53:00:04` |
| Podium 5 board | `192.168.0.205` | MAC `02:00:C3:53:00:05` |
| Podium 6 board | `192.168.0.206` | MAC `02:00:C3:53:00:06` |

Boards are always static — there is no DHCP client, so their addresses
never drift even though the router may serve DHCP. A PoE switch connects
everything; the boards are powered by PoE through the M5Stack Base LAN PoE.

| UDP port | Direction | Purpose |
|---|---|---|
| 9000 | board → Mac | OSC touch messages (Node-RED listens here) |
| 9001 | Mac → board | Text commands to a board (`recal`) |
| 8000–8005 | Node-RED → apps on `127.0.0.1` | OSC show cues (see §4) |

> Only one program can own UDP 9000 on the Mac. Don't run
> `tools/osc_listen.py` and Node-RED at the same time.

---

## 3. Firmware (`cores3-eth-test/`)

### Hardware per podium

- M5Stack **CoreS3 SE** on a **Base LAN PoE v1.2** (W5500 Ethernet, PoE powered)
- **AT42QT1011** capacitive touch breakout on **Port A** (red Grove):
  - GPIO2 → sensor **VDD** (3.3 V, driven by the board; never 5 V)
  - GPIO1 ← sensor **OUT**
  - GND ↔ GND
  - Leave the Grove 5 V (red) wire **disconnected**

The sensor self-calibrates at power-up, so keep hands off the pad while a
board boots. The on-screen **RECAL** button (or sending the text `recal` to the
board's UDP 9001) power-cycles the sensor to recalibrate it.

### What the firmware does

- Debounces the sensor (40 ms ON / 40 ms OFF — longer than one 35 ms CAP1203
  sensing cycle, so each change is confirmed by a second conversion) and
  sends `/crt/<NODE_ID>/touch ,i 1|0` to `192.168.0.39:9000` on every change,
  repeated every 1 s as a keep-alive.
- Optional **release hold** (default 0) keeps a touch ON for that much longer
  after the OFF debounce, so a brief hand lift doesn't register as a release.
  A value already saved in flash survives reflashing; send `rel 0` to clear
  it. Adjustable with the
  on-screen **− / +** buttons (0–5 s, 250 ms steps) or `rel <ms>` over UDP
  9001, and saved in flash so it survives reboots.
- Skips sends while the Ethernet link is down so the UI never stalls.
- LCD shows `TOUCH: ON/OFF`, hold time, link/IP, node id, and the last
  received UDP text. If the W5500 isn't detected (e.g. flashed on USB without
  the base) touch and UI still work; only networking is skipped.

### One source, four boards

All boards run identical source. The PlatformIO environment sets `NODE_ID`,
which derives everything that must be unique:

| Env | `NODE_ID` | OSC address | MAC last byte | Static IP |
|---|---|---|---|---|
| `node1` | 1 | `/crt/1/touch` | `:01` | 192.168.0.201 |
| `node2` | 2 | `/crt/2/touch` | `:02` | 192.168.0.202 |
| `node3` | 3 | `/crt/3/touch` | `:03` | 192.168.0.203 |
| `node4` | 4 | `/crt/4/touch` | `:04` | 192.168.0.204 |

### CAP1203 (Qwiic) variant

Same single `main.cpp`, compiled with `-DTOUCH_CAP1203` via envs
`node1_cap` … `node4_cap` (same NODE_ID → same IP/MAC/OSC address). Swaps the
AT42QT1011 for a **SparkFun Qwiic CAP1203** 3-pad capacitive slider
(SEN-15344, I2C addr `0x28`) on Port A:

- **Wiring — standard Port A:** GPIO2 = **SDA**, GPIO1 = **SCL**
  (`PIN_CAP_SDA` / `PIN_CAP_SCL` in `main.cpp`).
  Board **VCC = external 3.3 V only** — never the red 5 V wire: the Qwiic
  board's I2C pull-ups go to VCC, so 5 V there would reach the ESP32 pins.
  GND common. Uses `M5.Ex_I2C` on `I2C_NUM_0` @ 100 kHz; the board's own
  pull-ups to 3.3 V are used.
- **Only CS3 is used** (`SENSOR_INPUT_ENABLE = 0x04`); CS1/CS2 are not wired.
  The screen shows `CAP1203: OK CS3=0/1`. **RECAL** / `recal` sends the
  chip's recalibration command instead of a power cycle. The sensing cycle
  is set to 35 ms (register `0x24 = 0x38`) to cut touch latency.
- **Touch detection uses the CS3 delta with hysteresis**, polled every 5 ms
  (one I2C read): ON at `delta >= thr`, OFF once `delta < thr − 25%` (e.g.
  64 / 48). The chip's latched status bit is no longer polled. The serial
  status line reports loop rate, worst loop gap and slow loops (> 20 ms).
- Configured at init: multi-touch blocking **disabled**, max-duration
  auto-recal **disabled** (5-min holds are not recalibrated away).
- **Sensitivity is adjustable live, 1–32 in 1x steps**: the on-screen
  **SENSITIVITY −/+** row steps `n` by one (default 32 = the old chip
  default), `sens <n>` over UDP 9001 sets it remotely (integers 1–32), and
  the value is saved per board in flash. `n` is emulated from the chip's
  power-of-two multipliers by raising the CS3 touch threshold to match.
  Next to it a **SIGNAL / THR** readout shows the CS3 delta vs its
  threshold — a touch registers when signal > threshold, so aim for idle
  near 0 and a held hand well above.

### Build and flash

Requirements: PlatformIO Core (`~/.platformio/penv/bin/pio`, 6.1.19; the
`platform = espressif32@6.5.0` pin matters — see `cores3-eth-test/AGENTS.md`).

```bash
cd cores3-eth-test
PIO=~/.platformio/penv/bin/pio

$PIO run -e node1              # build only
$PIO run -e node1 -t upload    # flash the board on USB (/dev/cu.usbmodem14101)
$PIO device monitor            # 115200 baud serial log
```

Flash one board at a time over USB-C, choosing `-e node1` … `-e node4` for
the podium it will live in. The screen shows `Node N  Dest: 192.168.0.39:9000`
so you can tell boards apart afterwards; label the cases too.

Flashing on USB without the PoE base shows `W5500 NOT DETECTED` — that's
expected. Once the board is on its base and PoE, the line changes to
`Link: ON  IP: 192.168.0.20N`.

### Ethernet firmware updates and OSC control (nodes 1–6)

Each board needs one initial USB flash of the new firmware, using
`pio run -e nodeN_cap -t upload --upload-port /dev/cu.usbmodemNNNNN`.
Use its actual node ID (1–6). The existing default 16 MB partition table
already has two OTA app slots; no partition migration is needed. Keep the
same node-specific build and verification key in subsequent updates.

From `cores3-eth-test/`, with Python 3, OpenSSL and PlatformIO installed:

```bash
python3 network_control.py upload --node 2
python3 network_control.py upload --node all
python3 network_control.py upload --node 2 --host 192.168.0.202
python3 -m unittest -v test_network_control
```

The uploader builds the matching `nodeN_cap` image, checks the connected
node ID and CAP variant, signs a fresh board challenge plus the image size
and SHA-256 hash, and streams the app image over TCP 9002. The board checks
the RSA-2048/SHA-256 signature before writing the inactive slot, then
checks the streamed image hash before activating it and rebooting. Invalid,
truncated or timed-out transfers do not replace the running image. There
is no automatic rollback after a successfully installed image fails at
runtime; retain USB access for recovery. Uploads are authenticated, not
encrypted. Touch/UI/control processing pauses during an authenticated image
transfer (maximum 120 s total, 10 s idle timeout). Recalibrate hands-off
if necessary after reboot.

The private signing key was generated outside the repository at
`~/.local/share/brain-burning-man/firmware-signing.pem` (owner-only access).
Back it up securely; never commit or share it. Use `--key /path/to/key` on
another trusted host. Only the public key is embedded in
`src/ethernet_update.h`. A new unrelated key will not authorize updates;
key replacement needs an update signed by the old key or a USB flash.
No key or password is sent over the network. All-board updates run
sequentially and stop at the first failure. They use 192.168.0.201–.206;
for boards on other addresses, update nodes individually with `--host`.

OSC messages are received on UDP 9001. Send individual commands to a board's
IP, or `/crt/all/...` to the subnet broadcast address (192.168.0.255 for
this installation). Broadcast may be blocked by the LAN; alternatively
unicast the all-address message to each board. OSC controls are not
authenticated: keep UDP 9001 on a trusted installation LAN.

| Action | Individual address | All-board address | Argument |
|---|---|---|---|
| Sensitivity | `/crt/2/sensitivity` | `/crt/all/sensitivity` | OSC int32, 1–32 |
| Extra release hold | `/crt/2/release_hold` | `/crt/all/release_hold` | OSC int32 milliseconds, 0–5000 |
| Recalibrate | `/crt/2/recalibrate` | `/crt/all/recalibrate` | No arguments |

Replace `2` with the desired node ID. Sensitivity and release hold persist
in flash; unchanged values do not write again. Sensitivity applies only to
CAP1203 builds. Recalibration requires hands off all targeted pads.
Single OSC messages only (no bundles, floats or scheduled timetags); invalid
addresses, argument types/ranges, padding and oversized packets are rejected.
UDP delivery is unacknowledged. The existing UDP text commands still work.

```bash
python3 network_control.py osc --node 2 sensitivity 16
python3 network_control.py osc --node all release_hold 0
python3 network_control.py osc --node all recalibrate
python3 network_control.py osc --node 2 --host 192.168.0.202 recalibrate
```

Boards use static 192.168.0.201–.206 addressing and send OSC to host
192.168.0.39:9000. This adds control/update endpoints, not host discovery
or support for nodes 5–6 in the separate Node-RED flow.

#### Open Stage Control layout

`open-stage-control/crt-boards.json` is a session for Open Stage
Control **1.6.1** that drives the table above from a touchscreen: six
per-board panels plus an "ALL BOARDS" panel that unicasts
`/crt/all/...` to every board (.201–.206) and mirrors the per-board
faders. Loading the session sends nothing; only moving a fader or
tapping a button transmits.

Regenerate it after edits to `open-stage-control/make_layout.py` with:

```bash
python3 open-stage-control/make_layout.py
```

Run it headless (no window) with:

```bash
/Applications/open-stage-control.app/Contents/MacOS/open-stage-control \
  /Applications/open-stage-control.app/Contents/Resources/app/index.js \
  --no-gui --port 8080 \
  --load "$PWD/open-stage-control/crt-boards.json"
```

then open `http://127.0.0.1:8080` (or the Mac's LAN IP on another
device). Use any free port except 8000–8005 and 9000/9001, which are
already spoken for. The boards send no feedback, so the faders do not
reflect their stored sensitivity/release-hold values — treat them as
"sends on change", not a live readout.

### Quick network test without Node-RED

```bash
# On the Mac: watch raw touch packets from the boards
python3 cores3-eth-test/tools/osc_listen.py 9000      # or: nc -ul 9000

# Send a recalibrate command to podium 2
echo recal | nc -u -w1 192.168.0.202 9001
```

---

## 4. Node-RED (`node-red/`)

### Install / run

Node-RED is installed globally via npm (Node 22).

```bash
node-red                     # then open http://127.0.0.1:1880
```

For a show machine, make it start on boot:

```bash
npm install -g pm2
pm2 start node-red && pm2 save && pm2 startup
```

### Import the flow

1. In the editor: hamburger menu → **Import** → *select a file to import* →
   `node-red/flows.json` → **Import**. A tab named **Brain** appears.
2. Open **Route + Encode OSC** and edit the `TARGETS` block so each target's
   port matches the application that should receive it (see table below).
3. Click **Deploy**. The `udp in` node should show *listening* and
   **Podium State** should show `N=0 [0 0 0 0]`.

The deployed flow is saved in `~/.node-red/flows.json`, so it survives restarts.
Any time you edit a function node you must **Deploy** again for it to take effect.

### Node-by-node

```
udp in :9000 → Parse OSC → Podium State → Scene Logic → Route + Encode OSC → udp out
                                 └→ Scene summary → debug
```

| Node | Purpose |
|---|---|
| **udp in** (9000) | Receives raw UDP datagrams from the boards as a byte Buffer. |
| **Parse OSC** | Decodes OSC; keeps only `/crt/<id>/touch` with an int arg → `{topic:"touch", podium, touched}`. Anything else is dropped. Never throws on bad packets. |
| **Podium State** | The debounce / truth layer. Hand on = instant. Hand off = `RELEASE_GRACE_MS` (500 ms) grace so a slip doesn't register. A board silent for `OFFLINE_MS` (5 s) while "on" is forced off with a `podium X offline` warning. Emits `{topic:"state", N, podiums:[..], changed}` **only on change**. Status under the node shows `N=2 [1 0 1 0]`. Accepts `topic:"sim"` from the test injects. |
| **Scene Logic** | Maps N / podium vector to every cue in the logic table. Emits the full scene on each state change and on every `resend`. Finale = `N === 4`. |
| **Route + Encode OSC** | `TARGETS` table (ip/port per target) at the top — **the only config you normally edit**. Encodes `{address, args}` into an OSC 1.0 packet and sets `msg.ip`/`msg.port`. |
| **udp out** | Address/port left blank so it sends each packet to `msg.ip:msg.port`. |
| **Scene summary** + debug | One readable line per state change, e.g. `N=4 [1 1 1 1]  podium 2 ON  -> brain=finale eyes=finale (stress 0)  *** FINALE ON ***`. Best thing to watch during tests. |
| **Resend scene (10s)** inject | Fires 2 s after deploy, then every 10 s, so an app launched late receives the current scene. |
| **Sim P1 ON … P4 OFF** injects | Fake touches for testing without boards. (They don't repeat, so a simulated "on" is declared offline after `OFFLINE_MS`; raise it temporarily for long bench tests.) |
| **parsed touch / state changes / scene out** debugs | Raw views at each stage. `scene out` is off by default (19 messages per event). |

### OSC cues emitted

All to `127.0.0.1`; ports are the defaults in `TARGETS` and are meant to be
changed to whatever each application listens on.

| Target | Port | Address | Args |
|---|---|---|---|
| state | 8000 | `/brain/n` | int N (0–4) |
| state | 8000 | `/finale` | 0 / 1 |
| brain | 8001 | `/brain/scene` | `idle` / `stress3` / `stress2` / `stress1` / `finale` |
| brain | 8001 | `/brain/level` | int N |
| eyes | 8002 | `/eyes/stress` | 4 / 3 / 2 / 1 / 0 (for N = 0..4) |
| eyes | 8002 | `/eyes/scene` | `panic` / `stress3` / `stress2` / `stress1` / `finale` |
| crt | 8003 | `/crt/bank/<1-4>` | 1 = bank on, 0 = bank off (bank i follows podium i) |
| crt | 8003 | `/crt/banks_off` | int N |
| podiums | 8004 | `/podium/<1-4>/screen` | 1 = screen on, 0 = screen off |
| pulse | 8005 | `/pulse/<1-4>/mode` | `white` / `heartbeat` |

Every cue is re-sent every 10 s, so receivers should treat them as state
(idempotent), not as one-shot triggers.

### Tuning knobs

| Where | Constant | Default | Meaning |
|---|---|---|---|
| Board firmware | `releaseHoldMs` (`rel <ms>` / − + buttons) | 1500 | How long a touch stays ON after the pad lets go; persisted per board |
| Podium State | `RELEASE_GRACE_MS` | 500 | Extra grace in Node-RED on top of the board's release hold; keep small (covers a lost packet) |
| Podium State | `OFFLINE_MS` | 5000 | Silence from a board before it's forced off |
| Podium State | `WATCHDOG_MS` | 1000 | How often the offline check runs |
| Route + Encode OSC | `TARGETS` | 8000–8005 | ip/port per receiving app |
| Scene Logic | scene name tables | — | Rename scenes / levels to match your media software |

Not implemented (deliberately open from the logic sheet): a finale timeout /
"things fall apart again" sequence. It would be a few lines in **Scene Logic**.

---

## 5. Bring-up checklist

1. Mac `en8` set to `192.168.0.39/24`. Nothing else listening on UDP 9000.
2. Start Node-RED, import/deploy the flow, confirm `udp in` says *listening*.
3. Open the Debug sidebar; filter to **scene summary**.
4. Power the boards on PoE, hands off the pads for ~1 s while they calibrate.
   Each screen should show `TOUCH: OFF`, `Link: ON  IP: 192.168.0.20N`.
5. Touch each pad in turn: Podium State status should go `N=1 [1 0 0 0]` etc.
   and the summary line should name the right podium. If a pad maps to the
   wrong podium number, that board was flashed with the wrong `-e nodeN`.
6. All four hands on → `*** FINALE ON ***`; lift one → `*** FINALE OFF ***`.
7. Point `TARGETS` at the real application ports and verify each app reacts.

## 6. Troubleshooting

| Symptom | Likely cause |
|---|---|
| `udp in` node shows an error / not listening | Something else owns port 9000 (`osc_listen.py`, `nc`). Quit it, redeploy. |
| Board screen `W5500 NOT DETECTED` | Board not seated on the PoE base, or on USB power only. Expected during flashing. |
| Board screen `Link: OFF` | Cable / switch / PoE problem. Firmware stops sending while link is off. |
| `Computer: Fail` on screen / `OSC=FAIL` in serial | Board has link but 192.168.0.39 doesn't answer (Mac en8 not configured or not on this switch). Touch still works; sends retry every 5 s. |
| `podium X offline` in debug with a hand on the pad | Node-RED hasn't heard from that board for `OFFLINE_MS`. Check the board's link line. With Sim injects this is normal after 5 s. |
| Two boards flicker / one never appears | Two boards flashed with the same `-e nodeN` (duplicate IP + MAC). Reflash one. |
| `CAP1203: NOT FOUND` on screen (`_cap` builds) | No/weak 3.3 V at the board's VCC pin, no common GND, or SDA/SCL swapped (yellow=GPIO1=SDA, blue=GPIO2=SCL). Wires must land on the board's 3.3 V-side pins, never the 5 V rail. |
| Touch holds fine on USB but drops after a few seconds on PoE only | Board is floating (PoE is isolated) so the visitor has no ground return. Confirmed by touching board GND with the other hand fixing it. Fix: conductive plate under the standing platform wired to board GND, bond metal frame to GND, common earth for all podiums. Not a firmware/sensor issue. |
| Touch stuck ON after power-up | Hand was on the pad during calibration. Press **RECAL** on the screen or `echo recal \| nc -u -w1 192.168.0.20N 9001`. |
| Edits to a function node do nothing | Not deployed yet — click **Deploy**. |
# BrainCapacitiveTouchEsp32
