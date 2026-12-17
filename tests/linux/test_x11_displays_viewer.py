"""The viewer side of extra displays, run by test_x11_displays.py --viewer.

Drives the web viewer in Chromium like a person would, on a computer and on a phone
layout, against the isolated host of test_x11_displays.py (its own Xvfb "desktop"):

  - adds displays from the display panel and from the empty cell of the grid, and the
    viewer switches to "All displays" by itself: side by side for two, 2x2 for three or four
  - the picture holds each display where the overlay says (each display has its own
    colour, read back from the video)
  - Apps on a display's name chip opens the Windows panel on that display; an app picked
    there opens on that display only
  - a click on a display lands on the right window at the right spot, typing goes to the
    display clicked last, and nowhere else
  - enlarging one display shows it on its own; the button there goes back to the grid
  - removing a display from the panel asks first; the grid follows; displays removed
    elsewhere move the viewer back to the main display
"""

from __future__ import annotations

import json
import os
import re
import subprocess
import time
from pathlib import Path

from test_x11_displays import Fail, wait_until

ANDROID_UA = ("Mozilla/5.0 (Linux; Android 17; SM-S918B) AppleWebKit/537.36 "
              "(KHTML, like Gecko) Chrome/140.0.0.0 Mobile Safari/537.36")

STATE_JS = """(() => {
  const o = document.getElementById('gridOverlay');
  const panel = document.getElementById('panel');
  const v = document.querySelector('video');
  return {
    path: decodeURIComponent(location.pathname),
    overlay: !!o && !o.hidden,
    mode: o?.querySelector('.gridFrame')?.dataset.mode || '',
    tiles: [...document.querySelectorAll('#gridOverlay .gridTile:not(.single)')].map((t) => ({
      id: t.dataset.display, active: t.classList.contains('active'),
      name: t.querySelector('.gridChipName')?.textContent || '',
      apps: !!t.querySelector('.gridChipBtn[data-action="apps"]'),
    })),
    add: !!document.querySelector('#gridOverlay .gridAdd'),
    single: document.querySelector('#gridOverlay .gridTile.single .gridChipName')?.textContent || '',
    video: v ? [v.videoWidth, v.videoHeight] : null,
    panel: panel.open ? (panel.dataset.view || 'other') : '',
  };
})()"""

PANEL_JS = """(() => ({
  rows: [...document.querySelectorAll('#panelContent .displayRow')].map((r) => ({
    id: r.dataset.display, kind: r.dataset.kind || '',
    title: r.querySelector('.rowTitle')?.textContent, meta: r.querySelector('.rowMeta')?.textContent })),
  add: document.querySelector('#panelContent .addDisplayRow')?.textContent || '',
  full: document.querySelector('#panelContent .displayFull')?.textContent || '',
  apps: [...document.querySelectorAll('#panelContent .appRow')].map((r) => r.dataset.app),
  appsLabel: [...document.querySelectorAll('#panelContent .sectionLabel')].map((l) => l.textContent),
  picked: document.querySelector('#panelContent .windowsDisplays button[aria-pressed="true"]')?.dataset.display || '',
  windows: [...document.querySelectorAll('#panelContent .windowRow .rowTitle')].map((r) => r.textContent),
  status: document.querySelector('#panelContent .windowsStatus:not([hidden])')?.textContent || '',
}))()"""

# Colours read back from the video, at fractions of the picture.
SAMPLE_JS = """(points) => {
  const v = document.querySelector('video');
  if (!v || !v.videoWidth) return null;
  const c = document.createElement('canvas');
  c.width = v.videoWidth;
  c.height = v.videoHeight;
  const g = c.getContext('2d', { willReadFrequently: true });
  g.drawImage(v, 0, 0);
  return points.map(([x, y]) => Array.from(
    g.getImageData(Math.min(c.width - 1, Math.floor(x * c.width)), Math.min(c.height - 1, Math.floor(y * c.height)), 1, 1).data.slice(0, 3)));
}"""

# A window that changes colour 30 times a second: moving content on a display.
ANIMATOR = r'''
import ctypes, ctypes.util, sys, time
x = ctypes.CDLL(ctypes.util.find_library("X11"))
vp, ul, ci, cu = ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_uint
x.XOpenDisplay.restype = vp; x.XOpenDisplay.argtypes = [ctypes.c_char_p]
x.XDefaultRootWindow.restype = ul; x.XDefaultRootWindow.argtypes = [vp]
x.XCreateSimpleWindow.restype = ul
x.XCreateSimpleWindow.argtypes = [vp, ul, ci, ci, cu, cu, cu, ul, ul]
x.XStoreName.argtypes = [vp, ul, ctypes.c_char_p]
x.XMapWindow.argtypes = [vp, ul]
x.XSetWindowBackground.argtypes = [vp, ul, ul]
x.XClearWindow.argtypes = [vp, ul]
x.XFlush.argtypes = [vp]
d = x.XOpenDisplay(None)
w = x.XCreateSimpleWindow(d, x.XDefaultRootWindow(d), 100, 100, 800, 600, 0, 0, 0)
x.XStoreName(d, w, b"RX Motion")
x.XMapWindow(d, w)
i = 0
end = time.time() + float(sys.argv[1])
while time.time() < end:
    i += 1
    x.XSetWindowBackground(d, w, (i * 0x050301) & 0xffffff)
    x.XClearWindow(d, w)
    x.XFlush(d)
    time.sleep(1 / 30)
'''

FPS_JS = """(ms) => new Promise((resolve) => {
  const v = document.querySelector('video');
  let n = 0;
  const step = () => { n++; v.requestVideoFrameCallback(step); };
  v.requestVideoFrameCallback(step);
  setTimeout(() => resolve(n * 1000 / ms), ms);
})"""

COLOURS = {"main": (0xc0, 0x20, 0x30), "virtual-2": (0x20, 0xa0, 0x50),
           "virtual-3": (0x20, 0x50, 0xc0), "virtual-4": (0xd0, 0xa0, 0x20)}


def close(a, b, tol=48):
    return all(abs(int(x) - int(y)) <= tol for x, y in zip(a, b))


def host_pid(port):
    out = subprocess.run(["ss", "-ltnpH", f"sport = :{port}"], capture_output=True, text=True).stdout
    m = re.search(r"pid=(\d+)", out)
    return int(m.group(1)) if m else None


def cpu_seconds(pid):
    fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / 100.0   # utime + stime, in clock ticks of 1/100 s


def viewer_test(base, http, displays, xname, clients, logs, run, main_display, shots=None):
    from playwright.sync_api import sync_playwright

    shots = Path(shots) if shots else None
    if shots:
        shots.mkdir(parents=True, exist_ok=True)
    port = int(base.rsplit(":", 1)[1])
    probe_log = Path(logs) / "probe.log"
    notes = []

    def colour_display(did):
        slot = int(did.split("-")[1])
        rgb = COLOURS[did]
        run(["xsetroot", "-solid", "#%02x%02x%02x" % rgb], xname(slot))

    with sync_playwright() as pw:
        browser = pw.chromium.launch(headless=True)
        for kind in ("computer", "phone"):
            main_id = next(i for i in displays() if not i.startswith("virtual-") and i != "grid")
            if kind == "phone":
                ctx = browser.new_context(viewport={"width": 384, "height": 832}, device_scale_factor=3,
                                          is_mobile=True, has_touch=True, user_agent=ANDROID_UA)
                # Direct touch on "All displays": a tap clicks where it lands.
                ctx.add_init_script("localStorage.setItem('tailremote.display.grid', JSON.stringify({ touch: 'direct' }))")
            else:
                ctx = browser.new_context(viewport={"width": 1280, "height": 720})
            page = ctx.new_page()
            errors = []
            page.on("pageerror", lambda e: errors.append(f"pageerror: {e}"))
            page.on("console", lambda m: errors.append(f"console: {m.text}") if m.type == "error" else None)
            page.on("response", lambda r: errors.append(f"http {r.status} {r.url}") if r.status >= 400 else None)
            page.goto(base + "/")
            wait_until(lambda: page.evaluate(
                "(() => { const v = document.querySelector('video'); return v && v.videoWidth > 0; })()"),
                30, what=f"{kind}: video")

            def st():
                return page.evaluate(STATE_JS)

            def panel():
                return page.evaluate(PANEL_JS)

            def press(selector, toolbar=False):
                loc = page.locator(selector).first
                if toolbar and page.evaluate("document.getElementById('toolbar').classList.contains('collapsed')"):
                    # The dock hides itself after a while; its handle brings it back.
                    if kind == "computer":
                        page.locator("#revealBar").click()
                    else:
                        box = page.locator("#revealBar").bounding_box()
                        page.touchscreen.tap(box["x"] + box["width"] / 2, box["y"] + box["height"] / 2)
                    time.sleep(0.4)
                wait_until(lambda: loc.is_visible(), 10, what=f"{kind}: {selector}")
                if kind == "computer":
                    loc.click()
                else:
                    box = loc.bounding_box()
                    if not box or box["width"] <= 0:
                        raise Fail(f"{kind}: {selector} isn't shown")
                    x, y = box["x"] + box["width"] / 2, box["y"] + box["height"] / 2
                    if not page.evaluate("([x, y, s]) => !!document.elementFromPoint(x, y)?.closest(s)",
                                         [x, y, selector]):
                        raise Fail(f"{kind}: {selector} is covered")
                    page.touchscreen.tap(x, y)
                time.sleep(0.25)

            def tap_picture(fx, fy):
                """A click (or a tap) at fractions of the picture."""
                r = page.evaluate("(() => { const b = document.querySelector('video').getBoundingClientRect();"
                                  " return [b.left, b.top, b.width, b.height]; })()")
                x, y = r[0] + fx * r[2], r[1] + fy * r[3]
                hit = page.evaluate("([x, y]) => { const e = document.elementFromPoint(x, y);"
                                    " return e ? (e.id || e.className || e.tagName) : ''; }", [x, y])
                if hit not in ("screen", "stage") and "gridTile" not in str(hit):
                    raise Fail(f"{kind}: the picture at {fx:.2f},{fy:.2f} is covered by {hit!r}")
                if kind == "computer":
                    page.mouse.click(x, y)
                else:
                    page.touchscreen.tap(x, y)
                time.sleep(0.3)

            def colours_ok(tiles):
                points = [[t["x"] + t["w"] / 2, t["y"] + t["h"] / 2] for t in tiles]
                got = page.evaluate(SAMPLE_JS, points)
                want = [COLOURS["main" if t["id"] == main_id else t["id"]] for t in tiles]
                return got and all(close(g, w) for g, w in zip(got, want)), got

            def wait_grid(n, add, what):
                def ok():
                    s = st()
                    return (s["path"] == "/display/grid" and s["mode"] == "grid" and len(s["tiles"]) == n
                            and s["add"] == add and not s["panel"]) and s
                return wait_until(ok, 25, what=f"{kind}: {what}")

            def host_tiles():
                return displays()["grid"]["tiles"]

            def add_from_panel(expect_count):
                press("#displayButton", toolbar=True)
                wait_until(lambda: panel()["add"], 10, what=f"{kind}: Add display in the panel")
                label = panel()["add"]
                if f"{expect_count} of 4" not in label:
                    raise Fail(f"{kind}: add row says {label!r}, expected {expect_count} of 4")
                press("#panelContent .addDisplayRow")

            # ---- before: one display, nothing drawn on it
            s = st()
            if s["overlay"] or s["path"] != f"/display/{main_id}":
                raise Fail(f"{kind}: before adding: {s}")

            # ---- two displays: added from the panel, the viewer shows them side by side
            add_from_panel(1)
            wait_grid(2, False, "two displays side by side")
            colour_display("virtual-2")
            # The overlay can be there a moment before the first frame of the new size.
            def picture_is(aspect):
                w, h = st()["video"]
                return bool(h) and abs(w / h - aspect) <= 0.05
            wait_until(lambda: picture_is(32 / 9), 10, what=f"{kind}: a side by side picture")
            wait_until(lambda: colours_ok(host_tiles())[0], 15, what=f"{kind}: each display's colour (1x2)")

            # ---- three from the panel, four from the empty cell
            add_from_panel(2)
            wait_grid(3, True, "three displays and an empty cell")
            colour_display("virtual-3")
            press("#gridOverlay .gridAdd")
            wait_grid(4, False, "four displays")
            colour_display("virtual-4")
            wait_until(lambda: picture_is(16 / 9), 10, what=f"{kind}: a 2x2 picture")
            tiles = host_tiles()
            if [t["id"] for t in tiles] != [main_id, "virtual-2", "virtual-3", "virtual-4"]:
                raise Fail(f"{kind}: tiles {tiles}")
            if [t["id"] for t in st()["tiles"]] != [t["id"] for t in tiles]:
                raise Fail(f"{kind}: overlay {st()['tiles']} vs host {tiles}")
            if [t["apps"] for t in st()["tiles"]] != [False, True, True, True]:
                raise Fail(f"{kind}: Apps buttons {st()['tiles']}")
            wait_until(lambda: colours_ok(tiles)[0], 15, what=f"{kind}: each display's colour (2x2)")
            if shots:
                page.screenshot(path=str(shots / f"{kind}-grid-2x2.png"))

            # The host's work while four displays stream (one viewer): still, then all moving.
            pid = host_pid(port)
            cpu = moving = fps = None
            if pid:
                c0, t0 = cpu_seconds(pid), time.time()
                time.sleep(5)
                cpu = (cpu_seconds(pid) - c0) / (time.time() - t0) * 100
                if cpu > 200:
                    raise Fail(f"{kind}: host used {cpu:.0f}% CPU streaming four still displays")
                if kind == "computer":
                    anim = Path(logs) / "animator.py"
                    anim.write_text(ANIMATOR)
                    movers = [subprocess.Popen(["python3", str(anim), "12"], env={**os.environ, "DISPLAY": xd},
                                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                              for xd in (main_display, xname(2), xname(3), xname(4))]
                    try:
                        time.sleep(2)
                        c0, t0 = cpu_seconds(pid), time.time()
                        fps = page.evaluate(FPS_JS, 5000)
                        moving = (cpu_seconds(pid) - c0) / (time.time() - t0) * 100
                    finally:
                        for m in movers:
                            m.kill()
                            m.wait()
                    if moving > 300:
                        raise Fail(f"{kind}: host used {moving:.0f}% CPU with four moving displays")
                    if fps < 10:
                        raise Fail(f"{kind}: the viewer got {fps:.0f} frames a second with four moving displays")

            # ---- the panel: "All displays" first, no more adding
            press("#displayButton", toolbar=True)
            wait_until(lambda: panel()["rows"], 10, what=f"{kind}: display list")
            p = panel()
            if p["rows"][0]["kind"] != "grid" or p["rows"][0]["meta"] != "4 displays · 2 × 2":
                raise Fail(f"{kind}: first row {p['rows'][0]}")
            if p["add"] or "All 4 displays" not in p["full"]:
                raise Fail(f"{kind}: add {p['add']!r} full {p['full']!r}")
            page.keyboard.press("Escape")
            wait_until(lambda: not st()["panel"], 5, what=f"{kind}: panel closed")

            # ---- Apps on display 3's chip: the Windows panel on display 3, the app opens there only
            ready_before = probe_log.read_text().count("ready") if probe_log.exists() else 0
            press('#gridOverlay .gridTile[data-display="virtual-3"] .gridChipBtn[data-action="apps"]')
            wait_until(lambda: st()["panel"] == "windows" and panel()["apps"], 15, what=f"{kind}: app list")
            p = panel()
            if p["picked"] != "virtual-3" or "Open an app on Display 3" not in p["appsLabel"]:
                raise Fail(f"{kind}: picker {p['picked']!r} labels {p['appsLabel']}")
            page.locator("#panelContent .appSearch").fill("rx probe")
            wait_until(lambda: panel()["apps"] == ["rxtest-probe.desktop"], 5, what=f"{kind}: search narrows to the probe")
            press('#panelContent .appRow[data-app="rxtest-probe.desktop"]')
            x3 = xname(3)
            wait_until(lambda: probe_log.exists() and probe_log.read_text().count("ready") > ready_before, 15,
                       what=f"{kind}: the probe to start")
            line = [ln for ln in probe_log.read_text().splitlines() if ln.startswith("ready")][-1]
            if line.split()[1] != x3:
                raise Fail(f"{kind}: probe opened on {line.split()[1]}, display 3 is {x3}")
            for other in (main_display, xname(2), xname(4)):
                if "RX Probe" in clients(other):
                    raise Fail(f"{kind}: the probe shows on {other} too")
            wait_until(lambda: "RX Probe" in panel()["windows"], 10, what=f"{kind}: the probe in the window list")
            if shots:
                page.screenshot(path=str(shots / f"{kind}-apps-panel.png"))
            page.keyboard.press("Escape")
            wait_until(lambda: not st()["panel"], 5, what=f"{kind}: panel closed")
            time.sleep(0.5)

            # ---- a click on display 3 lands on the probe; typing goes there, and only there
            t3 = next(t for t in tiles if t["id"] == "virtual-3")
            # Where the window manager put the probe (openbox centres it on an empty display).
            info = run(["xwininfo", "-name", "RX Probe"], x3)
            ax = int(re.search(r"Absolute upper-left X:\s+(-?\d+)", info).group(1))
            ay = int(re.search(r"Absolute upper-left Y:\s+(-?\d+)", info).group(1))
            want = (200, 150)   # inside the 640x400 probe
            mark = len(probe_log.read_text().splitlines())
            tap_picture(t3["x"] + (ax + want[0]) / 1920 * t3["w"], t3["y"] + (ay + want[1]) / 1080 * t3["h"])

            def events():
                return probe_log.read_text().splitlines()[mark:]
            wait_until(lambda: any(e.startswith("button") for e in events()), 10, what=f"{kind}: the click")
            bx, by = map(int, next(e for e in events() if e.startswith("button")).split()[1:3])
            tol = 1920 / (page.viewport_size["width"] / 2) * 2 + 2   # two screen pixels of the tile
            if abs(bx - want[0]) > tol or abs(by - want[1]) > tol:
                raise Fail(f"{kind}: click landed at {bx},{by} of the probe, expected {want} ±{tol:.0f}")
            wait_until(lambda: [t["id"] for t in st()["tiles"] if t["active"]] == ["virtual-3"], 5,
                       what=f"{kind}: display 3 outlined as the one typed into")
            page.keyboard.type("hi")
            wait_until(lambda: [e for e in events() if e.startswith("key")] == ["key h", "key i"], 10,
                       what=f"{kind}: typing on display 3")
            t2 = next(t for t in tiles if t["id"] == "virtual-2")
            tap_picture(t2["x"] + t2["w"] / 2, t2["y"] + t2["h"] / 2)
            wait_until(lambda: [t["id"] for t in st()["tiles"] if t["active"]] == ["virtual-2"], 5,
                       what=f"{kind}: display 2 outlined")
            page.keyboard.type("zz")
            time.sleep(1.2)
            if any(e == "key z" for e in events()):
                raise Fail(f"{kind}: typing meant for display 2 reached display 3: {events()}")

            # ---- enlarge display 4, then back to all displays
            press('#gridOverlay .gridTile[data-display="virtual-4"] .gridChipBtn[data-action="enlarge"]')
            wait_until(lambda: (lambda s: s["path"] == "/display/virtual-4" and s["mode"] == "single"
                                and s["single"] == "Display 4")(st()), 15, what=f"{kind}: display 4 on its own")
            wait_until(lambda: (lambda v: v and abs(v[0] / v[1] - 16 / 9) < 0.05)(st()["video"]), 10,
                       what=f"{kind}: a 16:9 picture")
            wait_until(lambda: (lambda g: g and close(g[0], COLOURS["virtual-4"]))(
                page.evaluate(SAMPLE_JS, [[0.5, 0.5]])), 15, what=f"{kind}: display 4's colour on its own")
            if shots:
                page.screenshot(path=str(shots / f"{kind}-enlarged.png"))
            press('#gridOverlay .gridChipBtn[data-action="back"]')
            wait_grid(4, False, "back to all displays")
            wait_until(lambda: colours_ok(tiles)[0], 15, what=f"{kind}: the grid again")

            # ---- remove display 4 from the panel: asked first, then the grid follows
            press("#displayButton", toolbar=True)
            press('#panelContent .displayRow[data-display="virtual-4"] .rowIconBtn.danger')
            confirm = page.locator("#panelContent .displayConfirmText").first
            wait_until(lambda: confirm.is_visible(), 5, what=f"{kind}: the question")
            if "Apps open on it will close" not in confirm.text_content():
                raise Fail(f"{kind}: asked {confirm.text_content()!r}")
            if "virtual-4" not in displays():
                raise Fail(f"{kind}: removed before the answer")
            press("#panelContent .displayConfirm .panelActionBtn.danger")
            wait_until(lambda: "virtual-4" not in displays(), 15, what=f"{kind}: display 4 removed")
            if st()["panel"]:
                page.keyboard.press("Escape")
            wait_grid(3, True, "three displays after removing one")

            # ---- removed elsewhere: the grid follows, then the viewer goes back to the main display
            code, _ = http("DELETE", "/api/displays/virtual-3")
            if code != 200:
                raise Fail(f"{kind}: DELETE virtual-3 {code}")
            wait_grid(2, False, "two displays after another viewer removed one")
            code, _ = http("DELETE", "/api/displays/virtual-2")
            if code != 200:
                raise Fail(f"{kind}: DELETE virtual-2 {code}")
            wait_until(lambda: (lambda s: s["path"] == f"/display/{main_id}" and not s["overlay"])(st()), 20,
                       what=f"{kind}: back on the main display")
            wait_until(lambda: (lambda g: g and close(g[0], COLOURS["main"]))(
                page.evaluate(SAMPLE_JS, [[0.5, 0.5]])), 15, what=f"{kind}: the main display's picture")

            if errors:
                raise Fail(f"{kind}: {errors[:5]}")
            notes.append(f"{kind}: 1x2, 2x2, apps, click+type, enlarge+back, remove"
                         + (f", host {cpu:.0f}% CPU for 4 still displays" if cpu is not None else "")
                         + (f", {moving:.0f}% CPU and {fps:.0f} fps with all 4 moving" if moving is not None else ""))
            ctx.close()
        browser.close()
    return "; ".join(notes)
