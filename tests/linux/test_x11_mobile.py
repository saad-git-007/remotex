#!/usr/bin/env python3
"""RemoteX phone-viewer test (Android Chrome emulation), isolated on a private Xvfb.

A Tk text box fills the private X screen and saves its contents to a file. Headless
Chromium is set up like Chrome on a Galaxy S23 Ultra (touch, mobile viewport,
Android user agent) and drives the viewer's touch UI:

  1. Soft-keyboard typing (IME commits arrive as text, not key codes), including
     characters missing from the US layout: ö ñ € ✓
  2. An IME composition (predictive text) is committed as one word
  3. Text pasted into the keyboard field reaches the remote text box
  4. Key bar layout: Ctrl, Ctrl+R, Ctrl+C, Ctrl+V, Ctrl+⇧+V, ⇧+◀ (no Super / Alt / Shift)
  5. ⇧+◀ selects on the host, and Ctrl+C copies that selection to the phone clipboard
  6. Ctrl+V pastes the phone clipboard into the remote text box
  7. Ctrl+⇧+V (terminal paste) also syncs the phone clipboard first
  8. Sticky Ctrl then a typed letter is a shortcut (Ctrl+A), not the letter
  9. With Caps Lock on, typed text still arrives exactly as committed
 10. After the host stops (SIGTERM), the keyboard map is exactly as before
 11. The Ctrl+R key reaches the app as a shortcut
 12. Mouse dock layout: the bigger dock only where it fits below the picture, and
     nothing (transfer queue, stats HUD, keyboard button) overlaps or leaves the screen
 13. Toolbar and Settings: the toolbar runs the screen's width with every button
     tappable (full screen enters and leaves); Settings sizes the mouse from 25% to 200%
     with the slider (real touch drags), the -/+ buttons and Reset, as far as it fits,
     keeps the size after a reload, and the dock's buttons and wheel still click and
     scroll on the host at 50% and at the biggest size

Usage: python3 tests/linux/test_x11_mobile.py --bin linux/build/remotex [--display :76]
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

TK_APP = r"""
import os, sys, tkinter as tk
out = sys.argv[1]
root = tk.Tk()
root.geometry('1280x720+0+0')
root.title('rx-text')
text = tk.Text(root, font=('DejaVu Sans', 18))
text.pack(fill='both', expand=True)
def terminal_paste(_event):
    try:
        text.insert('insert', '[CSV]' + root.clipboard_get())
    except tk.TclError:
        text.insert('insert', '[CSV-empty]')
    return 'break'
text.bind('<Control-Key-V>', terminal_paste)   # Ctrl+Shift+V
def ctrl_r(_event):
    text.insert('insert', '[CR]')
    return 'break'
text.bind('<Control-Key-r>', ctrl_r)
def record(tag, stop=False):
    # Mouse buttons and the wheel, for the dock checks: kept in a file of their own.
    def handler(_event):
        with open(out + '.clicks', 'a') as f:
            f.write(tag + '\n')
        return 'break' if stop else None
    return handler
text.bind('<ButtonPress-1>', record('L'), add='+')
text.bind('<ButtonPress-2>', record('M', True))  # no middle-click paste
text.bind('<ButtonPress-3>', record('R'), add='+')
text.bind('<Button-4>', record('U'), add='+')
text.bind('<Button-5>', record('D'), add='+')
def dump():
    with open(out + '.tmp', 'w', encoding='utf-8') as f:
        f.write(text.get('1.0', 'end-1c'))
    os.replace(out + '.tmp', out)
    root.after(120, dump)
def grab_focus():
    text.focus_force()
    root.after(500, grab_focus)
dump()
grab_focus()
root.mainloop()
"""

PRELOAD = r"""
(() => {
  window.__rx = {};
  const B = window.RTCPeerConnection;
  window.RTCPeerConnection = class extends B {
    constructor(...a) { super(...a); window.__rx.peer = this; }
  };
})();
"""

STATS = """(async () => {
  const pc = window.__rx.peer; if (!pc) return {};
  const s = await pc.getStats(); let v = null;
  for (const x of s.values()) if (x.type === 'inbound-rtp' && x.kind === 'video') v = x;
  return { state: pc.connectionState, f: v ? v.framesDecoded : 0 };
})()"""

ANDROID_UA = ("Mozilla/5.0 (Linux; Android 17; SM-S918B) AppleWebKit/537.36 "
              "(KHTML, like Gecko) Chrome/143.0.0.0 Mobile Safari/537.36")


def _assert(cond, msg):
    if not cond:
        raise AssertionError(msg)


def toggle_caps_lock(display: str) -> None:
    """Press Caps Lock once on the private X server (XTEST), like a local keyboard."""
    x11 = ctypes.CDLL("libX11.so.6")
    xtst = ctypes.CDLL("libXtst.so.6")
    x11.XOpenDisplay.restype = ctypes.c_void_p
    x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
    x11.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
    x11.XKeysymToKeycode.restype = ctypes.c_ubyte
    x11.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
    x11.XCloseDisplay.argtypes = [ctypes.c_void_p]
    xtst.XTestFakeKeyEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
    dpy = x11.XOpenDisplay(display.encode())
    if not dpy:
        raise RuntimeError("cannot open the test display")
    kc = x11.XKeysymToKeycode(dpy, 0xFFE5)  # XK_Caps_Lock
    xtst.XTestFakeKeyEvent(dpy, kc, 1, 0)
    xtst.XTestFakeKeyEvent(dpy, kc, 0, 0)
    x11.XSync(dpy, 0)
    x11.XCloseDisplay(dpy)


def caps_lock_on(env) -> bool:
    q = subprocess.run(["xset", "q"], env=env, capture_output=True, text=True, timeout=5).stdout
    return "Caps Lock:   on" in q


def wait_for(fn, timeout, what):
    end = time.monotonic() + timeout
    last = None
    while time.monotonic() < end:
        last = fn()
        if last:
            return last
        time.sleep(0.1)
    raise AssertionError(f"timed out waiting for {what} (last={last!r})")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    ap.add_argument("--display", default=":76")
    ap.add_argument("--port", type=int, default=17472)
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    if os.environ.get("DISPLAY") == args.display:
        print("refusing to run on the session display", file=sys.stderr)
        return 2

    binary = str(Path(args.bin).resolve())
    web_dir = Path(__file__).resolve().parents[2] / "web"
    tmp = Path(tempfile.mkdtemp(prefix="remotex-mobile-"))
    (tmp / "home").mkdir()
    (tmp / "run").mkdir(mode=0o700)
    env = {k: v for k, v in os.environ.items()
           if k not in ("WAYLAND_DISPLAY", "XAUTHORITY", "HYPRLAND_INSTANCE_SIGNATURE")}
    env.update(DISPLAY=args.display, HOME=str(tmp / "home"), XDG_CONFIG_HOME=str(tmp / "cfg"),
               XDG_RUNTIME_DIR=str(tmp / "run"), LANG="C.UTF-8", LC_ALL="C.UTF-8")
    out_file = tmp / "text.txt"
    (tmp / "tkapp.py").write_text(TK_APP)
    procs: list[subprocess.Popen] = []
    results: list[tuple[str, bool, str]] = []

    def spawn(cmd, log):
        p = subprocess.Popen(cmd, env=env, stdout=open(tmp / log, "wb"), stderr=subprocess.STDOUT,
                             start_new_session=True)
        procs.append(p)
        return p

    def check(name, fn):
        try:
            results.append((name, True, fn() or ""))
        except Exception as e:  # noqa: BLE001
            results.append((name, False, f"{type(e).__name__}: {e}"))

    def remote_text():
        try:
            return out_file.read_text(encoding="utf-8")
        except FileNotFoundError:
            return ""

    def host_clipboard():
        return subprocess.run(["xclip", "-selection", "clipboard", "-o"], env=env,
                              capture_output=True, timeout=5).stdout.decode("utf-8", "replace")

    try:
        spawn(["Xvfb", args.display, "-screen", "0", "1280x720x24", "-nolisten", "tcp",
               "+extension", "RANDR"], "xvfb.log")
        wait_for(lambda: Path(f"/tmp/.X11-unix/X{args.display.lstrip(':')}").exists(), 10, "Xvfb")
        time.sleep(0.3)
        spawn([sys.executable, str(tmp / "tkapp.py"), str(out_file)], "tk.log")
        wait_for(lambda: out_file.exists(), 10, "Tk text box")
        keymap_before = subprocess.run(["xmodmap", "-pke"], env=env, capture_output=True,
                                       text=True, timeout=5).stdout
        host = spawn([binary, "up", "--no-serve", "--allow-local", "--port", str(args.port),
               "--web-dir", str(web_dir)], "host.log")
        base = f"http://127.0.0.1:{args.port}"

        def host_up():
            try:
                urllib.request.urlopen(base + "/api/status", timeout=1).read()
                return True
            except Exception:  # noqa: BLE001
                return False
        wait_for(host_up, 15, "remotex host")

        from playwright.sync_api import sync_playwright
        with sync_playwright() as pw:
            browser = pw.chromium.launch(headless=True)
            ctx = browser.new_context(viewport={"width": 384, "height": 832}, device_scale_factor=3.75,
                                      is_mobile=True, has_touch=True, user_agent=ANDROID_UA)
            ctx.grant_permissions(["clipboard-read", "clipboard-write"], origin=base)
            page = ctx.new_page()
            errors: list[str] = []
            page.on("pageerror", lambda e: errors.append(str(e)))
            page.add_init_script(PRELOAD)
            page.goto(base + "/")
            wait_for(lambda: (lambda s: s.get("state") == "connected" and s.get("f", 0) >= 3)(
                page.evaluate(STATS)), 30, "video")
            cdp = ctx.new_cdp_session(page)

            def open_keyboard():
                page.evaluate("document.getElementById('keyboardButton').click()")
                wait_for(lambda: page.evaluate(
                    "document.activeElement && document.activeElement.id === 'softKeyboard'"), 5,
                    "soft keyboard focus")
                wait_for(lambda: page.evaluate("!document.getElementById('keyBar').hidden"), 5, "key bar")

            def ime_commit(text):
                # What Android keyboards do: commit text through the IME, no key codes.
                cdp.send("Input.insertText", {"text": text})

            def typing():
                open_keyboard()
                for word in ["Hello ", "wörld ", "ñ€✓ ", "42!"]:
                    ime_commit(word)
                    time.sleep(0.15)
                want = "Hello wörld ñ€✓ 42!"
                got = wait_for(lambda: remote_text() if want in remote_text() else None, 6,
                               f"{want!r} on the host")
                return f"host text box has {want!r} ({len(got)} chars)"
            check("1. Soft-keyboard typing (Unicode)", typing)

            def composition():
                before = remote_text()
                for partial in ["p", "pr", "pre", "pred"]:
                    cdp.send("Input.imeSetComposition",
                             {"text": partial, "selectionStart": len(partial), "selectionEnd": len(partial)})
                    time.sleep(0.05)
                ime_commit("predictive ")
                want = before + "predictive "
                wait_for(lambda: remote_text() == want, 6, "committed word")
                return "composition committed once: 'predictive '"
            check("2. IME composition", composition)

            def paste_into_field():
                ime_commit("\npasted line one\npasted line two")
                wait_for(lambda: "pasted line one\npasted line two" in remote_text(), 6, "pasted lines")
                return "multi-line paste reached the host with line breaks"
            check("3. Paste into keyboard field", paste_into_field)

            labels = page.evaluate("[...document.querySelectorAll('#keyBar button')].map(b => b.textContent)")

            def key_bar():
                for want in ["Ctrl", "Ctrl+R", "Ctrl+C", "Ctrl+V", "Ctrl+⇧+V", "⇧+◀"]:
                    _assert(want in labels, f"missing {want!r} in {labels}")
                for gone in ["Super", "Alt", "Win", "Shift"]:
                    _assert(gone not in labels, f"{gone!r} still present in {labels}")
                page.locator("#keyBar").screenshot(path=str(tmp / "keybar.png"))
                for width in (360, 384, 412):  # common Android Chrome widths
                    page.set_viewport_size({"width": width, "height": 832})
                    time.sleep(0.2)
                    overflow = page.evaluate("""[...document.querySelectorAll('#keyBar button')]
                        .filter(b => b.scrollWidth > b.clientWidth + 1).map(b => b.textContent)""")
                    _assert(not overflow, f"labels clipped at {width}px: {overflow}")
                page.set_viewport_size({"width": 384, "height": 832})
                return " | ".join(labels) + " (no clipping at 360/384/412 px)"
            check("4. Key bar layout", key_bar)

            def tap(label):
                page.locator("#keyBar button", has_text=label).first.tap()

            def select_and_copy():
                ime_commit("\nxyzSEL")
                wait_for(lambda: remote_text().endswith("xyzSEL"), 6, "selection seed text")
                for _ in range(3):
                    tap("⇧+◀")
                    time.sleep(0.15)
                page.evaluate("navigator.clipboard.writeText('stale')")
                page.bring_to_front()  # a real phone has the page focused while tapping
                _assert(page.evaluate("document.hasFocus()"), "page not focused")
                tap("Ctrl+C")
                wait_for(lambda: host_clipboard() == "SEL", 6, "host clipboard = SEL")
                phone = wait_for(lambda: (lambda v: v if v == "SEL" else None)(
                    page.evaluate("navigator.clipboard.readText()")), 8, "phone clipboard = SEL")
                return f"selected 3 chars with ⇧+◀; host and phone clipboards = {phone!r}"
            check("5. ⇧+◀ and Ctrl+C to phone", select_and_copy)

            def ctrl_v():
                tap("▶")  # collapse the selection
                # Copying on the phone means leaving the viewer for another app first.
                page.evaluate("window.dispatchEvent(new Event('blur'))")
                page.evaluate("navigator.clipboard.writeText('from-phone-88')")
                tap("Ctrl+V")
                wait_for(lambda: "from-phone-88" in remote_text(), 8, "pasted phone clipboard")
                return "phone clipboard pasted into the remote text box"
            check("6. Ctrl+V from phone", ctrl_v)

            def ctrl_shift_v():
                page.evaluate("window.dispatchEvent(new Event('blur'))")
                page.evaluate("navigator.clipboard.writeText('term-77')")
                tap("Ctrl+⇧+V")
                wait_for(lambda: "[CSV]term-77" in remote_text(), 8, "Ctrl+Shift+V paste")
                return "Ctrl+Shift+V reached the app with the phone clipboard"
            check("7. Ctrl+⇧+V from phone", ctrl_shift_v)

            def ctrl_r():
                tap("Ctrl+R")
                wait_for(lambda: "[CR]" in remote_text(), 6, "Ctrl+R in the app")
                return "Ctrl+R reached the app as a shortcut"
            check("11. Ctrl+R key", ctrl_r)

            def sticky_ctrl():
                ime_commit("\nline-tail")
                wait_for(lambda: "\nline-tail" in remote_text(), 6, "seed line")
                tap("Ctrl")  # one-shot modifier
                ime_commit("a")  # Tk: Ctrl+A = start of line
                time.sleep(0.4)
                ime_commit("Z")
                wait_for(lambda: "\nZline-tail" in remote_text(), 6, "Z at line start")
                _assert("line-taila" not in remote_text(), "the letter was typed instead of Ctrl+A")
                return "Ctrl (sticky) + 'a' acted as Ctrl+A; next letter typed normally"
            check("8. Sticky Ctrl + letter", sticky_ctrl)

            def caps_lock():
                toggle_caps_lock(args.display)
                wait_for(lambda: caps_lock_on(env), 5, "Caps Lock on")
                try:
                    ime_commit("\nCaps Test é!")
                    wait_for(lambda: "\nCaps Test é!" in remote_text(), 6, "exact text with Caps Lock")
                    _assert(caps_lock_on(env), "Caps Lock was not restored after typing")
                finally:
                    toggle_caps_lock(args.display)
                return "Caps Lock on: 'Caps Test é!' arrived unchanged; Caps Lock restored after"
            check("9. Caps Lock on", caps_lock)

            layout_js = r"""(() => {
              const box = (id) => {
                const e = document.getElementById(id);
                if (!e || e.hidden) return null;
                const b = e.getBoundingClientRect();
                return { l: b.left, r: b.right, t: b.top, b: b.bottom };
              };
              return {
                roomy: document.getElementById('viewer').classList.contains('dock-roomy'),
                dock: box('mouseDock'), kb: box('dockKeyboard'), video: box('screen'),
                queue: box('transferQueue'), hud: box('statsHud'),
              };
            })()"""

            def overlap(a, b):
                return a["l"] < b["r"] and b["l"] < a["r"] and a["t"] < b["b"] and b["t"] < a["b"]

            def dock_layout():
                page.evaluate("document.activeElement && document.activeElement.blur()")
                wait_for(lambda: page.evaluate("!document.getElementById('mouseDock').hidden"), 5,
                         "mouse dock")
                # Show the transfer queue and the stats HUD as they look during a transfer.
                page.evaluate("""(() => {
                  document.getElementById('transferQueue').hidden = false;
                  document.getElementById('statsHud').hidden = false;
                  document.getElementById('statsHudText').textContent =
                    'H264 · 60 fps · 12 ms · 8.4 Mb/s · direct';
                })()""")
                seen = []
                try:
                    for w, h, big in [(384, 832, True), (360, 740, True), (320, 640, True),
                                      (832, 384, False), (1180, 820, False)]:
                        page.set_viewport_size({"width": w, "height": h})
                        wait_for(lambda: page.evaluate(layout_js)["roomy"] == big, 5,
                                 f"{'bigger' if big else 'normal'} dock at {w}x{h}")
                        time.sleep(0.3)
                        lay = page.evaluate(layout_js)
                        dock, kb, video, queue, hud = (lay[k] for k in ("dock", "kb", "video", "queue", "hud"))
                        for name, b in [("dock", dock), ("keyboard button", kb),
                                        ("transfer queue", queue), ("stats HUD", hud)]:
                            _assert(b is not None, f"{name} hidden at {w}x{h}")
                            _assert(b["l"] >= -0.5 and b["r"] <= w + 0.5 and b["t"] >= -0.5
                                    and b["b"] <= h + 0.5, f"{name} off screen at {w}x{h}: {b}")
                        _assert(queue["b"] <= dock["t"] + 0.5 and not overlap(queue, kb),
                                f"transfer queue overlaps the mouse controls at {w}x{h}")
                        _assert(not overlap(hud, dock) and not overlap(hud, kb),
                                f"stats HUD covered by the mouse controls at {w}x{h}")
                        _assert(not overlap(hud, queue), f"stats HUD under the transfer queue at {w}x{h}")
                        if big:
                            _assert(dock["t"] >= video["b"] - 0.5 and kb["t"] >= video["b"] - 0.5,
                                    f"bigger dock covers the picture at {w}x{h}")
                        seen.append(f"{w}x{h} {'big' if big else 'normal'}")
                finally:
                    page.set_viewport_size({"width": 384, "height": 832})
                    page.evaluate("""(() => {
                      document.getElementById('transferQueue').hidden = true;
                      document.getElementById('statsHud').hidden = true;
                    })()""")
                return "no overlap, all on screen: " + ", ".join(seen)
            check("12. Mouse dock layout", dock_layout)

            ui_js = r"""(() => {
              const box = (e) => { const b = e.getBoundingClientRect(); return { l: b.left, r: b.right, t: b.top, b: b.bottom }; };
              const shown = (e) => e && !e.hidden && e.getClientRects().length > 0;
              const $ = (id) => document.getElementById(id);
              const v = $('viewer');
              return {
                w: innerWidth, h: innerHeight, toolbar: box($('toolbar')),
                collapsed: $('toolbar').classList.contains('collapsed'),
                buttons: [...document.querySelectorAll('#toolbar > button')].filter(shown).map((b) => ({ id: b.id, ...box(b) })),
                dock: shown($('mouseDock')) ? box($('mouseDock')) : null,
                kb: shown($('dockKeyboard')) ? box($('dockKeyboard')) : null,
                queue: shown($('transferQueue')) ? box($('transferQueue')) : null,
                hud: shown($('statsHud')) ? box($('statsHud')) : null,
                stacked: v.classList.contains('dock-stacked'),
                shown: Number(v.dataset.mouseSizeShown), limited: v.dataset.mouseSizeLimited === 'true',
                panel: $('panel').open ? ($('panel').dataset.view || 'other') : null,
              };
            })()"""

            def clicks():
                try:
                    return (out_file.parent / (out_file.name + ".clicks")).read_text().split()
                except FileNotFoundError:
                    return []

            def show_toolbar():
                if page.evaluate(ui_js)["collapsed"]:
                    page.evaluate("document.getElementById('revealBar').click()")
                    wait_for(lambda: not page.evaluate(ui_js)["collapsed"], 5, "toolbar shown")
                    time.sleep(0.35)

            def tap(selector, in_toolbar=False):
                if in_toolbar:
                    show_toolbar()
                b = page.locator(selector).bounding_box()
                _assert(b and b["width"] > 0, f"{selector} isn't shown")
                x, y = b["x"] + b["width"] / 2, b["y"] + b["height"] / 2
                hit = page.evaluate("([x, y, s]) => !!document.elementFromPoint(x, y)?.closest(s)", [x, y, selector])
                _assert(hit, f"{selector} is covered at its centre")
                page.touchscreen.tap(x, y)
                time.sleep(0.3)

            def touch_drag(x0, y0, x1, y1, steps=14):
                cdp.send("Input.dispatchTouchEvent", {"type": "touchStart", "touchPoints": [{"x": x0, "y": y0}]})
                for i in range(1, steps + 1):
                    cdp.send("Input.dispatchTouchEvent", {"type": "touchMove", "touchPoints": [
                        {"x": x0 + (x1 - x0) * i / steps, "y": y0 + (y1 - y0) * i / steps}]})
                    time.sleep(0.03)
                cdp.send("Input.dispatchTouchEvent", {"type": "touchEnd", "touchPoints": []})
                time.sleep(0.4)

            def size_ui():
                return page.evaluate("""(() => {
                  const q = (s) => document.querySelector(s);
                  return { value: q('.sizeSlider')?.value, text: q('.sizeValue')?.textContent,
                    smaller: q('.sizeStep[aria-label="Smaller"]')?.disabled, bigger: q('.sizeStep[aria-label="Bigger"]')?.disabled,
                    reset: q('#panelContent .panelActionBtn')?.disabled,
                    hints: [...document.querySelectorAll('#panelContent .sizeHint')].filter((p) => !p.hidden).map((p) => p.textContent) };
                })()""")

            def open_settings():
                if page.evaluate(ui_js)["panel"] != "settings":
                    tap("#settingsButton", in_toolbar=True)
                wait_for(lambda: page.evaluate(ui_js)["panel"] == "settings", 5, "Settings panel")

            def close_panel():
                page.keyboard.press("Escape")
                wait_for(lambda: page.evaluate(ui_js)["panel"] is None, 5, "panel closed")

            def dock_width():
                return (lambda d: d["r"] - d["l"])(page.evaluate(ui_js)["dock"])

            def on_screen(name, b, lay):
                _assert(b["l"] >= -0.5 and b["r"] <= lay["w"] + 0.5 and b["t"] >= -0.5 and b["b"] <= lay["h"] + 0.5,
                        f"{name} off screen at {lay['w']}x{lay['h']}: {b}")

            def dock_clicks(label):
                # Each dock control, tapped or dragged with a finger, reaches the host.
                lay = page.evaluate(ui_js)
                for name, b in (("dock", lay["dock"]), ("keyboard button", lay["kb"])):
                    _assert(b is not None, f"{name} hidden ({label})")
                    on_screen(name, b, lay)
                    _assert(b["t"] >= lay["toolbar"]["b"], f"{name} under the toolbar ({label})")
                _assert(not overlap(lay["dock"], lay["kb"]), f"keyboard button on the dock ({label})")
                for selector, want in ((".mouseLeft", "L"), (".mouseRight", "R"), ("#mouseWheel", "M")):
                    before = len(clicks())
                    tap(f"#mouseDock {selector}" if selector != "#mouseWheel" else selector)
                    wait_for(lambda: clicks()[before:].count(want) >= 1, 5, f"{want} click from {selector} ({label})")
                wheel = page.locator("#mouseWheel").bounding_box()
                before = len(clicks())
                cx, cy = wheel["x"] + wheel["width"] / 2, wheel["y"] + wheel["height"] / 2
                touch_drag(cx, cy - 10, cx, cy + 50)
                wait_for(lambda: any(c in ("U", "D") for c in clicks()[before:]), 5, f"scrolling from the wheel ({label})")
                return f"{label}: left, right, middle and scroll reach the host"

            def toolbar_and_settings():
                page.evaluate("document.activeElement && document.activeElement.blur()")
                wait_for(lambda: page.evaluate("!document.getElementById('mouseDock').hidden"), 5, "mouse dock")
                notes = []
                # The toolbar runs the screen's width, every button fits and none overlaps.
                for w, h in ((384, 832), (320, 640), (832, 384)):
                    page.set_viewport_size({"width": w, "height": h})
                    time.sleep(0.4)
                    show_toolbar()
                    lay = page.evaluate(ui_js)
                    bar, buttons = lay["toolbar"], lay["buttons"]
                    _assert(bar["r"] - bar["l"] >= min(w - 16, 600) - 1, f"toolbar only {bar['r'] - bar['l']:.0f}px wide at {w}x{h}")
                    _assert(bar["b"] - bar["t"] >= 56, f"toolbar only {bar['b'] - bar['t']:.0f}px tall at {w}x{h}")
                    ids = [b["id"] for b in buttons]
                    for want in ("pinBarButton", "displayButton", "windowsButton", "qualityButton", "filesButton",
                                 "sound", "mouseButton", "keyboardButton", "settingsButton", "full"):
                        _assert(want in ids, f"{want} missing from the toolbar at {w}x{h}: {ids}")
                    for b in buttons:
                        _assert(b["l"] >= bar["l"] - 0.5 and b["r"] <= bar["r"] + 0.5, f"{b['id']} sticks out at {w}x{h}")
                        _assert(b["r"] - b["l"] >= 28 and b["b"] - b["t"] >= 44, f"{b['id']} too small at {w}x{h}: {b}")
                    for a, b in zip(buttons, buttons[1:]):
                        _assert(a["r"] <= b["l"] + 0.5, f"{a['id']} overlaps {b['id']} at {w}x{h}")
                    notes.append(f"{w}x{h} {len(buttons)} buttons")
                page.set_viewport_size({"width": 384, "height": 832})
                time.sleep(0.5)

                # Every toolbar button, tapped with a finger.
                pin = lambda: page.evaluate("document.getElementById('pinBarButton').getAttribute('aria-pressed')")
                was_pinned = pin()
                tap("#pinBarButton", in_toolbar=True)
                wait_for(lambda: pin() != was_pinned, 3, "pin to change")
                if pin() != "true":
                    tap("#pinBarButton", in_toolbar=True)
                    wait_for(lambda: pin() == "true", 3, "toolbar pinned")
                for button, view in (("#displayButton", "other"), ("#windowsButton", "windows"),
                                     ("#qualityButton", "other"), ("#filesButton", "files"),
                                     ("#settingsButton", "settings")):
                    tap(button, in_toolbar=True)
                    wait_for(lambda: page.evaluate(ui_js)["panel"] == view, 5, f"{button} panel")
                    _assert(page.evaluate(f"document.querySelector('{button}').getAttribute('aria-expanded')") == "true",
                            f"{button} not marked open")
                    close_panel()
                sound = lambda: page.evaluate("document.getElementById('sound').getAttribute('aria-pressed')")
                before = sound()
                tap("#sound", in_toolbar=True)
                wait_for(lambda: sound() != before, 5, "sound to toggle")
                tap("#sound", in_toolbar=True)
                wait_for(lambda: sound() == before, 5, "sound back")
                tap("#mouseButton", in_toolbar=True)
                wait_for(lambda: page.evaluate("document.getElementById('mouseDock').hidden"), 3, "mouse off")
                open_settings()
                _assert(any("turned off" in x for x in size_ui()["hints"]), "Settings doesn't say the mouse is off")
                close_panel()
                tap("#mouseButton", in_toolbar=True)
                wait_for(lambda: not page.evaluate("document.getElementById('mouseDock').hidden"), 3, "mouse on")
                tap("#keyboardButton", in_toolbar=True)
                wait_for(lambda: page.evaluate("!document.getElementById('keyBar').hidden"), 5, "key bar from the toolbar")
                page.evaluate("document.activeElement && document.activeElement.blur()")
                wait_for(lambda: page.evaluate("!document.getElementById('mouseDock').hidden"), 5, "mouse dock back")
                fs = lambda: page.evaluate("[document.fullscreenElement?.id || '', document.getElementById('full').dataset.fullscreen]")
                tap("#full", in_toolbar=True)
                wait_for(lambda: fs() == ["viewer", "true"], 5, "full screen")
                tap("#full", in_toolbar=True)
                wait_for(lambda: fs() == ["", "false"], 5, "full screen left")
                notes.append("all 10 buttons tapped")

                # Settings: the size controls, shown live on the dock.
                base = dock_width()
                open_settings()
                ui = size_ui()
                attrs = page.evaluate("(s => [s.min, s.max, s.step])(document.querySelector('.sizeSlider'))")
                _assert(attrs == ["25", "200", "5"], f"slider range {attrs}")
                _assert((ui["value"], ui["text"], ui["reset"]) == ("100", "100%", True), f"start {ui}")
                tap('.sizeStep[aria-label="Bigger"]')
                _assert(size_ui()["text"] == "105%", f"+ gave {size_ui()['text']}")
                _assert(abs(dock_width() / base - 1.05) < 0.01, f"dock {dock_width() / base:.3f}x at 105%")
                tap('.sizeStep[aria-label="Smaller"]')
                tap('.sizeStep[aria-label="Smaller"]')
                _assert(size_ui()["text"] == "95%", f"- gave {size_ui()['text']}")
                slider = page.locator(".sizeSlider").bounding_box()
                y = slider["y"] + slider["height"] / 2
                touch_drag(slider["x"] + slider["width"] * 0.43, y, slider["x"] - 30, y)
                ui = size_ui()
                _assert((ui["text"], ui["smaller"], ui["bigger"]) == ("25%", True, False), f"drag to the left end: {ui}")
                _assert(abs(dock_width() / base - 0.25) < 0.01, f"dock {dock_width() / base:.3f}x at 25%")
                touch_drag(slider["x"] + 10, y, slider["x"] + slider["width"] + 30, y)
                ui, lay = size_ui(), page.evaluate(ui_js)
                _assert((ui["text"], ui["bigger"]) == ("200%", True), f"drag to the right end: {ui}")
                _assert(lay["limited"] and lay["stacked"], f"200% on a 384px phone should be limited and stacked: {lay}")
                _assert(any(f"Shown at {lay['shown']}%" in x for x in ui["hints"]), f"no limit hint: {ui['hints']}")
                _assert(abs(dock_width() / base - lay["shown"] / 100) < 0.012, f"dock {dock_width() / base:.3f}x, shown {lay['shown']}%")
                # The transfer queue and stats HUD stay clear of the stacked controls.
                page.evaluate("""(() => {
                  document.getElementById('transferQueue').hidden = false;
                  document.getElementById('statsHud').hidden = false;
                  document.getElementById('statsHudText').textContent = 'H264 · 60 fps · 12 ms · 8.4 Mb/s · direct';
                })()""")
                time.sleep(0.3)
                lay = page.evaluate(ui_js)
                for name in ("queue", "hud"):
                    for other in ("dock", "kb"):
                        _assert(not overlap(lay[name], lay[other]), f"{name} overlaps the {other} when stacked: {lay}")
                page.evaluate("""(() => {
                  document.getElementById('transferQueue').hidden = true;
                  document.getElementById('statsHud').hidden = true;
                })()""")
                tap("#panelContent .panelActionBtn")
                ui = size_ui()
                _assert((ui["text"], ui["reset"], ui["hints"]) == ("100%", True, []), f"after Reset: {ui}")
                _assert(abs(dock_width() / base - 1) < 0.005, "Reset didn't bring the dock back")
                notes.append(f"25%..200% (shown {lay['shown']}% here, stacked)")

                # The dock still works at other sizes.
                for _ in range(10):
                    tap('.sizeStep[aria-label="Smaller"]')
                _assert(size_ui()["text"] == "50%", f"ten taps on - gave {size_ui()['text']}")
                close_panel()
                notes.append(dock_clicks("50%"))
                open_settings()
                page.evaluate("(s => { s.value = '200'; s.dispatchEvent(new Event('input', { bubbles: true })); })(document.querySelector('.sizeSlider'))")
                close_panel()
                notes.append(dock_clicks(f"{page.evaluate(ui_js)['shown']}% stacked"))
                tap("#dockKeyboard")
                wait_for(lambda: page.evaluate("!document.getElementById('keyBar').hidden"), 5, "key bar from the stacked dock")
                page.evaluate("document.activeElement && document.activeElement.blur()")
                wait_for(lambda: page.evaluate("!document.getElementById('mouseDock').hidden"), 5, "mouse dock back")

                # Landscape has room for 200%, beside the keyboard button.
                page.set_viewport_size({"width": 832, "height": 384})
                time.sleep(0.6)
                lay = page.evaluate(ui_js)
                _assert((lay["shown"], lay["limited"], lay["stacked"]) == (200, False, False), f"landscape 200%: {lay}")
                for name in ("dock", "kb"):
                    on_screen(name, lay[name], lay)
                    _assert(lay[name]["t"] >= lay["toolbar"]["b"], f"{name} under the toolbar in landscape")
                _assert(not overlap(lay["dock"], lay["kb"]), "keyboard button on the dock in landscape")
                page.set_viewport_size({"width": 384, "height": 832})
                time.sleep(0.5)

                # The size is kept on this device.
                open_settings()
                page.evaluate("(s => { s.value = '60'; s.dispatchEvent(new Event('input', { bubbles: true })); })(document.querySelector('.sizeSlider'))")
                close_panel()
                page.reload()
                wait_for(lambda: (lambda st: st.get("state") == "connected" and st.get("f", 0) >= 3)(page.evaluate(STATS)), 30, "video after reload")
                wait_for(lambda: page.evaluate("!document.getElementById('mouseDock').hidden"), 5, "mouse dock after reload")
                time.sleep(0.5)
                _assert(abs(dock_width() / base - 0.6) < 0.01, f"after a reload the dock is {dock_width() / base:.3f}x, not 0.6x")
                open_settings()
                _assert(size_ui()["text"] == "60%", f"after a reload Settings says {size_ui()['text']}")
                tap("#panelContent .panelActionBtn")
                close_panel()
                if pin() == "true":
                    tap("#pinBarButton", in_toolbar=True)
                notes.append("60% kept after a reload")
                return "; ".join(notes)
            check("13. Toolbar and Settings", toolbar_and_settings)

            if errors:
                results.append(("0. Page errors", False, "; ".join(errors[:3])))
            else:
                results.append(("0. Page errors", True, "none"))
            browser.close()

        def keymap_restored():
            os.killpg(host.pid, signal.SIGTERM)
            host.wait(timeout=8)
            after = subprocess.run(["xmodmap", "-pke"], env=env, capture_output=True,
                                   text=True, timeout=5).stdout
            if after != keymap_before:
                diff = [a for a in after.splitlines() if a not in keymap_before.splitlines()]
                raise AssertionError(f"keymap differs after exit: {diff[:4]}")
            return f"host exited ({host.returncode}); {len(after.splitlines())} keycodes identical to before"
        check("10. Keymap restored on exit", keymap_restored)
    finally:
        for p in reversed(procs):
            if p.poll() is None:
                try:
                    os.killpg(p.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
            try:
                p.wait(timeout=6)
            except subprocess.TimeoutExpired:
                os.killpg(p.pid, signal.SIGKILL)
        if args.keep:
            print(f"kept {tmp}")
            print("remote text:", json.dumps(remote_text()))
        else:
            shutil.rmtree(tmp, ignore_errors=True)

    ok_all = True
    for name, ok, detail in sorted(results, key=lambda r: int(r[0].split(".")[0])):
        ok_all &= ok
        print(f"{'PASS' if ok else 'FAIL'}  {name:<34}  {detail}")
    return 0 if ok_all and len(results) == 14 else 1


if __name__ == "__main__":
    sys.exit(main())
