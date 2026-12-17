#!/usr/bin/env python3
"""RemoteX extra displays and "All displays", fully isolated from the real desktop.

Starts a private Xvfb "desktop" with openbox, then `remotex up --no-serve --allow-local`
on it with a throwaway HOME, runtime folder and displays folder, and checks the extra
displays (separate X servers RemoteX runs, see linux/src/tr_vdisplay.h) with tools that
don't share RemoteX's code: xdpyinfo, xhost, xprop, xclip, and the process table.

  1. Before: no extra displays, no "All displays"; the host offers up to 3 extra, or
     says what to install when openbox is missing
  2. Adding: three extra displays, each its own X server the main display's size, only
     this user let in, no TCP; a fourth is refused; "All displays" lists them in order
     (side by side for two, 2x2 for three or four)
  3. Apps: the list holds installed apps; one opens on the display asked for and on no
     other; unknown apps, the main display and odd ids are refused
  4. Windows: /api/windows lists each display's own windows
  5. One clipboard: text copied on any display can be pasted on all of them, and text a
     viewer pastes is on every display by the time the host answers
  6. The host restarts: the displays and their apps keep running and are listed again
  7. A display's X server is killed: the host keeps running and drops that display
  8. Removing: a display and its apps stop, its X socket goes, "All displays" follows;
     removing it again, the main display or "All displays" is refused
  9. The desktop is unchanged: xrandr's report is the same at the end as at the start,
     and nothing RemoteX started is left running
 10. With --viewer: the viewer adds a display, shows "All displays", clicks and types
     into a tile, enlarges a tile and goes back, on a computer and on a phone layout

Nothing here touches $DISPLAY of the calling session, Tailscale, or real settings.
With --systemd the displays run as transient units of the calling user's systemd
(names carry a hash of the throwaway folder; every one is checked gone at the end).

Usage: python3 tests/linux/test_x11_displays.py --bin linux/build/remotex [--systemd] [--viewer]
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
from pathlib import Path

# A window that reports what it receives: each click and key goes to a log file.
PROBE = r'''
import ctypes, ctypes.util, os, sys
title, color, log = sys.argv[1], int(sys.argv[2], 16), sys.argv[3]
x = ctypes.CDLL(ctypes.util.find_library("X11"))
vp, ul, ci, cu = ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_uint
x.XOpenDisplay.restype = vp; x.XOpenDisplay.argtypes = [ctypes.c_char_p]
x.XDefaultRootWindow.restype = ul; x.XDefaultRootWindow.argtypes = [vp]
x.XCreateSimpleWindow.restype = ul
x.XCreateSimpleWindow.argtypes = [vp, ul, ci, ci, cu, cu, cu, ul, ul]
x.XSelectInput.argtypes = [vp, ul, ctypes.c_long]
x.XStoreName.argtypes = [vp, ul, ctypes.c_char_p]
x.XMapWindow.argtypes = [vp, ul]
x.XFlush.argtypes = [vp]
x.XNextEvent.argtypes = [vp, vp]
x.XLookupString.argtypes = [vp, ctypes.c_char_p, ci, vp, vp]
d = x.XOpenDisplay(None)
w = x.XCreateSimpleWindow(d, x.XDefaultRootWindow(d), 0, 0, 640, 400, 0, 0, color)
x.XSelectInput(d, w, (1 << 0) | (1 << 2))  # KeyPress, ButtonPress
x.XStoreName(d, w, title.encode())
x.XMapWindow(d, w)
x.XFlush(d)
with open(log, "a") as f:
    f.write("ready %s %d\n" % (os.environ.get("DISPLAY", ""), os.getpid()))
ev = (ctypes.c_long * 24)()
while True:
    x.XNextEvent(d, ev)
    kind = ctypes.cast(ev, ctypes.POINTER(ctypes.c_int))[0]
    with open(log, "a") as f:
        if kind == 4:  # ButtonPress: x and y after type, serial, send_event, display, window, root, subwindow, time
            b = ctypes.cast(ev, ctypes.POINTER(ctypes.c_int))
            f.write("button %d %d\n" % (b[16], b[17]))
        elif kind == 2:
            buf = ctypes.create_string_buffer(8)
            n = x.XLookupString(ev, buf, 8, None, None)
            f.write("key %s\n" % buf.raw[:n].decode("latin-1"))
'''


class Fail(Exception):
    pass


def wait_until(fn, timeout, interval=0.1, what="condition"):
    end = time.time() + timeout
    last = None
    while time.time() < end:
        try:
            v = fn()
            if v:
                return v
        except Exception as e:  # noqa: BLE001
            last = e
        time.sleep(interval)
    raise Fail(f"timed out waiting for {what}" + (f" ({last})" if last else ""))


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    ap.add_argument("--display", default=":94")
    ap.add_argument("--port", type=int, default=17464)
    ap.add_argument("--systemd", action="store_true",
                    help="run the displays as transient units of your systemd user manager")
    ap.add_argument("--viewer", action="store_true", help="also drive the viewer (needs Playwright and a GPU encoder)")
    ap.add_argument("--shots", default="", help="save viewer screenshots here")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()

    binary = str(Path(args.bin).resolve())
    repo = Path(__file__).resolve().parents[2]
    display = args.display
    if os.environ.get("DISPLAY") == display:
        print(f"refusing to run on the session display {display}", file=sys.stderr)
        return 2
    if Path(f"/tmp/.X11-unix/X{display.lstrip(':')}").exists():
        print(f"display {display} is already in use", file=sys.stderr)
        return 2

    tmp = Path(tempfile.mkdtemp(prefix="remotex-displays-"))
    home = tmp / "home"
    for sub in (".config", ".local/share/applications", ".cache"):
        (home / sub).mkdir(parents=True)
    (tmp / "run").mkdir(mode=0o700)
    displays_dir = tmp / "displays"
    probe = tmp / "probe.py"
    probe.write_text(PROBE)
    logs = tmp / "probe"
    logs.mkdir()

    run_dir = str(tmp / "run")
    if args.systemd:
        # The user manager's own runtime folder, so systemd-run reaches it.
        run_dir = os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
    env = {
        "PATH": os.environ.get("PATH", "/usr/bin:/bin"), "LANG": "C.UTF-8",
        "HOME": str(home), "XDG_CONFIG_HOME": str(home / ".config"),
        "XDG_DATA_HOME": str(home / ".local/share"), "XDG_CACHE_HOME": str(home / ".cache"),
        "XDG_RUNTIME_DIR": run_dir, "XDG_DATA_DIRS": "/usr/local/share:/usr/share",
        "DISPLAY": display, "NO_AT_BRIDGE": "1", "GTK_A11Y": "none",
        "REMOTEX_ALLOWED_LOGINS": "owner@example.com",
        "REMOTEX_DISPLAYS_DIR": str(displays_dir),
        "REMOTEX_VDISPLAY_SPAWN": "systemd" if args.systemd else "direct",
        "USER": os.environ.get("USER", ""), "LOGNAME": os.environ.get("USER", ""),
    }
    for k in ("PLAYWRIGHT_BROWSERS_PATH", "ASAN_OPTIONS", "UBSAN_OPTIONS"):
        if k in os.environ:   # sanitizer builds: reports to files, so detached helpers' count too
            env[k] = os.environ[k]

    # The probe app, opened through RemoteX's app list like any installed app.
    (home / ".local/share/applications/rxtest-probe.desktop").write_text(
        "[Desktop Entry]\nType=Application\nName=RX Probe\nComment=Test window\n"
        f"Exec={shutil.which('python3', path=env['PATH'])} {probe} \"RX Probe\" 3060d0 {logs}/probe.log\n")

    procs: list[subprocess.Popen] = []
    results: list[tuple[str, bool, str]] = []
    host = None

    def spawn(cmd, log_name, extra_env=None):
        log = open(tmp / log_name, "ab")
        p = subprocess.Popen(cmd, env={**env, **(extra_env or {})}, stdout=log, stderr=subprocess.STDOUT,
                             start_new_session=True)
        procs.append(p)
        return p

    def check(name, fn):
        try:
            detail = fn()
            results.append((name, True, detail or ""))
        except Exception as e:  # noqa: BLE001
            results.append((name, False, f"{type(e).__name__}: {e}"))

    def run(cmd, disp=None, inp=None):
        e = dict(env)
        if disp:
            e["DISPLAY"] = disp
        r = subprocess.run(cmd, env=e, capture_output=True, text=True, timeout=20, input=inp)
        return r.stdout

    base = f"http://127.0.0.1:{args.port}"

    def http(method, path, body=None, origin=base):
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(base + path, data=data, method=method)
        if data is not None:
            req.add_header("Content-Type", "application/json")
        if origin:
            req.add_header("Origin", origin)
        try:
            with urllib.request.urlopen(req, timeout=60) as r:
                return r.status, json.loads(r.read().decode() or "null")
        except urllib.error.HTTPError as e:
            text = e.read().decode("utf-8", "replace")
            try:
                return e.code, json.loads(text)
            except ValueError:
                return e.code, text

    def status():
        st, body = http("GET", "/api/status")
        if st != 200:
            raise Fail(f"status {st}")
        if host.poll() is not None:
            raise Fail(f"host exited with {host.returncode}")
        return body

    def displays():
        return {d["id"]: d for d in status()["displays"]}

    def xname(slot):
        return (displays_dir / str(slot) / "display").read_text().strip()

    def clients(disp):
        out = run(["xprop", "-root", "_NET_CLIENT_LIST"], disp)
        ids = [v.strip() for v in out.split("#", 1)[-1].split(",")] if "#" in out else []
        names = []
        for wid in ids:
            n = run(["xprop", "-id", wid, "WM_NAME"], disp)
            names.append(n.split("=", 1)[-1].strip().strip('"'))
        return names

    def remotex_procs():
        """Processes started for the extra displays: anything mentioning the throwaway folder."""
        found = []
        for pid in os.listdir("/proc"):
            if not pid.isdigit():
                continue
            try:
                cmd = open(f"/proc/{pid}/cmdline", "rb").read().replace(b"\0", b" ").decode("utf-8", "replace")
                envb = open(f"/proc/{pid}/environ", "rb").read()
            except OSError:
                continue
            if str(tmp) in cmd or f"HOME={home}".encode() in envb.split(b"\0"):
                found.append((int(pid), cmd.strip()[:120]))
        return found

    def units():
        if not args.systemd:
            return []
        out = subprocess.run(["systemctl", "--user", "list-units", "--all", "--plain", "--no-legend",
                              "remotex-display-*"], capture_output=True, text=True, timeout=20).stdout
        return [line.split()[0] for line in out.splitlines() if line.split()]

    def start_host():
        h = spawn([binary, "up", "--no-serve", "--allow-local", "--port", str(args.port),
                   "--web-dir", str(repo / "web")], "remotex.log")
        wait_until(lambda: http("GET", "/api/status")[0] == 200, 15, what="remotex HTTP")
        return h

    units_before = set(units())
    try:
        spawn(["Xvfb", display, "-screen", "0", "1920x1080x24", "-nolisten", "tcp", "-noreset"], "xvfb.log")
        wait_until(lambda: Path(f"/tmp/.X11-unix/X{display.lstrip(':')}").exists(), 10, what="Xvfb")
        spawn(["openbox", "--sm-disable"], "openbox.log")
        wait_until(lambda: "WINDOW" in run(["xprop", "-root", "_NET_SUPPORTING_WM_CHECK"]), 10, what="openbox")
        run(["xsetroot", "-solid", "#c02030"])
        randr_before = run(["xrandr", "--query"])
        host = start_host()

        # ---- 1. before
        def before_test():
            st = status()
            ids = list(displays())
            if any(i.startswith("virtual-") or i == "grid" for i in ids):
                raise Fail(f"unexpected displays {ids}")
            if not st.get("virtualDisplays") or st.get("extraDisplaysAllowed") != 3 or st.get("maxDisplays") != 4:
                raise Fail(f"status {[(k, st.get(k)) for k in ('virtualDisplays', 'extraDisplaysAllowed', 'maxDisplays')]}")
            if st.get("extraDisplaysMissing") != []:
                raise Fail(f"missing: {st.get('extraDisplaysMissing')}")
            # A host that finds everything but openbox: no adding, and it says what's missing.
            few = tmp / "no-openbox"
            few.mkdir()
            for prog in ("Xvfb", "dbus-daemon"):
                (few / prog).symlink_to(shutil.which(prog, path=env["PATH"]))
            port = args.port + 1
            h = spawn([binary, "up", "--no-serve", "--allow-local", "--port", str(port),
                       "--web-dir", str(repo / "web")], "no-openbox.log", {"PATH": str(few)})
            try:
                def other():
                    with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/status", timeout=5) as r:
                        return json.loads(r.read().decode())
                st2 = wait_until(other, 15, what="the host without openbox")
            finally:
                h.terminate()
                h.wait(timeout=10)
            got = {k: st2.get(k) for k in ("virtualDisplays", "extraDisplays", "extraDisplaysMissing")}
            if got != {"virtualDisplays": False, "extraDisplays": 0, "extraDisplaysMissing": ["openbox"]}:
                raise Fail(f"without openbox: {got}")
            return f"main {ids}, up to {st['extraDisplaysAllowed']} extra; without openbox it says so"
        check("1. Before", before_test)

        # ---- 2. adding
        main_id = next(iter(displays()))
        colours = {2: "#20a050", 3: "#2050c0", 4: "#d0a020"}

        def add_test():
            notes = []
            for slot in (2, 3, 4):
                t0 = time.time()
                st, body = http("POST", "/api/displays", {"width": 390, "height": 844})
                if st != 200 or body.get("id") != f"virtual-{slot}":
                    raise Fail(f"add {slot}: {st} {body}")
                if (body["pixelWidth"], body["pixelHeight"]) != (1920, 1080) or body.get("kind") != "extra":
                    raise Fail(f"display {slot}: {body}")
                xn = xname(slot)
                dims = run(["xdpyinfo"], xn).split("dimensions:")[1].split()[0]
                if dims != "1920x1080":
                    raise Fail(f"{xn} is {dims}")
                hosts = run(["xhost"], xn)
                if "access control enabled" not in hosts or f"SI:localuser:{env['USER']}" not in hosts or \
                        len([h for h in hosts.splitlines()[1:] if h.strip()]) != 1:
                    raise Fail(f"{xn} lets in: {hosts!r}")
                tcp = subprocess.run(["ss", "-ltn"], capture_output=True, text=True).stdout
                if f":{6000 + int(xn[1:])} " in tcp:
                    raise Fail(f"{xn} listens on TCP")
                run(["xsetroot", "-solid", colours[slot]], xn)
                notes.append(f"{xn} in {time.time() - t0:.1f}s")
                d = displays()
                grid = d.get("grid")
                if not grid or len(grid.get("tiles", [])) != slot:
                    raise Fail(f"grid after {slot}: {grid}")
                want = (3840, 1080) if slot == 2 else (3840, 2160)
                if (grid["pixelWidth"], grid["pixelHeight"]) != want:
                    raise Fail(f"grid size {grid['pixelWidth']}x{grid['pixelHeight']}, want {want}")
                order = [t["id"] for t in grid["tiles"]]
                if order != [main_id] + [f"virtual-{s}" for s in range(2, slot + 1)]:
                    raise Fail(f"grid order {order}")
            st, body = http("POST", "/api/displays", {})
            if st != 409:
                raise Fail(f"a fourth extra display: {st} {body}")
            if len([p for p in (displays_dir).iterdir()]) != 3:
                raise Fail(f"display folders: {sorted(p.name for p in displays_dir.iterdir())}")
            tiles = displays()["grid"]["tiles"]
            if [(t["x"], t["y"], t["w"], t["h"]) for t in tiles] != [(0, 0, .5, .5), (.5, 0, .5, .5),
                                                                     (0, .5, .5, .5), (.5, .5, .5, .5)]:
                raise Fail(f"tiles {tiles}")
            if args.systemd:
                new = sorted(set(units()) - units_before)
                if len(new) != 3 or not all(u.startswith("remotex-display-") for u in new):
                    raise Fail(f"units: {new}")
                notes.append(f"units {new[0][:-10]}…")
            return ", ".join(notes) + "; fourth refused (409)"
        check("2. Adding", add_test)

        # ---- 3. apps
        def apps_test():
            st, body = http("GET", "/api/apps")
            apps = {a["id"]: a for a in body.get("apps", [])}
            if st != 200 or "rxtest-probe.desktop" not in apps:
                raise Fail(f"apps {st} {list(apps)[:10]}")
            st, body = http("POST", "/api/displays/virtual-3/apps", {"app": "rxtest-probe.desktop"})
            if st != 200 or not body.get("opened"):
                raise Fail(f"open: {st} {body}")
            wait_until(lambda: "RX Probe" in clients(xname(3)), 10, what="the probe window on display 3")
            log = (logs / "probe.log").read_text()
            if f"ready {xname(3)}" not in log:
                raise Fail(f"probe ran on {log!r}")
            elsewhere = {d: clients(d) for d in (display, xname(2), xname(4))}
            if any("RX Probe" in v for v in elsewhere.values()):
                raise Fail(f"probe also on {elsewhere}")
            refused = []
            for path, b, want in (("/api/displays/virtual-3/apps", {"app": "nope.desktop"}, 404),
                                  ("/api/displays/virtual-3/apps", {"app": "../../etc/passwd"}, 404),
                                  ("/api/displays/virtual-3/apps", {}, 404),
                                  (f"/api/displays/{main_id}/apps", {"app": "rxtest-probe.desktop"}, 422),
                                  ("/api/displays/virtual-9/apps", {"app": "rxtest-probe.desktop"}, 422),
                                  ("/api/displays/grid/apps", {"app": "rxtest-probe.desktop"}, 422)):
                st, body = http("POST", path, b)
                if st != want:
                    raise Fail(f"{path} {b}: {st}, want {want}")
                refused.append(st)
            st, _ = http("POST", "/api/displays/virtual-3/apps", {"app": "rxtest-probe.desktop"}, origin="https://evil.example")
            if st != 403:
                raise Fail(f"another origin: {st}")
            return f"{len(apps)} apps; probe opened on display 3 only; refused {refused} and another origin"
        check("3. Apps", apps_test)

        # ---- 4. windows per display
        def windows_test():
            st, body = http("GET", "/api/windows?display=virtual-3")
            titles = [w["title"] for w in body.get("windows", [])]
            if st != 200 or titles != ["RX Probe"]:
                raise Fail(f"display 3 windows: {st} {body}")
            st, body = http("GET", "/api/windows?display=virtual-2")
            if st != 200 or body.get("windows"):
                raise Fail(f"display 2 windows: {body}")
            st, body = http("GET", "/api/windows?display=grid")
            if body.get("supported") is not False:
                raise Fail(f"grid windows: {body}")
            return "display 3 lists its probe; display 2 none; the grid asks to pick one"
        check("4. Windows", windows_test)

        # ---- 5. clipboard
        def clipboard_test():
            notes = []
            for src, text in ((xname(2), "from display two"), (display, "from the desktop"),
                              (xname(4), "ünïcode from four ✓")):
                subprocess.run(["xclip", "-selection", "clipboard", "-i"], env={**env, "DISPLAY": src},
                               input=text.encode(), timeout=10)
                for dst in (display, xname(2), xname(3), xname(4)):
                    wait_until(lambda: run(["xclip", "-selection", "clipboard", "-o"], dst) == text, 8,
                               what=f"{text!r} on {dst}")
                notes.append(f"{src}→all")
            # Pasted from a viewer: on every display by the time the host answers, so the
            # Ctrl+V the viewer sends next finds it on whichever display it goes to.
            text = "pasted from the viewer"
            st, _ = http("POST", "/api/clipboard", {"text": text})
            if st != 200:
                raise Fail(f"clipboard write {st}")
            late = [d for d in (display, xname(2), xname(3), xname(4))
                    if run(["xclip", "-selection", "clipboard", "-o"], d) != text]
            if late:
                raise Fail(f"viewer's text not yet on {late} when the host answered")
            notes.append("viewer→all at once")
            return ", ".join(notes)
        check("5. One clipboard", clipboard_test)

        # ---- 6. host restart
        def restart_test():
            nonlocal host
            probe_pid = int((logs / "probe.log").read_text().split("ready", 1)[1].split()[1])
            host.send_signal(signal.SIGTERM)
            host.wait(20)
            time.sleep(1)
            for slot in (2, 3, 4):
                if run(["xdpyinfo"], xname(slot)).find("dimensions") < 0:
                    raise Fail(f"display {slot} stopped with the host")
            os.kill(probe_pid, 0)
            if args.systemd and len(set(units()) - units_before) != 3:
                raise Fail(f"units after the host stopped: {set(units()) - units_before}")
            host = start_host()
            d = displays()
            if not all(f"virtual-{s}" in d for s in (2, 3, 4)) or len(d["grid"]["tiles"]) != 4:
                raise Fail(f"after restart: {list(d)}")
            return "displays and the probe app kept running; listed again"
        check("6. Host restart", restart_test)

        # ---- 7. a display's X server dies
        def crash_test():
            pid = None
            for p, cmd in remotex_procs():
                if cmd.startswith("Xvfb " + xname(4) + " "):
                    pid = p
            if not pid:
                raise Fail("no Xvfb for display 4")
            x4 = xname(4)
            os.kill(pid, signal.SIGKILL)
            wait_until(lambda: "virtual-4" not in displays(), 15, what="display 4 to be dropped")
            n4 = x4.lstrip(":")
            wait_until(lambda: not Path(f"/tmp/.X11-unix/X{n4}").exists() and not Path(f"/tmp/.X{n4}-lock").exists(),
                       5, what=f"{x4}'s socket and lock to be cleaned up")
            st = status()
            if len(displays()["grid"]["tiles"]) != 3:
                raise Fail(f"grid after the crash: {displays()['grid']}")
            if (displays_dir / "4").exists():
                time.sleep(3)
                if (displays_dir / "4").exists():
                    raise Fail("display 4's folder is left behind")
            return f"host kept running ({st['connections']} sessions); display 4 dropped, grid 3 tiles"
        check("7. A display crashes", crash_test)

        # ---- 8. removing
        def remove_test():
            probe_pid = int((logs / "probe.log").read_text().split("ready", 1)[1].split()[1])
            x3 = xname(3)
            st, body = http("DELETE", "/api/displays/virtual-3")
            if st != 200:
                raise Fail(f"remove: {st} {body}")
            if Path(f"/tmp/.X11-unix/X{x3.lstrip(':')}").exists():
                raise Fail(f"{x3}'s socket is still there")
            try:
                os.kill(probe_pid, 0)
                raise Fail("the probe app is still running")
            except ProcessLookupError:
                pass
            d = displays()
            if "virtual-3" in d or len(d["grid"]["tiles"]) != 2 or d["grid"]["pixelHeight"] != 1080:
                raise Fail(f"after removing: {list(d)} {d.get('grid')}")
            codes = [http("DELETE", p)[0] for p in ("/api/displays/virtual-3", f"/api/displays/{main_id}",
                                                    "/api/displays/grid")]
            if codes != [404, 422, 422]:
                raise Fail(f"refusals {codes}")
            st, _ = http("DELETE", "/api/displays/virtual-2", origin="https://evil.example")
            if st != 403:
                raise Fail(f"another origin: {st}")
            st, _ = http("DELETE", "/api/displays/virtual-2")
            if st != 200 or "grid" in displays():
                raise Fail(f"last extra display: {st} {list(displays())}")
            return "display 3 and its app stopped; grid followed; refusals " + str(codes)
        check("8. Removing", remove_test)

        # ---- 9. the desktop is unchanged, nothing left
        def leftover_test():
            if run(["xrandr", "--query"]) != randr_before:
                raise Fail("xrandr report changed")
            # The test's own desktop and host are fine, and xclip holding the desktop's clipboard.
            mine = {p.pid for p in procs}
            extra = [p for p in remotex_procs() if p[0] not in mine and not p[1].startswith("xclip ")]
            if extra:
                raise Fail(f"still running: {extra}")
            if list(displays_dir.iterdir()):
                raise Fail(f"left in the displays folder: {list(displays_dir.iterdir())}")
            new_units = set(units()) - units_before
            if new_units:
                raise Fail(f"units left: {new_units}")
            return "xrandr unchanged; no display services, folders or units left"
        check("9. Desktop unchanged", leftover_test)

        if args.viewer:
            from test_x11_displays_viewer import viewer_test  # noqa: PLC0415
            check("10. Viewer", lambda: viewer_test(base, http, displays, xname, clients, logs, run,
                                                     display, args.shots))
    except Exception as e:  # noqa: BLE001
        results.append(("setup", False, f"{type(e).__name__}: {e}"))
    finally:
        # Stop any extra display still running, through RemoteX first.
        try:
            if host and host.poll() is None:
                for d in list(displays()):
                    if d.startswith("virtual-"):
                        http("DELETE", f"/api/displays/{d}")
        except Exception:  # noqa: BLE001
            pass
        for p in procs:
            try:
                os.killpg(p.pid, signal.SIGTERM)
            except OSError:
                pass
        for p in procs:
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                os.killpg(p.pid, signal.SIGKILL)
        for unit in set(units()) - units_before:
            subprocess.run(["systemctl", "--user", "stop", unit], capture_output=True, timeout=20)
        for pid, _ in remotex_procs():
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        host_log = tmp / "remotex.log"
        log = host_log.read_text(errors="replace") if host_log.exists() else ""
        for marker in ("ERROR: AddressSanitizer", "ERROR: LeakSanitizer", "runtime error:"):
            if marker in log:
                results.append(("Sanitizers", False, log[log.find(marker):][:3000]))
                break
        if not args.keep:
            shutil.rmtree(tmp, ignore_errors=True)

    width = max(len(n) for n, _, _ in results)
    for name, ok, detail in results:
        print(f"{'PASS' if ok else 'FAIL'}  {name.ljust(width)}  {detail}")
    if args.keep:
        print(f"kept {tmp}")
    ok = all(r[1] for r in results) and len(results) >= 9
    print(f"displays ({'systemd' if args.systemd else 'direct'}): {'all passed' if ok else 'FAILED'} "
          f"({sum(r[1] for r in results)}/{len(results)})")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
