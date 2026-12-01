#!/usr/bin/env python3
"""Generate crt-boards.json: an Open Stage Control 1.6.1 session controlling
the six Brain podium boards over OSC (UDP 9001).

Facts this layout relies on (verified against the 1.6.1 client source/docs):
- Session envelope: {"session": <root widget>, "version": "1.6.1",
  "type": "Open Stage Control session"}.
- Widgets are flat dicts of properties; missing props get defaults.
- Geometry left/top/width/height accept percentage strings; a panel with
  layout "default" positions children absolutely.
- Fader "steps" = number of evenly spaced values incl. endpoints
  (32 -> every integer in 1..32; 101 -> every 50 ms in 0..5000).
- Button prop "on": null sends a message with zero arguments (typetag ","),
  which is exactly what the boards' recalibrate command parses.
- "default" sets the initial value WITHOUT sending (creation path calls
  setValue(v) with no send flag), so loading this session emits nothing.
- script context: `value` (new value), `id`; helpers set(id,v,{send:false})
  (wildcards allowed, emitter excluded) and send(target,address,...args).

Run:  python3 make_layout.py   -> writes crt-boards.json next to this file.
"""

import json
import os

NODES = range(1, 7)                       # podiums 1..6
IP = {n: "192.168.50.2%02d" % n for n in NODES}
TARGET = {n: "%s:9001" % IP[n] for n in NODES}
ALL_TARGETS = [TARGET[n] for n in NODES]  # unicast to all six, no broadcast

SENS_MIN, SENS_MAX = 1, 32                # firmware range
REL_MIN, REL_MAX, REL_STEP = 0, 5000, 50  # ms
# Initial on-screen values (display only, never sent). Boards send no
# feedback, so match what each board is known to store: firmware defaults
# are 32x / 0 ms; node 1 is stored at 2x.
SENS_DEFAULT = {1: 2}
SENS_FIRMWARE_DEFAULT, REL_DEFAULT = 32, 0

# Distinct accent per board panel; ALL panel is orange.
BOARD_COLORS = ["#7fc97f", "#beaed4", "#fdc086",
                "#80b1d3", "#fbb4ae", "#b3cde3"]
ALL_COLOR = "#ff7f00"


def geom(left, top, width, height):
    """Every widget gets % geometry -> nothing hardcodes pixels."""
    return {"left": "%s%%" % left, "top": "%s%%" % top,
            "width": "%s%%" % width, "height": "%s%%" % height}


def text(value, left, top, width, height, color=None, css=None):
    w = {"type": "text", "value": value,
         "label": False, "interaction": False}
    w.update(geom(left, top, width, height))
    if color:
        w["colorText"] = color
    if css:
        w["css"] = css
    return w


def fader(wid, address, target, rng, steps, default, script=None):
    w = {"type": "fader", "id": wid, "label": False,
         "address": address, "target": target, "horizontal": True,
         "range": {"min": rng[0], "max": rng[1]},
         "steps": steps,               # count of evenly spaced values
         "decimals": 0, "typeTags": "i",
         "default": default,           # display value only; NOT sent on load
         }
    if script:
        w["script"] = script
    return w


def step_button(wid, fader_id, delta, lo, hi, label):
    """bypass:true so it never sends itself; its script steps the fader,
    which then sends the value with its own address/typetag. The `if (value)`
    guard keeps the tap-mode reset-to-off from firing a second step."""
    return {
        "type": "button", "id": wid, "label": label,
        "bypass": True, "on": 1, "off": 0, "mode": "tap",
        "script": ("if (value) { var v = get('%s') + %d; "
                   "if (v < %d) v = %d; if (v > %d) v = %d; "
                   "set('%s', v) }" % (fader_id, delta, lo, lo, hi, hi,
                                      fader_id)),
    }


def recal_button(wid, address, target):
    """on:null -> the emitted OSC message carries zero arguments (typetag
    ","), matching the boards' strict recalibrate parser."""
    return {"type": "button", "id": wid, "label": "RECAL",
            "address": address, "target": target,
            "on": None, "off": 0, "mode": "tap"}


def sens_row(prefix_id, fader_id, address, target, y, script=None,
             default=SENS_FIRMWARE_DEFAULT):
    """[-] | fader | [+]  -> widgets at row y (percent of parent)."""
    return [
        step_button("btn_minus_" + prefix_id, fader_id, -1,
                    SENS_MIN, SENS_MAX, "-"),
        fader(fader_id, address, target,
              (SENS_MIN, SENS_MAX), SENS_MAX - SENS_MIN + 1, default, script),
        step_button("btn_plus_" + prefix_id, fader_id, +1,
                    SENS_MIN, SENS_MAX, "+"),
    ]


def rel_row(prefix_id, fader_id, address, target, y):
    return [
        step_button("btn_minus_" + prefix_id, fader_id, -REL_STEP,
                    REL_MIN, REL_MAX, "-"),
        fader(fader_id, address, target,
              (REL_MIN, REL_MAX), REL_MAX // REL_STEP + 1, REL_DEFAULT),
        step_button("btn_plus_" + prefix_id, fader_id, +REL_STEP,
                    REL_MIN, REL_MAX, "+"),
    ]


def place_sens_row(widgets):
    widgets[0].update(geom(2, 26, 14, 13))    # [-]
    widgets[1].update(geom(18, 26, 64, 13))   # fader
    widgets[2].update(geom(84, 26, 14, 13))   # [+]
    return widgets


def place_rel_row(widgets):
    widgets[0].update(geom(2, 56, 14, 13))
    widgets[1].update(geom(18, 56, 64, 13))
    widgets[2].update(geom(84, 56, 14, 13))
    return widgets


def board_panel(n):
    """One podium board: title, sens row, release row, RECAL."""
    prefix = "sens_%d" % n
    children = [
        text("NODE %d · %s" % (n, IP[n]), 0, 0, 100, 11,
             css="font-size:90%; text-align:center"),
        text("Sensitivity @{sens_%d}x" % n, 2, 13, 96, 11),
        text("Release hold @{rel_%d} ms" % n, 2, 43, 96, 11),
        recal_button("recal_%d" % n, "/crt/%d/recalibrate" % n, TARGET[n]),
    ]
    children[3].update(geom(2, 74, 96, 22))
    children += place_sens_row(sens_row(
        "sens_%d" % n, "sens_%d" % n,
        "/crt/%d/sensitivity" % n, TARGET[n], 26,
        default=SENS_DEFAULT.get(n, SENS_FIRMWARE_DEFAULT)))
    children += place_rel_row(rel_row(
        "rel_%d" % n, "rel_%d" % n,
        "/crt/%d/release_hold" % n, TARGET[n], 56))

    panel = {"type": "panel", "id": "panel_%d" % n, "label": False,
             "layout": "default", "scroll": False,
             "colorWidget": BOARD_COLORS[n - 1],
             "widgets": children}
    return panel


def all_panel():
    """ALL BOARDS: same rows but addressing /crt/all/* to all six targets.
    The faders' scripts mirror the per-board faders ({send:false}) so the UI
    stays consistent without sending six extra messages."""
    children = [
        text("Sensitivity @{all_sens}x", 1, 8, 17, 40),
        text("Release @{all_rel} ms", 1, 52, 17, 40),
    ]
    sens = sens_row("all_sens", "all_sens", "/crt/all/sensitivity",
                    ALL_TARGETS, 8,
                    script="set('sens_*', value, {send:false})")
    rel = rel_row("all_rel", "all_rel", "/crt/all/release_hold",
                  ALL_TARGETS, 52)
    rel[1]["script"] = "set('rel_*', value, {send:false})"
    for row, y in ((sens, 8), (rel, 52)):
        row[0].update(geom(19, y, 6, 40))     # [-]
        row[1].update(geom(26, y, 52, 40))    # fader
        row[2].update(geom(79, y, 6, 40))     # [+]
    children += sens + rel
    recal = recal_button("recal_all", "/crt/all/recalibrate", ALL_TARGETS)
    recal["label"] = "RECAL ALL"
    recal.update(geom(87, 8, 12, 84))
    children.append(recal)
    return {"type": "panel", "id": "panel_all", "label": False,
            "layout": "default", "scroll": False,
            "colorWidget": ALL_COLOR, "widgets": children}


def build():
    header = text("Brain podium boards — OSC control (UDP 9001)",
                  0, 0, 100, 6, css="font-size:150%; text-align:center")
    panels = [all_panel()]
    panels[0].update(geom(0, 6, 100, 22))
    # 3 columns x 2 rows of board panels filling the rest (y 28..100).
    for i, n in enumerate(NODES):
        p = board_panel(n)
        col, row = i % 3, i // 3
        p.update(geom("%.2f" % (col * 100.0 / 3),
                      28 + row * 36,
                      "%.2f" % (100.0 / 3), 36))
        panels.append(p)
    return {"session": {"type": "root", "layout": "default",
                        "scroll": False,
                        "widgets": [header] + panels},
            "version": "1.6.1",
            "type": "Open Stage Control session"}


if __name__ == "__main__":
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                       "crt-boards.json")
    with open(out, "w") as f:
        json.dump(build(), f, indent=2)
    print("wrote %s" % out)
