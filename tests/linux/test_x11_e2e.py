#!/usr/bin/env python3
"""RemoteX Xorg end-to-end test, fully isolated from the real desktop.

Starts a private Xvfb display, runs `remotex up --no-serve --allow-local` against
it with a throwaway HOME / XDG_CONFIG_HOME, connects headless Chromium (Playwright)
as the viewer, and checks:

  1. Page loads with no JS errors and no HTTP >= 400 responses
  2. WebRTC video connects and decodes frames at the screen's resolution
  3. Screen changes on the X display reach the viewer (damage-driven capture)
  4. Mouse move / click from the viewer land at the right X coordinates (xev)
  5. Wheel scrolling becomes X buttons 4/5
  6. Typing in the viewer produces the right X key events
  7. Clipboard: host -> viewer and viewer -> host through /api/clipboard
  8. File upload to ~/Downloads (in the throwaway HOME)
  9. `remotex status` reports the running host
 10. Security: forged "tailscale serve" requests from a local non-root process are
     refused over TCP and over the private Unix socket, a forged request whose client
     closes at once (TIME_WAIT is listed as uid 0) can't change the clipboard,
     X-Forwarded-For can't fake a local request, the private socket is 0600 in a 0700
     directory, and the viewer page sends anti-framing headers (optionally: another
     local user is refused, --other-user)
 11. `remotex qr` prints a QR code that decodes back to the viewer URL
 12. Files panel: list, download and upload; paths and links out of home are refused
 13. Files panel: a folder downloads as a ZIP file, the transfer rows report progress,
     and a running download can be followed and cancelled

Nothing here touches $DISPLAY of the calling session, Tailscale, or real settings.

Usage: python3 tests/linux/test_x11_e2e.py --bin linux/build/remotex [--display :77]
"""

from __future__ import annotations

import argparse
import http.client
import io
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import zipfile
from pathlib import Path

PRELOAD = r"""
(() => {
  window.__rx = { peer: null };
  const Base = window.RTCPeerConnection;
  window.RTCPeerConnection = class extends Base {
    constructor(...a) { super(...a); window.__rx.peer = this; }
  };
})();
"""

VIDEO_STATS_JS = """(async () => {
  const pc = window.__rx && window.__rx.peer;
  if (!pc) return { state: 'no-peer' };
  const stats = await pc.getStats();
  let v = null;
  for (const s of stats.values()) if (s.type === 'inbound-rtp' && s.kind === 'video') v = s;
  const codec = v && v.codecId ? (stats.get(v.codecId) || {}).mimeType : null;
  return { state: pc.connectionState, framesDecoded: v ? v.framesDecoded || 0 : 0,
           frameWidth: v ? v.frameWidth || 0 : 0, frameHeight: v ? v.frameHeight || 0 : 0,
           bytes: v ? v.bytesReceived || 0 : 0, codec: codec || 'unknown' };
})()"""


class Fail(Exception):
    pass


def wait_until(fn, timeout, interval=0.2, what="condition"):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        last = fn()
        if last:
            return last
        time.sleep(interval)
    raise Fail(f"timed out waiting for {what} (last={last!r})")


def http_json(url, method="GET", body=None, origin=None):
    headers = {"Accept": "application/json", "Host": url.split("/")[2]}
    data = None
    if origin:
        headers["Origin"] = origin
    if body is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(body).encode()
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    with urllib.request.urlopen(req, timeout=8) as r:
        return json.loads(r.read().decode() or "{}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    ap.add_argument("--display", default=":77")
    ap.add_argument("--port", type=int, default=17442)
    ap.add_argument("--size", default="1280x720")
    ap.add_argument("--keep", action="store_true", help="keep the temp dir for inspection")
    ap.add_argument("--other-user", default="",
                    help="also check that this local account is refused (uses sudo -n -u USER curl)")
    args = ap.parse_args()

    binary = str(Path(args.bin).resolve())
    repo = Path(__file__).resolve().parents[2]
    web_dir = repo / "web"
    width, height = (int(v) for v in args.size.split("x"))
    real_display = os.environ.get("DISPLAY")
    if real_display and real_display == args.display:
        print(f"refusing to run on the session display {real_display}", file=sys.stderr)
        return 2

    tmp = Path(tempfile.mkdtemp(prefix="remotex-e2e-"))
    home = tmp / "home"
    (home / "Downloads").mkdir(parents=True)
    (home / "Desktop").mkdir(parents=True)
    env = {k: v for k, v in os.environ.items()
           if k not in ("WAYLAND_DISPLAY", "XAUTHORITY", "HYPRLAND_INSTANCE_SIGNATURE")}
    env.update(DISPLAY=args.display, HOME=str(home), XDG_CONFIG_HOME=str(tmp / "config"),
               XDG_STATE_HOME=str(tmp / "state"), XDG_RUNTIME_DIR=str(tmp / "run"),
               # lets check 10's forged requests carry an allowed login, so only the
               # "is this really tailscaled?" check stands between them and the host
               REMOTEX_ALLOWED_LOGINS="owner@example.com")
    (tmp / "run").mkdir(mode=0o700)

    procs: list[subprocess.Popen] = []
    results: list[tuple[str, bool, str]] = []

    def spawn(cmd, log_name, **kw):
        log = open(tmp / log_name, "wb")
        p = subprocess.Popen(cmd, env=env, stdout=log, stderr=subprocess.STDOUT,
                             start_new_session=True, **kw)
        procs.append(p)
        return p

    def check(name, fn):
        try:
            detail = fn()
            results.append((name, True, detail or ""))
        except Exception as e:  # noqa: BLE001
            results.append((name, False, f"{type(e).__name__}: {e}"))

    try:
        xvfb = spawn(["Xvfb", args.display, "-screen", "0", f"{width}x{height}x24",
                      "-nolisten", "tcp", "+extension", "RANDR"], "xvfb.log")
        sock = Path(f"/tmp/.X11-unix/X{args.display.lstrip(':')}")
        wait_until(lambda: sock.exists() and xvfb.poll() is None, 10, what="Xvfb")
        time.sleep(0.3)

        # xev fills the top of the screen and logs every input event it receives.
        xev_h = height - 120
        xev_log = tmp / "xev.log"
        spawn(["xev", "-geometry", f"{width}x{xev_h}+0+0", "-event", "keyboard",
               "-event", "mouse"], "xev.log")
        spawn(["xclock", "-digital", "-update", "1", "-geometry", f"300x60+10+{xev_h + 20}"],
              "xclock.log")
        time.sleep(0.8)

        host_log = tmp / "remotex.log"
        host = spawn([binary, "up", "--no-serve", "--allow-local", "--port", str(args.port),
                      "--web-dir", str(web_dir)], "remotex.log")
        base = f"http://127.0.0.1:{args.port}"
        wait_until(lambda: _status_ok(base), 15, what="remotex HTTP")

        from playwright.sync_api import sync_playwright

        with sync_playwright() as pw:
            browser = pw.chromium.launch(headless=True)
            # The viewer asks the host for at most its own screen size, so give it a screen
            # as large as the X display. Then the only scaling left is the codec level that
            # check 2 is about.
            page = browser.new_page(viewport={"width": width, "height": height},
                                    screen={"width": width, "height": height})
            errors: list[str] = []
            page.on("pageerror", lambda e: errors.append(f"pageerror: {e}"))
            page.on("console", lambda m: errors.append(f"console.error: {m.text}")
                    if m.type == "error" else None)
            page.on("response", lambda r: errors.append(f"http {r.status} {r.url}")
                    if r.status >= 400 else None)
            page.add_init_script(PRELOAD)
            page.goto(base + "/")

            stats = {}

            def video_ok():
                nonlocal stats
                stats = page.evaluate(VIDEO_STATS_JS)
                return stats.get("state") == "connected" and stats.get("framesDecoded", 0) >= 3
            def video_test():
                wait_until(video_ok, 30, what="decoded video")
                fw, fh = stats["frameWidth"], stats["frameHeight"]
                # Chromium offers every H.264 profile at level 3.1 (896x504 at 60 fps);
                # the viewer must raise the level so the host streams the full screen.
                # The host encodes even sizes, so an odd side loses its last pixel.
                want_w, want_h = width - width % 2, height - height % 2
                _assert((fw, fh) == (want_w, want_h),
                        f"stream {fw}x{fh} is not the full {want_w}x{want_h} screen")
                sess = (http_json(base + "/api/status").get("sessions") or [{}])[0]
                return (f"codec={stats['codec']} {fw}x{fh} frames={stats['framesDecoded']} "
                        f"encoder={sess.get('encoder')} capture={sess.get('capture')} fps={sess.get('fps')}")
            check("2. Video connects and decodes", video_test)

            def live_updates():
                f0 = page.evaluate(VIDEO_STATS_JS)["framesDecoded"]
                time.sleep(3.2)  # xclock ticks every second
                f1 = page.evaluate(VIDEO_STATS_JS)["framesDecoded"]
                _assert(f1 > f0, f"no new frames while the clock ticked ({f0} -> {f1})")
                return f"{f1 - f0} frames in 3.2 s of clock updates"
            check("3. Screen changes reach the viewer", live_updates)

            video = page.locator("video").first
            box = video.bounding_box()
            _assert(box is not None, "no <video> element")

            def to_page(x, y):
                return box["x"] + box["width"] * x / width, box["y"] + box["height"] * y / height

            def mouse_test():
                tx, ty = 400, 300
                px, py = to_page(tx, ty)
                page.mouse.move(px - 30, py - 30)
                page.mouse.move(px, py, steps=5)
                time.sleep(0.6)
                page.mouse.down()
                page.mouse.up()
                log = wait_until(lambda: _read(xev_log) if "ButtonRelease" in _read(xev_log) else None,
                                 5, what="ButtonRelease in xev")
                presses = re.findall(r"ButtonPress event.*?\n.*?\(([-\d]+),([-\d]+)\), root:\(([-\d]+),([-\d]+)\).*?\n.*?button (\d+)", log)
                _assert(presses, "no ButtonPress parsed")
                rx, ry, btn = int(presses[-1][2]), int(presses[-1][3]), int(presses[-1][4])
                _assert(btn == 1, f"button {btn} != 1")
                _assert(abs(rx - tx) <= 3 and abs(ry - ty) <= 3,
                        f"click landed at ({rx},{ry}), expected ({tx},{ty})")
                return f"click at ({rx},{ry}) for target ({tx},{ty}), button 1"
            check("4. Mouse move + click", mouse_test)

            def wheel_test():
                before = _read(xev_log).count("button 5")
                page.mouse.wheel(0, 240)
                time.sleep(0.8)
                after = _read(xev_log).count("button 5")
                _assert(after > before, "no button-5 (scroll down) events")
                up_before = _read(xev_log).count("button 4")
                page.mouse.wheel(0, -240)
                time.sleep(0.8)
                _assert(_read(xev_log).count("button 4") > up_before, "no button-4 (scroll up) events")
                return f"{(after - before) // 2} scroll-down clicks for 240 px"
            check("5. Wheel scrolling", wheel_test)

            def key_test():
                page.keyboard.type("hey1", delay=60)
                page.keyboard.press("Shift+KeyA")
                page.keyboard.press("Enter")
                time.sleep(0.8)
                log = _read(xev_log)
                syms = re.findall(r"KeyPress event.*?\n.*?\n.*?keysym 0x[0-9a-f]+, (\w+)\)", log)
                want = ["h", "e", "y", "1", "Shift_L", "A", "Return"]
                tail = [s for s in syms if s in want]
                _assert(all(w in tail for w in want), f"missing keys, got {syms[-12:]}")
                return "keysyms " + " ".join(tail[-7:])
            check("6. Keyboard", key_test)

            origin = base

            def clipboard_test():
                subprocess.run(["xclip", "-selection", "clipboard", "-i"], input=b"from-host-42",
                               env=env, check=True, timeout=5)
                time.sleep(0.3)
                got = page.evaluate("fetch('/api/clipboard',{cache:'no-store'}).then(r=>r.json())")
                _assert("from-host-42" in json.dumps(got), f"host->viewer clipboard: {got}")
                r = page.evaluate("""fetch('/api/clipboard',{method:'POST',
                    headers:{'Content-Type':'application/json'},
                    body:JSON.stringify({text:'from-viewer-7'})}).then(r=>r.status)""")
                _assert(r == 200, f"POST /api/clipboard -> {r}")
                time.sleep(0.4)
                out = subprocess.run(["xclip", "-selection", "clipboard", "-o"], env=env,
                                     capture_output=True, timeout=5).stdout.decode()
                _assert(out == "from-viewer-7", f"X clipboard has {out!r}")
                return "host->viewer and viewer->host text ok"
            check("7. Clipboard both ways", clipboard_test)

            def upload_test():
                status = page.evaluate("""(async () => {
                  const body = new TextEncoder().encode('remotex upload test');
                  const r = await fetch('/api/files/upload', {method: 'POST', body,
                    headers: {'X-Filename': encodeURIComponent('rx-test.txt'),
                              'X-Destination': 'downloads'}});
                  return {status: r.status, text: await r.text()};
                })()""")
                saved = home / "Downloads" / "rx-test.txt"
                if status["status"] != 200 or not saved.exists():
                    raise Fail(f"upload -> {status}; Downloads has {list((home / 'Downloads').iterdir())}")
                return f"saved {saved.name} ({saved.stat().st_size} bytes)"
            check("8. File upload to Downloads", upload_test)

            def transfer_row(name):
                row = page.locator(".tqRow", has_text=name).last
                page.wait_for_function(
                    "n => [...document.querySelectorAll('.tqRow.status-done')].some(r => r.textContent.includes(n))",
                    arg=name, timeout=10000)
                return row.inner_text()

            def file_browser_test():
                docs = home / "Documents"
                docs.mkdir(exist_ok=True)
                (docs / "remote.txt").write_text("from the remote computer\n")
                (home / ".hidden-note").write_text("x")
                outside = tmp / "outside"
                outside.mkdir(exist_ok=True)
                (outside / "secret.txt").write_text("secret")
                (home / "escape").symlink_to(outside)

                # Refusals, sent from Python so the page's error log stays clean.
                def refused(path, endpoint="list"):
                    try:
                        http_json(base + f"/api/files/{endpoint}", "POST", {"path": path}, origin=base)
                    except urllib.error.HTTPError as e:
                        return e.code
                    return 200
                for path, endpoint, want in (("..", "list", 400), ("/etc", "list", 400),
                                             ("escape", "list", 403),
                                             ("escape/secret.txt", "fetch", 403),
                                             ("Documents", "fetch", 400)):
                    got = refused(path, endpoint)
                    _assert(got == want, f"{endpoint} {path!r} -> {got}, expected {want}")
                try:
                    http_json(base + "/api/files/list", "POST", {"path": ""}, origin="https://evil.example")
                    raise Fail("list from another origin was allowed")
                except urllib.error.HTTPError as e:
                    _assert(e.code == 403, f"cross-origin list -> {e.code}")

                # The panel, as a person uses it. The button shows once the host reports support.
                _assert(page.evaluate("!document.getElementById('filesButton').hidden"),
                        "Files button is hidden")
                page.evaluate("document.getElementById('filesButton').click()")
                page.locator('.filesRow[data-name="Documents"]').wait_for(timeout=8000)
                names = page.eval_on_selector_all(".filesRow", "rs => rs.map(r => r.dataset.name)")
                _assert("escape" not in names, f"link out of home is listed: {names}")
                _assert(".hidden-note" not in names, "hidden file shown by default")
                page.locator('.filesRow[data-name="Documents"]').click()
                page.locator('.filesRow[data-name="remote.txt"]').wait_for(timeout=8000)

                page.locator('.filesRow[data-name="remote.txt"]').click()
                with page.expect_download(timeout=10000) as dl_info:
                    page.locator(".filesActions .filesPrimary", has_text="Download").click()
                dl = dl_info.value
                got = Path(dl.path()).read_text()
                _assert(got == "from the remote computer\n", f"downloaded {got!r}")
                _assert(dl.suggested_filename == "remote.txt", f"name {dl.suggested_filename!r}")

                page.set_input_files("#filesUploadInput", files=[
                    {"name": "from-viewer.txt", "mimeType": "text/plain", "buffer": b"uploaded into Documents"}])
                page.locator('.filesRow[data-name="from-viewer.txt"]').wait_for(timeout=10000)
                saved = docs / "from-viewer.txt"
                _assert(saved.read_text() == "uploaded into Documents", "upload content differs")
                row = transfer_row("from-viewer.txt")
                _assert("↑" in row and "✓" in row and "23 B" in row, f"upload row: {row!r}")

                page.keyboard.press("Escape")
                return ("listed Home and Documents, downloaded remote.txt, uploaded into Documents; "
                        ".., /etc, link out of home and cross-origin refused")
            check("12. File browser", file_browser_test)

            def folder_zip_test():
                top = home / "Project"
                (top / "src" / "empty").mkdir(parents=True)
                (top / "src" / "main.c").write_text("int main(void) { return 0; }\n" * 2000)
                (top / ".hidden").write_text("kept")
                (top / "سلام 1.bin").write_bytes(os.urandom(3_000_000))
                (top / "outside").symlink_to(tmp / "outside")
                big = home / "big.bin"
                big.write_bytes(os.urandom(1 << 20) * 80)   # over the 64 MB the page fetches itself

                page.evaluate("document.getElementById('filesButton').click()")
                page.locator(".filesCrumb").first.click()
                page.locator('.filesRow[data-name="Project"]').wait_for(timeout=8000)

                # Ticking a folder selects it without opening it.
                page.locator('.filesRow[data-name="Project"] .filesCheck').click()
                button = page.locator(".filesActions .filesPrimary", has_text="Download")
                _assert(button.inner_text() == "Download ZIP", f"button says {button.inner_text()!r}")
                with page.expect_download(timeout=15000) as dl_info:
                    button.click()
                dl = dl_info.value
                _assert(dl.suggested_filename == "Project.zip", f"name {dl.suggested_filename!r}")
                with zipfile.ZipFile(dl.path()) as z:
                    _assert(z.testzip() is None, "damaged ZIP")
                    got = {n: z.read(n) for n in z.namelist() if not n.endswith("/")}
                    folders = {n for n in z.namelist() if n.endswith("/")}
                want = {f"Project/{p.relative_to(top)}": p.read_bytes()
                        for p in top.rglob("*") if p.is_file() and not p.is_symlink()}
                _assert(got == want, f"ZIP has {sorted(got)}, expected {sorted(want)}")
                _assert(folders == {"Project/", "Project/src/", "Project/src/empty/"}, f"folders {folders}")
                row = transfer_row("Project.zip")
                _assert("↓" in row and "✓" in row and "1 left out" in row, f"download row: {row!r}")

                # A big file goes through the browser's own downloader; the host reports progress.
                page.locator('.filesRow[data-name="big.bin"]').click()
                with page.expect_download(timeout=30000) as dl_info:
                    button.click()
                path = dl_info.value.path()
                _assert(Path(path).read_bytes() == big.read_bytes(), "big file differs")
                row = transfer_row("big.bin")
                _assert("✓" in row and "80.0 MB" in row, f"big row: {row!r}")

                # Keyboard: Space selects a folder, Enter opens it.
                folder = page.locator('.filesRow[data-name="Project"]')
                folder.focus()
                page.keyboard.press("Space")
                _assert(folder.get_attribute("aria-selected") == "true", "Space didn't select the folder")
                page.keyboard.press("Enter")
                page.locator('.filesRow[data-name="src"]').wait_for(timeout=8000)
                page.keyboard.press("Escape")

                # Progress and cancel, as the viewer uses them, with a client that stops reading.
                def post(endpoint, body, origin=base):
                    return http_json(base + f"/api/files/{endpoint}", "POST", body, origin=origin)
                token = post("fetch", {"path": "big.bin"})["token"]
                progress = base + f"/api/files/progress?token={token}"
                _assert(http_json(progress)["state"] == "waiting", "should be waiting")
                with urllib.request.urlopen(base + f"/api/files/download?token={token}", timeout=10) as r:
                    r.read(1 << 20)
                    st = wait_until(lambda: (lambda p: p if p["queued"] else None)(http_json(progress)),
                                    5, what="a running download")
                    _assert(st["state"] == "running" and 0 < st["sent"] < st["total"] == 80 << 20, f"{st}")
                    try:
                        post("cancel", {"token": token}, origin="https://evil.example")
                        raise Fail("cancel from another origin was allowed")
                    except urllib.error.HTTPError as e:
                        _assert(e.code == 403, f"cross-origin cancel -> {e.code}")
                    _assert(post("cancel", {"token": token})["state"] == "cancelled", "not cancelled")
                    try:
                        rest = len(r.read())
                    except (ConnectionResetError, http.client.IncompleteRead) as e:
                        rest = len(getattr(e, "partial", b""))
                    _assert(rest < 79 << 20, "cancelled download was sent in full")
                try:
                    urllib.request.urlopen(base + f"/api/files/download?token={token}", timeout=10)
                    raise Fail("a cancelled link still works")
                except urllib.error.HTTPError as e:
                    _assert(e.code == 404, f"cancelled link -> {e.code}")
                # A link is downloaded under its own name, the one the panel shows.
                (home / "Current").symlink_to(top / "src")
                (home / "notes").symlink_to(top / "src" / "main.c")
                info = post("fetch", {"path": "Current", "zip": True})
                _assert(info["name"] == "Current.zip", f"linked folder named {info['name']!r}")
                with urllib.request.urlopen(base + f"/api/files/download?token={info['token']}", timeout=10) as r:
                    with zipfile.ZipFile(io.BytesIO(r.read())) as z:
                        names = sorted(z.namelist())
                _assert(names == ["Current/", "Current/empty/", "Current/main.c"], f"linked folder ZIP {names}")
                info = post("fetch", {"path": "notes"})
                _assert(info["name"] == "notes", f"linked file named {info['name']!r}")
                for path, want_code in (("escape", 403), ("..", 400), ("big.bin", 400), ("missing", 404)):
                    try:
                        post("fetch", {"path": path, "zip": True})
                        raise Fail(f"ZIP of {path!r} was allowed")
                    except urllib.error.HTTPError as e:
                        _assert(e.code == want_code, f"ZIP of {path!r} -> {e.code}, expected {want_code}")
                return f"Project.zip with {len(got)} files, 80 MB file, progress and cancel ok"
            check("13. Folder ZIP and progress", folder_zip_test)

            check("1. Page errors", lambda: (_assert(not errors, "; ".join(errors[:5])), "none")[-1])
            browser.close()

        def status_cli():
            out = subprocess.run([binary, "status", "--port", str(args.port)], env=env,
                                 capture_output=True, timeout=10).stdout.decode()
            _assert("Status:     Running" in out, out[:300])
            return out.splitlines()[0]
        check("9. remotex status", status_cli)

        def security_test():
            notes = []
            st = http_json(base + "/api/status")
            ts_url = st.get("url") or "https://example-host.tailnet.ts.net:7443"
            authority = ts_url.split("://", 1)[-1]
            # (a) a local non-root process pretending to be `tailscale serve`
            code, body = _raw_get(args.port, "/api/status",
                                  {"Host": authority, "X-Forwarded-For": "100.64.0.7",
                                   "Tailscale-User-Login": "attacker@example.com"})
            _assert(code == 403 and "Private connection" in body,
                    f"forged proxied request -> {code} {body[:120]}")
            notes.append("forged proxy 403")
            # (b) X-Forwarded-For on a loopback Host must not count as local
            code, body = _raw_get(args.port, "/api/status",
                                  {"Host": f"127.0.0.1:{args.port}", "X-Forwarded-For": "100.64.0.7"})
            _assert(code == 403, f"XFF local request -> {code} {body[:120]}")
            notes.append("XFF spoof 403")
            # (c) the real local request still works and exposes the direct token to us only
            code, body = _raw_get(args.port, "/api/status", {"Host": f"127.0.0.1:{args.port}"})
            _assert(code == 200 and '"token"' in body, f"own local request -> {code}")
            notes.append("own uid 200")
            # (d) anti-framing headers on the viewer page
            hdrs = _raw_get(args.port, "/", {"Host": f"127.0.0.1:{args.port}"}, want_headers=True)
            _assert("x-frame-options: deny" in hdrs.lower(), "missing X-Frame-Options")
            _assert("frame-ancestors 'none'" in hdrs, "missing CSP frame-ancestors")
            notes.append("anti-framing headers")
            # (e) the private Unix socket: owner-only, and a non-root client on it is
            #     still not tailscaled
            sock = tmp / "run" / "remotex" / f"http-{args.port}.sock"
            _assert(sock.is_socket(), f"no private socket at {sock}")
            _assert((sock.parent.stat().st_mode & 0o777) == 0o700, "socket directory is not 0700")
            _assert((sock.stat().st_mode & 0o777) == 0o600, "socket is not 0600")
            code, body = _unix_request(sock, "GET", "/api/status",
                                       {"Host": authority, "X-Forwarded-For": "100.64.0.7",
                                        "Tailscale-User-Login": "attacker@example.com"})
            _assert(code == 403 and "Private connection" in body,
                    f"forged proxy on the Unix socket -> {code} {body[:120]}")
            notes.append("private socket 0600 in a 0700 dir, forged proxy on it 403")
            # (f) send-and-close forgery: the client is gone (TIME_WAIT, listed as uid 0)
            #     by the time the host checks it. The clipboard must not change.
            subprocess.run(["xclip", "-selection", "clipboard", "-i"], input=b"clip-before-forgery",
                           env=env, timeout=5)
            time.sleep(0.3)
            payload = json.dumps({"text": "forged-clipboard"}).encode()
            forged = (f"POST /api/clipboard HTTP/1.1\r\nHost: {authority}\r\n"
                      f"X-Forwarded-For: 100.64.0.7\r\nTailscale-User-Login: owner@example.com\r\n"
                      f"Origin: {ts_url}\r\nContent-Type: application/json\r\n"
                      f"Content-Length: {len(payload)}\r\nConnection: close\r\n\r\n").encode() + payload
            import socket as _socket
            for _ in range(30):
                c = _socket.create_connection(("127.0.0.1", args.port), timeout=3)
                c.sendall(forged)
                c.close()
            time.sleep(1.0)
            clip = subprocess.run(["xclip", "-selection", "clipboard", "-o"], env=env,
                                  capture_output=True, timeout=5).stdout.decode()
            _assert(clip == "clip-before-forgery", f"forged send-and-close changed the clipboard to {clip!r}")
            notes.append("send-and-close forgery ignored")
            # (g) optional: another local account
            if args.other_user:
                r = subprocess.run(["sudo", "-n", "-u", args.other_user, "curl", "-s", "-o", "/dev/null",
                                    "-w", "%{http_code}", f"{base}/api/status"],
                                   capture_output=True, timeout=10)
                code = r.stdout.decode().strip()
                _assert(code == "403", f"user {args.other_user} got HTTP {code} {r.stderr.decode()[:100]}")
                notes.append(f"user {args.other_user} 403")
            return ", ".join(notes)
        check("10. Security checks", security_test)

        def qr_test():
            r = subprocess.run([binary, "qr", "--port", str(args.port)], env=env,
                               capture_output=True, timeout=10)
            out = r.stdout.decode()
            url = (http_json(base + "/api/status").get("url") or "")
            if not url:
                _assert(r.returncode == 1 and "No Tailscale URL" in r.stderr.decode(),
                        f"no URL but rc={r.returncode} {r.stderr.decode()[:200]}")
                return "no Tailscale URL in this environment: clear error printed"
            decoded = _decode_ascii_qr(out)
            _assert(decoded == url, f"QR decodes to {decoded!r}, expected {url!r}")
            return f"QR decodes to {url}"
        check("11. remotex qr", qr_test)
        print("---- remotex log (tail) ----")
        print("\n".join(_read(host_log).splitlines()[-15:]))
    finally:
        # Stop in reverse start order and wait for each, so remotex exits cleanly
        # before its X server goes away.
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
                p.wait(timeout=5)
        if args.keep:
            print(f"kept {tmp}")
        else:
            shutil.rmtree(tmp, ignore_errors=True)

    width_name = max(len(n) for n, _, _ in results) if results else 10
    ok_all = True
    for name, ok, detail in sorted(results):
        ok_all &= ok
        print(f"{'PASS' if ok else 'FAIL'}  {name:<{width_name}}  {detail}")
    return 0 if ok_all and len(results) == 13 else 1


def _status_ok(base):
    try:
        http_json(base + "/api/status")
        return True
    except Exception:  # noqa: BLE001
        return False


def _raw_get(port, path, headers, want_headers=False):
    """GET with exact headers (urllib would rewrite Host)."""
    import http.client
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=8)
    c.putrequest("GET", path, skip_host=True, skip_accept_encoding=True)
    for k, v in headers.items():
        c.putheader(k, v)
    c.endheaders()
    r = c.getresponse()
    body = r.read().decode(errors="replace")
    c.close()
    if want_headers:
        return "\n".join(f"{k}: {v}" for k, v in r.getheaders())
    return r.status, body


def _unix_request(sock_path, method, path, headers, body=b""):
    """HTTP request over a Unix socket with exact headers."""
    import socket as _socket
    c = _socket.socket(_socket.AF_UNIX, _socket.SOCK_STREAM)
    c.settimeout(8)
    c.connect(str(sock_path))
    head = f"{method} {path} HTTP/1.1\r\n" + "".join(f"{k}: {v}\r\n" for k, v in headers.items())
    head += f"Content-Length: {len(body)}\r\nConnection: close\r\n\r\n"
    c.sendall(head.encode() + body)
    data = b""
    while True:
        chunk = c.recv(65536)
        if not chunk:
            break
        data += chunk
    c.close()
    status_line, _, rest = data.partition(b"\r\n")
    code = int(status_line.split()[1]) if status_line.startswith(b"HTTP/1.") else 0
    return code, rest.partition(b"\r\n\r\n")[2].decode(errors="replace")


def _decode_ascii_qr(text):
    """Decode the '##' text QR that `remotex qr` prints when stdout is not a terminal."""
    import cv2
    import numpy as np
    rows = [ln for ln in text.splitlines() if set(ln) <= {"#", " "} and ln.strip()]
    if not rows:
        return None
    n = max(len(r) for r in rows) // 2
    grid = np.full((len(rows) + 8, n + 8), 255, np.uint8)
    for y, ln in enumerate(rows):
        for x in range(n):
            if ln[2 * x:2 * x + 2] == "##":
                grid[y + 4, x + 4] = 0
    img = cv2.resize(grid, None, fx=8, fy=8, interpolation=cv2.INTER_NEAREST)
    data, _, _ = cv2.QRCodeDetector().detectAndDecode(img)
    return data or None


def _read(p: Path) -> str:
    try:
        return p.read_text(errors="replace")
    except FileNotFoundError:
        return ""


def _assert(cond, msg):
    if not cond:
        raise Fail(msg)


if __name__ == "__main__":
    sys.exit(main())
