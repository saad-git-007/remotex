#!/usr/bin/env python3
"""RemoteX window arrangement test, fully isolated from the real desktop.

Starts a private Xvfb display with a window manager: openbox, or with --wm gnome a
private GNOME Shell (mutter, Ubuntu's window manager) cut off from the calling
session. Opens test windows, runs `remotex up --no-serve --allow-local` against the
display, and checks /api/windows with tools that don't share RemoteX's code: xprop and
xwininfo for geometry and state, and the colours of a screenshot for what shows where.

  1. The list: normal windows topmost first, a maximized and a minimized one flagged,
     a title with invalid UTF-8 cleaned; a dock, a dialog, a window that skips the
     taskbar and one on another workspace left out; the work area leaves out the dock
  2. Four windows tiled into quarters (one with a window-manager frame, one GTK window
     with client-side decorations, one maximized, one minimized): each lands on its
     quarter to the pixel, shows there on screen, and the first one is focused
  3. Halves and full screen, and a maximized window back into a quarter
  4. A terminal-like window (sizes in character cells) and a window bigger than a
     quarter: placed as close as they allow, reported as not exact
  5. Undo: the "before" rectangles put every window back, maximized again where it was
  6. Refused: another origin, malformed bodies, unknown and left-out windows, wrong
     methods; the host keeps running
  7. A window closing while it is moved, requests at the same time, and 300 random
     bodies: no crash
  8. The displays are unchanged: xrandr's report is the same at the end as at the start
  9. With --viewer: the viewer's Windows panel tiles, undoes and places a window, on a
     computer and on a phone layout

Nothing here touches $DISPLAY of the calling session, Tailscale, or real settings.

Usage: python3 tests/linux/test_x11_windows.py --bin linux/build/remotex [--wm gnome] [--viewer]
"""

from __future__ import annotations

import argparse
import json
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

# Raw X windows with exactly the properties a check needs, made with libX11 through
# ctypes (no toolkit). Prints {name: window id} and lives until stdin closes.
XWIN = r'''
import ctypes, ctypes.util, json, sys
x = ctypes.CDLL(ctypes.util.find_library("X11"))
vp, ul, ci, cu, cl = ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_uint, ctypes.c_long
x.XOpenDisplay.restype = vp; x.XOpenDisplay.argtypes = [ctypes.c_char_p]
x.XDefaultRootWindow.restype = ul; x.XDefaultRootWindow.argtypes = [vp]
x.XCreateSimpleWindow.restype = ul
x.XCreateSimpleWindow.argtypes = [vp, ul, ci, ci, cu, cu, cu, ul, ul]
x.XInternAtom.restype = ul; x.XInternAtom.argtypes = [vp, ctypes.c_char_p, ci]
x.XChangeProperty.argtypes = [vp, ul, ul, ul, ci, ci, vp, ci]
x.XMapWindow.argtypes = [vp, ul]
x.XFlush.argtypes = [vp]
x.XSetTransientForHint.argtypes = [vp, ul, ul]
x.XIconifyWindow.argtypes = [vp, ul, ci]
x.XDefaultScreen.argtypes = [vp]
d = x.XOpenDisplay(None)
root = x.XDefaultRootWindow(d)
A = lambda n: x.XInternAtom(d, n.encode(), 0)
XA_ATOM, XA_CARDINAL, XA_STRING, XA_WM_HINTS, XA_WM_SIZE_HINTS = 4, 6, 31, 35, 41
def p32(w, name, typ, values):
    arr = (cl * len(values))(*values)
    x.XChangeProperty(d, w, A(name), typ, 32, 0, arr, len(values))
def p8(w, name, typ, data):
    buf = ctypes.create_string_buffer(data, len(data))
    x.XChangeProperty(d, w, A(name), typ, 8, 0, buf, len(data))
ids = {}
for s in json.loads(sys.argv[1]):
    w = x.XCreateSimpleWindow(d, root, s.get("x", 200), s.get("y", 150), s.get("w", 420),
                              s.get("h", 300), 0, 0, s.get("color", 0x808080))
    raw = bytes.fromhex(s["title_hex"]) if "title_hex" in s else s["title"].encode()
    p8(w, "_NET_WM_NAME", A("UTF8_STRING"), raw)
    p8(w, "WM_NAME", XA_STRING, s["title"].encode("latin-1", "replace"))
    p8(w, "WM_CLASS", XA_STRING, b"rxtest\0RxTest\0")
    if s.get("type"):
        p32(w, "_NET_WM_WINDOW_TYPE", XA_ATOM, [A("_NET_WM_WINDOW_TYPE_" + s["type"].upper())])
    if s.get("state"):
        p32(w, "_NET_WM_STATE", XA_ATOM, [A("_NET_WM_STATE_" + v.upper()) for v in s["state"]])
    if "desktop" in s:
        p32(w, "_NET_WM_DESKTOP", XA_CARDINAL, [s["desktop"]])
    if "strut" in s:
        p32(w, "_NET_WM_STRUT", XA_CARDINAL, s["strut"][:4])
        p32(w, "_NET_WM_STRUT_PARTIAL", XA_CARDINAL, s["strut"])
    if "transient" in s:
        x.XSetTransientForHint(d, w, ids[s["transient"]])
    # WM_NORMAL_HINTS: flags, x, y, w, h, min w/h, max w/h, inc w/h, aspects, base w/h, gravity
    hints = [1 | 4, s.get("x", 200), s.get("y", 150), s.get("w", 420), s.get("h", 300)] + [0] * 13
    if "min" in s:
        hints[0] |= 16; hints[5], hints[6] = s["min"]
    if "inc" in s:
        hints[0] |= 64 | 256; hints[9], hints[10] = s["inc"]; hints[15], hints[16] = s.get("base", [0, 0])
    p32(w, "WM_NORMAL_HINTS", XA_WM_SIZE_HINTS, hints)
    if s.get("iconic"):
        p32(w, "WM_HINTS", XA_WM_HINTS, [1 | 2, 1, 3, 0, 0, 0, 0, 0, 0])
    x.XMapWindow(d, w)
    ids[s["name"]] = w
x.XFlush(d)
import time
time.sleep(1.0)
for s in json.loads(sys.argv[1]):
    if s.get("iconic"):
        x.XIconifyWindow(d, ids[s["name"]], x.XDefaultScreen(d))
x.XFlush(d)
print(json.dumps(ids), flush=True)
sys.stdin.read()
'''

TK_APP = r'''
import sys, tkinter as tk
r = tk.Tk(); r.title(sys.argv[1]); r.geometry(sys.argv[2]); r.configure(bg=sys.argv[3])
r.mainloop()
'''

GTK_APP = r'''
import sys, gi
gi.require_version("Gtk", "3.0")
from gi.repository import Gtk
w = Gtk.Window(); hb = Gtk.HeaderBar(); hb.set_show_close_button(True); hb.set_title(sys.argv[1])
w.set_titlebar(hb); w.set_default_size(460, 320)
rgb = [int(sys.argv[2][i:i + 2], 16) / 255 for i in (1, 3, 5)]
def draw(_w, cr):
    cr.set_source_rgb(*rgb)
    cr.paint()
    return True
da = Gtk.DrawingArea(); da.connect("draw", draw)
w.add(da); w.connect("destroy", Gtk.main_quit); w.show_all(); Gtk.main()
'''

# A session mode for the private GNOME Shell: Ubuntu's look, no add-on components
# (network agent, polkit agent, keyring prompts, automount), no welcome tour.
GNOME_MODE = {
    "parentMode": "user",
    "stylesheetName": "Yaru/gnome-shell.css",
    "themeResourceName": "theme/Yaru/gnome-shell-theme.gresource",
    "iconsResourceName": "theme/Yaru/gnome-shell-icons.gresource",
    "components": [],
    "showWelcomeDialog": False,
    "showCalendarEvents": False,
    # GNOME opens the overview at startup; it would cover the windows on screen.
    "hasOverview": False,
}
# The private system bus: no services and no activation, so nothing the test starts can
# reach polkit, NetworkManager, logind, udisks or any other system service.
SYSTEM_BUS_CONF = """<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>custom</type>
  <listen>unix:path={socket}</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
"""
GNOME_SETTINGS = """[org/gnome/desktop/screensaver]
lock-enabled=false
idle-activation-enabled=false

[org/gnome/desktop/session]
idle-delay=uint32 0

[org/gnome/desktop/lockdown]
disable-lock-screen=true
"""

DOCK = 70
COLORS = {"alpha": 0x20C040, "beta": 0x2060E0, "gamma": 0xE04020, "delta": 0xE0C020,
          "epsilon": 0x9040C0, "zeta": 0x20C0C0, "eta": 0x804020}
QUARTERS = ["top-left", "top-right", "bottom-left", "bottom-right"]


class Fail(Exception):
    pass


def wait_until(fn, timeout, interval=0.1, what="condition"):
    end = time.time() + timeout
    while time.time() < end:
        try:
            v = fn()
            if v:
                return v
        except Exception:  # noqa: BLE001
            pass
        time.sleep(interval)
    raise Fail(f"timed out waiting for {what}")


def zone_rect(work, zone):
    x, y, w, h = work["x"], work["y"], work["width"], work["height"]
    hw, hh = w // 2, h // 2
    return {
        "full": (x, y, w, h), "left": (x, y, hw, h), "right": (x + hw, y, w - hw, h),
        "top": (x, y, w, hh), "bottom": (x, y + hh, w, h - hh),
        "top-left": (x, y, hw, hh), "top-right": (x + hw, y, w - hw, hh),
        "bottom-left": (x, y + hh, hw, h - hh), "bottom-right": (x + hw, y + hh, w - hw, h - hh),
    }[zone]


def inside(a, b, tol):
    return (a[0] >= b[0] - tol and a[1] >= b[1] - tol and a[0] + a[2] <= b[0] + b[2] + tol
            and a[1] + a[3] <= b[1] + b[3] + tol)


def near(a, b, tol):
    return all(abs(p - q) <= tol for p, q in
               zip((a[0], a[1], a[0] + a[2], a[1] + a[3]), (b[0], b[1], b[0] + b[2], b[1] + b[3])))


def read_xwd(data: bytes):
    """Decodes `xwd -root` output (ZPixmap, 24/32 bpp) into (width, height, pixel(x, y))."""
    hdr = struct.unpack(">25I", data[:100])
    header_size, _ver, fmt, _depth, width, height = hdr[:6]
    byte_order, bpp, bpl, ncolors = hdr[7], hdr[11], hdr[12], hdr[19]
    rmask, gmask, bmask = hdr[14], hdr[15], hdr[16]
    if fmt != 2 or bpp not in (24, 32):
        raise Fail(f"unexpected xwd format {fmt}/{bpp}")
    base = header_size + ncolors * 12
    end = "<" if byte_order == 0 else ">"

    def shift(mask):
        s = 0
        while mask and not (mask >> s) & 1:
            s += 1
        return s

    rs, gs, bs = shift(rmask), shift(gmask), shift(bmask)

    def pixel(px, py):
        off = base + py * bpl + px * (bpp // 8)
        v = struct.unpack(end + "I", data[off:off + 4])[0] if bpp == 32 else int.from_bytes(
            data[off:off + 3], "little" if byte_order == 0 else "big")
        return ((v & rmask) >> rs, (v & gmask) >> gs, (v & bmask) >> bs)

    return width, height, pixel


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    ap.add_argument("--wm", choices=["openbox", "gnome"], default="openbox")
    ap.add_argument("--display", default="")
    ap.add_argument("--port", type=int, default=17462)
    ap.add_argument("--size", default="1920x1080")
    ap.add_argument("--viewer", action="store_true",
                    help="also drive the viewer's Windows panel (needs Playwright and a GPU encoder)")
    ap.add_argument("--keep", action="store_true", help="keep the temp dir for inspection")
    ap.add_argument("--shots", default="", help="save screenshots of the viewer after tiling here")
    args = ap.parse_args()

    binary = str(Path(args.bin).resolve())
    repo = Path(__file__).resolve().parents[2]
    display = args.display or (":93" if args.wm == "gnome" else ":92")
    width, height = (int(v) for v in args.size.split("x"))
    if os.environ.get("DISPLAY") == display:
        print(f"refusing to run on the session display {display}", file=sys.stderr)
        return 2
    if Path(f"/tmp/.X11-unix/X{display.lstrip(':')}").exists():
        print(f"display {display} is already in use", file=sys.stderr)
        return 2

    tmp = Path(tempfile.mkdtemp(prefix="remotex-windows-"))
    home = tmp / "home"
    for sub in ("Downloads", ".config/glib-2.0/settings", ".local/share", ".cache"):
        (home / sub).mkdir(parents=True)
    (tmp / "run").mkdir(mode=0o700)
    # GNOME reads session modes from the system data directories only.
    (tmp / "data/gnome-shell/modes").mkdir(parents=True)
    (tmp / "data/gnome-shell/modes/rxtest.json").write_text(json.dumps(GNOME_MODE))
    (home / ".config/glib-2.0/settings/keyfile").write_text(GNOME_SETTINGS)
    system_bus = tmp / "run" / "system_bus_socket"
    (tmp / "system-bus.conf").write_text(SYSTEM_BUS_CONF.format(socket=system_bus))

    # Only what the test's programs need: nothing from the calling desktop session
    # (no session bus, no Wayland, no X authority, no login session id).
    env = {
        "PATH": os.environ.get("PATH", "/usr/bin:/bin"), "LANG": "C.UTF-8",
        "HOME": str(home), "XDG_CONFIG_HOME": str(home / ".config"),
        "XDG_DATA_HOME": str(home / ".local/share"), "XDG_CACHE_HOME": str(home / ".cache"),
        "XDG_STATE_HOME": str(tmp / "state"), "XDG_RUNTIME_DIR": str(tmp / "run"),
        "XDG_DATA_DIRS": f"{tmp / 'data'}:/usr/local/share:/usr/share",
        "DBUS_SYSTEM_BUS_ADDRESS": f"unix:path={system_bus}",
        "DISPLAY": display, "NO_AT_BRIDGE": "1", "GTK_A11Y": "none",
        "REMOTEX_ALLOWED_LOGINS": "owner@example.com",
    }
    if "PLAYWRIGHT_BROWSERS_PATH" in os.environ:
        env["PLAYWRIGHT_BROWSERS_PATH"] = os.environ["PLAYWRIGHT_BROWSERS_PATH"]

    procs: list[subprocess.Popen] = []
    results: list[tuple[str, bool, str]] = []
    # The test windows need the system's Tk and GTK bindings, which a virtualenv may lack.
    window_python = shutil.which("python3", path=env["PATH"]) or sys.executable

    def spawn(cmd, log_name, extra_env=None, **kw):
        log = open(tmp / log_name, "ab")
        p = subprocess.Popen(cmd, env={**env, **(extra_env or {})}, stdout=kw.pop("stdout", log),
                             stderr=subprocess.STDOUT, start_new_session=True, **kw)
        procs.append(p)
        return p

    def check(name, fn):
        try:
            detail = fn()
            results.append((name, True, detail or ""))
        except Exception as e:  # noqa: BLE001
            results.append((name, False, f"{type(e).__name__}: {e}{evidence(name)}"))

    def evidence(name):
        """A screenshot and the stacking order, to see what went wrong."""
        try:
            shot = tmp / (name.split(".")[0] + "-failed.xwd")
            shot.write_bytes(subprocess.run(["xwd", "-root", "-silent"], env=env,
                                            capture_output=True, timeout=20).stdout)
            stack = run(["xprop", "-root", "_NET_CLIENT_LIST_STACKING"]).split("#", 1)[-1]
            titles = []
            for wid in [v.strip() for v in stack.split(",")][::-1]:
                t = run(["xprop", "-id", wid, "_NET_WM_NAME"]).split("=", 1)[-1].strip()
                titles.append(f"{wid} {t}")
            logs = ""
            for name in ("gtk.log", "tk.log"):
                path = tmp / name
                if path.exists() and path.stat().st_size:
                    tail = path.read_text(errors="replace").strip().splitlines()[-6:]
                    logs += f"\n      {name}: " + "\n        ".join(tail)
            return f"\n      stacking, top first: {titles}\n      active: {hex(active_window())}" \
                   f"\n      screenshot: {shot}{logs}"
        except Exception as e:  # noqa: BLE001
            return f"\n      (no evidence: {e})"

    def run(cmd):
        return subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=20).stdout

    def xprop_root(name):
        return run(["xprop", "-root", name])

    def cardinals(text):
        return [int(v) for v in text.split("=", 1)[1].replace(" ", "").split(",")] if "=" in text else []

    def win_cardinals(wid, name):
        return cardinals(run(["xprop", "-id", str(wid), name]))

    def win_state(wid):
        out = run(["xprop", "-id", str(wid), "_NET_WM_STATE"])
        return set(v.strip().replace("_NET_WM_STATE_", "").lower()
                   for v in out.split("=", 1)[1].split(",")) if "=" in out else set()

    def active_window():
        out = xprop_root("_NET_ACTIVE_WINDOW")
        return int(out.split("#", 1)[1].split(",")[0].strip(), 16) if "#" in out else 0

    def visible(wid):
        """What shows of a window, from xwininfo and the extents, independently of RemoteX."""
        info = run(["xwininfo", "-id", str(wid)])
        vals = {}
        for line in info.splitlines():
            line = line.strip()
            for key in ("Absolute upper-left X", "Absolute upper-left Y", "Width", "Height"):
                if line.startswith(key + ":"):
                    vals[key] = int(line.split(":", 1)[1])
        if len(vals) < 4:
            raise Fail(f"xwininfo found no window {wid}")
        fl, fr, ft, fb = (win_cardinals(wid, "_NET_FRAME_EXTENTS") or [0, 0, 0, 0])[:4]
        sl, sr, st, sb = (win_cardinals(wid, "_GTK_FRAME_EXTENTS") or [0, 0, 0, 0])[:4]
        x, y = vals["Absolute upper-left X"], vals["Absolute upper-left Y"]
        return (x - fl + sl, y - ft + st, vals["Width"] + fl + fr - sl - sr,
                vals["Height"] + ft + fb - st - sb)

    def screenshot():
        data = subprocess.run(["xwd", "-root", "-silent"], env=env, capture_output=True,
                              timeout=20).stdout
        return read_xwd(data)

    def color_at(shot, rect, name):
        """The window's colour fills the middle of its rectangle on screen."""
        _w, _h, pixel = shot
        want = COLORS[name]
        wr, wg, wb = (want >> 16) & 255, (want >> 8) & 255, want & 255
        x, y, w, h = rect
        for fx, fy in ((0.5, 0.6), (0.3, 0.75), (0.7, 0.75)):
            r, g, b = pixel(int(x + w * fx), int(y + h * fy))
            if abs(r - wr) > 24 or abs(g - wg) > 24 or abs(b - wb) > 24:
                raise Fail(f"{name}: screen shows {(r, g, b)} at {fx},{fy} of {rect}, "
                           f"expected {(wr, wg, wb)}")

    def colors_settle(pairs, timeout=3.0):
        """Each window shows its colour in its rectangle. Apps repaint after a resize in
        their own time, so read the screen again until they all have, or time runs out."""
        deadline = time.monotonic() + timeout
        while True:
            shot = screenshot()
            try:
                for rect, name in pairs:
                    color_at(shot, rect, name)
                return
            except Fail:
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.2)

    base = f"http://127.0.0.1:{args.port}"

    def http(method, path, body=None, origin=base, raw=None):
        data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
        req = urllib.request.Request(base + path, data=data, method=method)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        if origin:
            req.add_header("Origin", origin)
        try:
            with urllib.request.urlopen(req, timeout=30) as r:
                return r.status, json.loads(r.read().decode("utf-8", "strict") or "null")
        except urllib.error.HTTPError as e:
            text = e.read().decode("utf-8", "replace")
            try:
                return e.code, json.loads(text)
            except ValueError:
                return e.code, text

    def host_alive():
        st, body = http("GET", "/api/status")
        if st != 200 or not isinstance(body, dict):
            raise Fail(f"host status {st}")
        if host.poll() is not None:
            raise Fail(f"host exited with {host.returncode}")
        return body

    def listing():
        st, body = http("GET", "/api/windows")
        if st != 200 or not body.get("supported"):
            raise Fail(f"GET /api/windows: {st} {body}")
        return body

    def by_title(body):
        return {w["title"]: w for w in body["windows"]}

    def arrange(placements, expect=200):
        st, body = http("POST", "/api/windows/arrange", {"placements": placements})
        if st != expect:
            raise Fail(f"arrange {placements}: {st} {body}")
        return body

    try:
        xvfb = spawn(["Xvfb", display, "-screen", "0", f"{width}x{height}x24", "-nolisten", "tcp",
                      "+extension", "RANDR"], "xvfb.log")
        wait_until(lambda: Path(f"/tmp/.X11-unix/X{display.lstrip(':')}").exists()
                   and xvfb.poll() is None, 10, what="Xvfb")
        time.sleep(0.3)
        spawn(["dbus-daemon", f"--config-file={tmp / 'system-bus.conf'}", "--nofork"], "system-bus.log")
        wait_until(system_bus.exists, 10, what="the private system bus")

        if args.wm == "gnome":
            spawn(["dbus-run-session", "--", "gnome-shell", "--x11", "--mode=rxtest"], "wm.log",
                  extra_env={"XDG_SESSION_TYPE": "x11", "XDG_CURRENT_DESKTOP": "ubuntu:GNOME",
                             # A session that doesn't exist: the private shell can't lock,
                             # unlock or flag the real login session.
                             "XDG_SESSION_ID": "remotex-test-none",
                             "GSETTINGS_BACKEND": "keyfile"})
        else:
            spawn(["openbox", "--sm-disable"], "wm.log")
        wait_until(lambda: "window id" in xprop_root("_NET_SUPPORTING_WM_CHECK"), 30,
                   what=f"{args.wm} to manage the display")
        time.sleep(2.0 if args.wm == "gnome" else 0.5)

        # A dock as wide as this NUC's, reserving the left of the screen.
        specs = [
            {"name": "dock", "title": "Test dock", "type": "dock", "x": 0, "y": 0, "w": DOCK,
             "h": height, "color": 0x303030,
             "strut": [DOCK, 0, 0, 0, 0, height - 1, 0, 0, 0, 0, 0, 0]},
            {"name": "gamma", "title": "Gamma maximized", "state": ["maximized_vert", "maximized_horz"],
             "color": COLORS["gamma"]},
            {"name": "delta", "title": "Delta minimized", "iconic": True, "color": COLORS["delta"]},
            {"name": "epsilon", "title": "Epsilon", "title_hex": "457073696c6f6e20ff2074c3a974c3",
             "color": COLORS["epsilon"], "x": 600, "y": 400},
            {"name": "zeta", "title": "Zeta terminal", "inc": [9, 19], "base": [4, 4],
             "color": COLORS["zeta"], "x": 300, "y": 250},
            {"name": "eta", "title": "Eta too big", "min": [1200, 800], "w": 1200, "h": 800,
             "color": COLORS["eta"]},
            {"name": "skip", "title": "Skips taskbar", "state": ["skip_taskbar"]},
            {"name": "other", "title": "Other workspace", "desktop": 1},
            {"name": "dialog", "title": "A dialog", "transient": "epsilon", "w": 200, "h": 120},
        ]
        xwin = spawn([window_python, "-c", XWIN, json.dumps(specs)], "xwin.log",
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        ids = json.loads(xwin.stdout.readline())
        spawn([window_python, "-c", TK_APP, "Alpha Tk", "460x320+150+120", "#20c040"], "tk.log")
        spawn([window_python, "-c", GTK_APP, "Beta GTK", "#2060e0"], "gtk.log")

        # What RemoteX must leave alone, taken once the window manager has set up the screen.
        randr_before = run(["xrandr", "--query"])
        host = spawn([binary, "up", "--no-serve", "--allow-local", "--port", str(args.port),
                      "--web-dir", str(repo / "web")], "remotex.log")
        wait_until(lambda: http("GET", "/api/status")[0] == 200, 15, what="remotex HTTP")

        names = ["Alpha Tk", "Beta GTK", "Gamma maximized", "Delta minimized", "Zeta terminal",
                 "Eta too big"]
        first = wait_until(lambda: (lambda b: b if all(n in by_title(b) for n in names) else None)(
            listing()), 20, what="the test windows to be listed")
        for name in names:
            ids.setdefault(name.split()[0].lower(), by_title(first)[name]["id"])
        work = first["workArea"]

        # ---- 1. the list
        def list_test():
            body = listing()
            titles = [w["title"] for w in body["windows"]]
            for left_out in ("Test dock", "Skips taskbar", "Other workspace", "A dialog"):
                if left_out in titles:
                    raise Fail(f"{left_out!r} should be left out: {titles}")
            eps = [t for t in titles if t.startswith("Epsilon")]
            if eps != ["Epsilon � tét�"]:
                raise Fail(f"cleaned title: {eps}")
            expected = cardinals(xprop_root("_NET_WORKAREA"))[:4]
            if [work["x"], work["y"], work["width"], work["height"]] != expected:
                raise Fail(f"work area {work} != _NET_WORKAREA {expected}")
            if work["x"] != DOCK:
                raise Fail(f"the dock isn't left out of the work area: {work}")
            # Topmost first, as the window manager stacks them.
            stack = run(["xprop", "-root", "_NET_CLIENT_LIST_STACKING"]).split("#", 1)[1]
            stack_ids = [int(v.strip(), 16) for v in stack.split(",")][::-1]
            listed = [w["id"] for w in body["windows"]]
            if [i for i in stack_ids if i in listed] != listed:
                raise Fail(f"order {listed} vs stacking {stack_ids}")
            t = by_title(body)
            if not t["Gamma maximized"]["maximized"] or t["Gamma maximized"]["zone"] != "full":
                raise Fail(f"maximized: {t['Gamma maximized']}")
            if not t["Delta minimized"]["minimized"] or t["Delta minimized"]["zone"] is not None:
                raise Fail(f"minimized: {t['Delta minimized']}")
            act = [w["id"] for w in body["windows"] if w["active"]]
            if act and act != [active_window()]:
                raise Fail(f"active {act} vs {active_window()}")
            for name in ("Alpha Tk", "Beta GTK", "Zeta terminal"):
                w = t[name]
                if not near((w["x"], w["y"], w["width"], w["height"]), visible(w["id"]), 0):
                    raise Fail(f"{name}: listed {w} but shows at {visible(w['id'])}")
            if t["Alpha Tk"]["app"] != "Tk" and not t["Alpha Tk"]["app"]:
                raise Fail(f"app name {t['Alpha Tk']['app']!r}")
            return f"{len(titles)} windows, work area {work['x']},{work['y']} {work['width']}x{work['height']}"

        check("1. Window list", list_test)

        tile_before = {}

        # ---- 2. four quarters
        def tile_test():
            order = ["alpha", "beta", "gamma", "delta"]
            body = arrange([{"id": ids[n], "zone": z} for n, z in zip(order, QUARTERS)])
            for r in body["results"]:
                if r["status"] != "ok" or not r["exact"] or not r["fits"]:
                    raise Fail(f"result {r}")
                tile_before[r["id"]] = r["before"]
            time.sleep(0.4)
            painted = []
            for n, z in zip(order, QUARTERS):
                want = zone_rect(work, z)
                got = visible(ids[n])
                if not near(got, want, 2):
                    raise Fail(f"{n}: shows at {got}, {z} is {want}")
                st = win_state(ids[n])
                if st & {"maximized_vert", "maximized_horz", "hidden"}:
                    raise Fail(f"{n} still {st}")
                painted.append((want, n))
            colors_settle(painted)
            if active_window() != ids["alpha"]:
                raise Fail(f"focused {active_window()}, expected alpha {ids['alpha']}")
            zones = {w["id"]: w["zone"] for w in body["windows"]}
            if [zones[ids[n]] for n in order] != QUARTERS:
                raise Fail(f"listed zones {zones}")
            return "4 quarters to the pixel, on screen, alpha focused"

        check("2. Tile four quarters", tile_test)

        # ---- 3. halves, full screen, and back into a quarter
        def halves_test():
            for zone in ("left", "right", "top", "bottom"):
                arrange([{"id": ids["epsilon"], "zone": zone}])
                got = visible(ids["epsilon"])
                if not near(got, zone_rect(work, zone), 2):
                    raise Fail(f"epsilon {zone}: {got}")
            arrange([{"id": ids["alpha"], "zone": "full"}])
            if not {"maximized_vert", "maximized_horz"} <= win_state(ids["alpha"]):
                raise Fail(f"alpha not maximized: {win_state(ids['alpha'])}")
            if by_title(listing())["Alpha Tk"]["zone"] != "full":
                raise Fail("alpha not listed as full")
            arrange([{"id": ids["alpha"], "zone": "top-left"}])
            got = visible(ids["alpha"])
            if not near(got, zone_rect(work, "top-left"), 2) or win_state(ids["alpha"]) & {
                    "maximized_vert", "maximized_horz"}:
                raise Fail(f"alpha back to a quarter: {got} {win_state(ids['alpha'])}")
            return "left, right, top, bottom, full, maximized -> quarter"

        check("3. Halves and full screen", halves_test)

        # ---- 4. windows that can't fit exactly
        def constrained_test():
            body = arrange([{"id": ids["zeta"], "zone": "bottom-right"}])
            r = body["results"][0]
            want = zone_rect(work, "bottom-right")
            got = visible(ids["zeta"])
            if r["status"] != "ok" or not near(got, want, 32) or not r["fits"]:
                raise Fail(f"zeta {got} vs {want}: {r}")
            if got[2] > want[2] or got[3] > want[3]:
                raise Fail(f"zeta is bigger than its quarter: {got}")
            zeta = got
            zeta_zone = by_title(body)["Zeta terminal"]["zone"]
            if zeta_zone != "bottom-right":
                raise Fail(f"zeta listed in {zeta_zone}")
            body = arrange([{"id": ids["eta"], "zone": "top-right"}])
            r = body["results"][0]
            got = visible(ids["eta"])
            if r["status"] != "ok" or r["exact"] or r["fits"]:
                raise Fail(f"eta (min 1200x800) reported {r}")
            if got[2] < 1200 or got[3] < 800:
                raise Fail(f"eta was made smaller than its minimum: {got}")
            return (f"terminal {zeta[2]}x{zeta[3]} in a {want[2]}x{want[3]} quarter; "
                    f"big window kept its {got[2]}x{got[3]} minimum, not exact")

        check("4. Size-constrained windows", constrained_test)

        # ---- 5. undo
        def undo_test():
            if len(tile_before) != 4:
                raise Fail("nothing to undo (check 2 failed)")
            placements = []
            for wid, b in tile_before.items():
                if b["maximized"]:
                    placements.append({"id": wid, "zone": "full"})
                else:
                    placements.append({"id": wid, "zone": "rect", "x": b["x"], "y": b["y"],
                                       "width": b["width"], "height": b["height"]})
            arrange(placements)
            for wid, b in tile_before.items():
                if b["maximized"]:
                    if not {"maximized_vert", "maximized_horz"} <= win_state(wid):
                        raise Fail(f"{wid} not maximized again")
                    continue
                got = visible(wid)
                if not near(got, (b["x"], b["y"], b["width"], b["height"]), 2):
                    raise Fail(f"{wid} at {got}, was {b}")
            return "4 windows back where they were, gamma maximized again"

        check("5. Undo", undo_test)

        # ---- 6. refusals
        def refusal_test():
            ok = {"placements": [{"id": ids["alpha"], "zone": "left"}]}
            st, _ = http("POST", "/api/windows/arrange", ok, origin="https://evil.example")
            if st != 403:
                raise Fail(f"other origin: {st}")
            # No Origin at all is how the CLI and the host panel call every route; browsers
            # always send one on cross-site POSTs, so that case is the 403 above.
            p = lambda **kw: {"placements": [{"id": ids["alpha"], "zone": "left", **kw}]}  # noqa: E731
            bad = [
                b"", b"{", b"[]", b"null", b'"x"', b"{}", json.dumps({"placements": []}).encode(),
                json.dumps({"placements": {}}).encode(),
                json.dumps({"placements": [{"id": ids[n], "zone": "left"} for n in
                                           ("alpha", "beta", "gamma", "delta", "epsilon")]}).encode(),
                json.dumps({"placements": [{"id": ids["alpha"], "zone": "left"},
                                           {"id": ids["alpha"], "zone": "right"}]}).encode(),
                json.dumps(p(zone="middle")).encode(), json.dumps(p(zone=5)).encode(),
                json.dumps(p(zone="")).encode(), json.dumps(p(zone=None)).encode(),
                json.dumps({"placements": [{"zone": "left"}]}).encode(),
                json.dumps({"placements": [{"id": 0, "zone": "left"}]}).encode(),
                json.dumps({"placements": [{"id": -5, "zone": "left"}]}).encode(),
                json.dumps({"placements": [{"id": 2 ** 33, "zone": "left"}]}).encode(),
                json.dumps({"placements": [{"id": str(ids["alpha"]), "zone": "left"}]}).encode(),
                json.dumps({"placements": [{"id": ids["alpha"] + 0.5, "zone": "left"}]}).encode(),
                json.dumps(p(zone="rect")).encode(),
                json.dumps(p(zone="rect", x=0, y=0, width=10, height=300)).encode(),
                json.dumps(p(zone="rect", x=99999, y=0, width=300, height=300)).encode(),
                json.dumps(p(zone="rect", x=0, y=0, width=300, height="300")).encode(),
                json.dumps({**p(), "display": 5}).encode(),
                json.dumps({**p(), "display": "x" * 100}).encode(),
            ]
            for raw in bad:
                st, _ = http("POST", "/api/windows/arrange", raw=raw)
                if st != 400:
                    raise Fail(f"{raw[:80]!r}: {st}")
            st, _ = http("POST", "/api/windows/arrange", raw=b'{"placements":[' + b" " * 9000 + b"]}")
            if st not in (400, 413):
                raise Fail(f"big body: {st}")
            # Nothing can be put off screen, where it would be lost: it is pulled back
            # so at least 64 px of it shows, its title bar included.
            alpha_home = visible(ids["alpha"])
            for rect in ((width + 100, 100, 400, 300), (-500, 100, 400, 300), (100, height - 10, 400, 300),
                         (width - 40, 100, 400, 300), (100, -280, 400, 300), (-16384, -16384, 400, 300)):
                st, body = http("POST", "/api/windows/arrange", {"placements": [
                    {"id": ids["alpha"], "zone": "rect", "x": rect[0], "y": rect[1],
                     "width": rect[2], "height": rect[3]}]})
                got = visible(ids["alpha"])
                shown_w = min(got[0] + got[2], width) - max(got[0], 0)
                shown_h = min(got[1] + got[3], height) - max(got[1], 0)
                if st != 200 or shown_w < 62 or shown_h < 62 or got[1] < 0:
                    raise Fail(f"off-screen {rect}: {st}, alpha at {got}, {shown_w}x{shown_h} on screen")
            st, body = http("POST", "/api/windows/arrange", {"placements": [
                {"id": ids["alpha"], "zone": "rect", "x": alpha_home[0], "y": alpha_home[1],
                 "width": alpha_home[2], "height": alpha_home[3]}]})
            if st != 200 or not near(visible(ids["alpha"]), alpha_home, 2):
                raise Fail(f"alpha not back at {alpha_home}: {visible(ids['alpha'])}")
            for wid in (0x7FFFFFF0, ids["dock"], ids["skip"], ids["other"], ids["dialog"]):
                st, _ = http("POST", "/api/windows/arrange", {"placements": [{"id": wid, "zone": "left"}]})
                if st != 404:
                    raise Fail(f"window {wid}: {st}")
            for method, path in (("POST", "/api/windows"), ("GET", "/api/windows/arrange"),
                                 ("DELETE", "/api/windows"), ("PUT", "/api/windows/arrange")):
                st, _ = http(method, path, raw=b"{}" if method != "GET" else None)
                if st != 405:
                    raise Fail(f"{method} {path}: {st}")
            if http("GET", "/api/windows?display=nonexistent")[1].get("display") is None:
                raise Fail("unknown display isn't answered with the primary one")
            host_alive()
            return (f"{len(bad)} bad bodies, other origin, 6 off-screen places pulled back, "
                    f"5 unknown or left-out windows, 4 wrong methods")

        check("6. Refused requests", refusal_test)

        # ---- 7. robustness
        def robust_test():
            # A window that closes while it is being moved.
            spec = [{"name": "theta", "title": "Theta closing", "color": 0x404040}]
            gone = spawn([window_python, "-c", XWIN, json.dumps(spec)], "theta.log",
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            theta = json.loads(gone.stdout.readline())["theta"]
            wait_until(lambda: theta in [w["id"] for w in listing()["windows"]], 10, what="theta")
            out = {}
            t = threading.Thread(target=lambda: out.update(r=http(
                "POST", "/api/windows/arrange", {"placements": [{"id": theta, "zone": "top-right"}]})))
            t.start()
            time.sleep(0.03)
            gone.kill()
            t.join(30)
            if out.get("r", (0,))[0] not in (200, 404, 500):
                raise Fail(f"closing window: {out}")
            host_alive()
            wait_until(lambda: theta not in [w["id"] for w in listing()["windows"]], 10,
                       what="theta to leave the list")
            # Requests at the same time.
            outs = []

            def worker(i):
                n = ["alpha", "beta", "epsilon", "zeta"][i % 4]
                outs.append(http("POST", "/api/windows/arrange",
                                 {"placements": [{"id": ids[n], "zone": QUARTERS[i % 4]}]})[0])
                outs.append(http("GET", "/api/windows")[0])

            threads = [threading.Thread(target=worker, args=(i,)) for i in range(8)]
            for th in threads:
                th.start()
            for th in threads:
                th.join(60)
            if outs.count(200) != 16:
                raise Fail(f"concurrent: {outs}")
            # Random bodies.
            rnd = random.Random(1234)
            keys = ["placements", "id", "zone", "x", "y", "width", "height", "display", "", "é"]
            values = [None, True, 0, -1, 1.5, 2 ** 40, "", "left", "rect", "full", [], {}, "\x00",
                      ids["alpha"], ids["beta"], [1, 2], "a" * 300]
            valid = [{"id": ids[n], "zone": z} for n in ("alpha", "beta", "epsilon")
                     for z in ("left", "full", "bottom-right")]
            statuses = {}
            for _ in range(300):
                def val(depth=0):
                    r = rnd.random()
                    if depth < 3 and r < 0.25:
                        return {rnd.choice(keys): val(depth + 1) for _ in range(rnd.randint(0, 4))}
                    if depth < 3 and r < 0.4:
                        return [val(depth + 1) for _ in range(rnd.randint(0, 5))]
                    return rnd.choice(values)
                body = {"placements": [rnd.choice(valid) if rnd.random() < 0.5 else val(1)
                                       for _ in range(rnd.randint(0, 5))]} \
                    if rnd.random() < 0.7 else val()
                raw = json.dumps(body).encode()
                if rnd.random() < 0.2:
                    raw = raw[: rnd.randint(0, len(raw))]
                st, _ = http("POST", "/api/windows/arrange", raw=raw)
                statuses[st] = statuses.get(st, 0) + 1
                if st not in (200, 400, 404):
                    raise Fail(f"{raw[:120]!r}: {st}")
            host_alive()
            return f"closing window ok, 8 at once ok, 300 random bodies {statuses}"

        check("7. Robustness", robust_test)

        # ---- 8. displays untouched
        def displays_test():
            after = run(["xrandr", "--query"])
            if after != randr_before:
                raise Fail(f"xrandr changed:\n{randr_before}\n---\n{after}")
            status = host_alive()
            if status.get("windowLayout") is not True:
                raise Fail(f"status windowLayout = {status.get('windowLayout')}")
            return after.splitlines()[0]

        check("8. Displays unchanged", displays_test)

        if args.viewer:
            shots = Path(args.shots).resolve() if args.shots else None
            if shots:
                shots.mkdir(parents=True, exist_ok=True)
            check("9. Viewer Windows panel", lambda: viewer_test(
                base, listing, ids, work, visible, near, zone_rect, shots, args.wm))

    except Exception as e:  # noqa: BLE001
        results.append(("setup", False, f"{type(e).__name__}: {e}"))
    finally:
        for p in procs:
            if p.stdin:
                try:
                    p.stdin.close()
                except OSError:
                    pass
        for p in reversed(procs):
            if p.poll() is None:
                p.terminate()
        for p in procs:
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()
        stop_isolated(home, tmp)
        # A sanitizer build reports memory errors as they happen and leaks at exit.
        host_log = tmp / "remotex.log"
        log = host_log.read_text(errors="replace") if host_log.exists() else ""
        for marker in ("ERROR: AddressSanitizer", "ERROR: LeakSanitizer", "runtime error:"):
            if marker in log:
                results.append(("Sanitizers", False, log[log.find(marker):][:3000]))
                break
        if not args.keep:
            shutil.rmtree(tmp, ignore_errors=True)

    width_name = max(len(n) for n, _, _ in results)
    for name, ok, detail in results:
        print(f"{'PASS' if ok else 'FAIL'}  {name.ljust(width_name)}  {detail}")
    if args.keep:
        print(f"kept {tmp}")
    ok = all(r[1] for r in results) and len(results) >= 8
    print(f"{args.wm}: {'all passed' if ok else 'FAILED'} ({sum(r[1] for r in results)}/{len(results)})")
    return 0 if ok else 1


def stop_isolated(home: Path, tmp: Path):
    """Stops whatever the private session started (it all has the throwaway HOME)."""
    mine = []
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/environ", "rb") as f:
                if f"HOME={home}".encode() in f.read().split(b"\0"):
                    mine.append(int(pid))
        except OSError:
            continue
    for pid in mine:
        try:
            os.kill(pid, 15)
        except OSError:
            pass
    time.sleep(1)
    for pid in mine:
        try:
            os.kill(pid, 9)
        except OSError:
            pass
    gvfs = tmp / "run" / "gvfs"
    if gvfs.exists() and os.path.ismount(gvfs):
        subprocess.run(["fusermount", "-u", str(gvfs)], capture_output=True)


ANDROID_UA = ("Mozilla/5.0 (Linux; Android 17; SM-S918B) AppleWebKit/537.36 "
              "(KHTML, like Gecko) Chrome/143.0.0.0 Mobile Safari/537.36")

PANEL_JS = """(() => {
  const p = document.getElementById('panel');
  const rows = [...document.querySelectorAll('#panelContent .windowRow')];
  return {
    open: p.open, view: p.dataset.view || '',
    rows: rows.map((r) => ({ id: Number(r.dataset.windowId), selected: r.classList.contains('selected'),
      title: r.querySelector('.rowTitle')?.textContent, meta: r.querySelector('.rowMeta')?.textContent })),
    tile: document.querySelector('#panelContent .windowsTile')?.textContent,
    tileDisabled: document.querySelector('#panelContent .windowsTile')?.disabled,
    undoDisabled: document.querySelector('#panelContent .windowsUndo')?.disabled,
    pressed: [...document.querySelectorAll('#panelContent .zoneButton[aria-pressed="true"]')].map((b) => b.dataset.zone),
    zones: document.querySelectorAll('#panelContent .zoneButton').length,
    status: document.querySelector('#panelContent .windowsStatus:not([hidden])')?.textContent || '',
  };
})()"""


def viewer_test(base, api_get, ids, work, visible, near, zone_rect, shots=None, wm=""):
    """The Windows panel, driven like a person would: on a computer, then on a phone."""
    from playwright.sync_api import sync_playwright

    notes = []
    with sync_playwright() as pw:
        browser = pw.chromium.launch(headless=True)
        for kind in ("computer", "phone"):
            if kind == "phone":
                ctx = browser.new_context(viewport={"width": 384, "height": 832}, device_scale_factor=3,
                                          is_mobile=True, has_touch=True, user_agent=ANDROID_UA)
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
            wait_until(lambda: page.evaluate("!document.getElementById('windowsButton').hidden"), 10,
                       what=f"{kind}: the Windows button")

            def ui():
                return page.evaluate(PANEL_JS)

            def press(selector, toolbar=False):
                if kind == "computer":
                    page.locator(selector).first.click()
                else:
                    if toolbar and page.evaluate(
                            "document.getElementById('toolbar').classList.contains('collapsed')"):
                        page.evaluate("document.getElementById('revealBar').click()")
                        time.sleep(0.4)
                    box = page.locator(selector).first.bounding_box()
                    if not box or box["width"] <= 0:
                        raise Fail(f"{kind}: {selector} isn't shown")
                    x, y = box["x"] + box["width"] / 2, box["y"] + box["height"] / 2
                    if not page.evaluate("([x, y, s]) => !!document.elementFromPoint(x, y)?.closest(s)",
                                         [x, y, selector]):
                        raise Fail(f"{kind}: {selector} is covered")
                    page.touchscreen.tap(x, y)
                time.sleep(0.25)

            press("#windowsButton", toolbar=True)
            wait_until(lambda: (lambda u: u["view"] == "windows" and u["rows"])(ui()), 10,
                       what=f"{kind}: the Windows panel")
            u = ui()
            listed = api_get()["windows"]
            if [r["id"] for r in u["rows"]] != [w["id"] for w in listed]:
                raise Fail(f"{kind}: rows {u['rows']} vs {listed}")
            if u["zones"] != 7:
                raise Fail(f"{kind}: {u['zones']} zone buttons")
            on_screen = [w for w in listed if not w["minimized"]][:4]
            if u["tile"] != f"Tile {len(on_screen)} windows" or u["tileDisabled"]:
                raise Fail(f"{kind}: tile button {u['tile']!r} disabled={u['tileDisabled']}")
            if not u["undoDisabled"]:
                raise Fail(f"{kind}: Undo is on before anything moved")

            # Tile, then undo.
            before = {w["id"]: visible(w["id"]) for w in on_screen}
            press("#panelContent .windowsTile")
            wait_until(lambda: not ui()["undoDisabled"], 20, what=f"{kind}: tiling to finish")
            zones = ["top-left", "top-right", "bottom-left", "bottom-right"] if len(on_screen) == 4 else None
            if zones is None:
                raise Fail(f"{kind}: expected 4 windows on screen, got {len(on_screen)}")
            for w, z in zip(on_screen, zones):
                got = visible(w["id"])
                if not near(got, zone_rect(work, z), 32):
                    raise Fail(f"{kind}: {w['title']} at {got} after Tile, {z} is {zone_rect(work, z)}")
            if shots:
                time.sleep(1.5)   # let a few video frames of the new layout arrive
                page.screenshot(path=str(shots / f"{wm}-{kind}-tiled.png"))
            spills = [w["title"] for w, z in zip(on_screen, zones)
                      if not inside(visible(w["id"]), zone_rect(work, z), 2)]
            shown = ui()["status"]
            if bool(spills) != ("overlaps" in shown):
                raise Fail(f"{kind}: message {shown!r} but windows spilling over: {spills}")
            metas = {r["id"]: r["meta"] for r in ui()["rows"]}
            for w, z in zip(on_screen, zones):
                label = z.replace("-", " ").capitalize()
                if not metas[w["id"]].endswith(label):
                    raise Fail(f"{kind}: row says {metas[w['id']]!r}, expected {label}")
            press("#panelContent .windowsUndo")
            # Undo disables itself at once; done is when Tile is usable again.
            wait_until(lambda: (lambda v: v["undoDisabled"] and not v["tileDisabled"])(ui()), 20,
                       what=f"{kind}: undo to finish")
            for wid, rect in before.items():
                got = visible(wid)
                if not near(got, rect, 2):
                    raise Fail(f"{kind}: {wid} at {got} after Undo, was {rect}")

            # Pick a window and a quarter.
            target = next(w for w in listed if w["title"].startswith("Epsilon"))
            press(f'#panelContent .windowRow[data-window-id="{target["id"]}"]')
            wait_until(lambda: any(r["selected"] and r["id"] == target["id"] for r in ui()["rows"]), 5,
                       what=f"{kind}: Epsilon selected")
            zone = "top-right" if kind == "computer" else "bottom-left"
            epsilon_before = visible(target["id"])
            press(f'#panelContent .zoneButton[data-zone="{zone}"]')
            wait_until(lambda: near(visible(target["id"]), zone_rect(work, zone), 2), 20,
                       what=f"{kind}: Epsilon in the {zone} quarter")
            wait_until(lambda: ui()["pressed"] == [zone], 10, what=f"{kind}: {zone} shown as current")
            if ui()["status"]:
                raise Fail(f"{kind}: unexpected message {ui()['status']!r}")
            press("#panelContent .windowsUndo")
            wait_until(lambda: (lambda v: v["undoDisabled"] and not v["tileDisabled"])(ui()), 20,
                       what=f"{kind}: undo of one window")
            if not near(visible(target["id"]), epsilon_before, 2):
                raise Fail(f"{kind}: Epsilon at {visible(target['id'])} after Undo, was {epsilon_before}")

            # Closing and reopening the panel keeps working.
            page.keyboard.press("Escape")
            wait_until(lambda: not ui()["open"], 5, what=f"{kind}: panel closed")
            press("#windowsButton", toolbar=True)
            wait_until(lambda: ui()["view"] == "windows" and ui()["rows"], 10, what=f"{kind}: reopened")
            page.keyboard.press("Escape")
            if errors:
                raise Fail(f"{kind}: {errors[:5]}")
            notes.append(f"{kind}: tile+undo, Epsilon to {zone}+undo")
            ctx.close()
        browser.close()
    return "; ".join(notes)


if __name__ == "__main__":
    sys.exit(main())
