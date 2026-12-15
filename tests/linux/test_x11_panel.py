#!/usr/bin/env python3
"""RemoteX X11 panel test, isolated on a private Xvfb display.

  1. `remotex panel --render-preview` renders a PNG headlessly
  2. The live panel maps a 32-bit window titled "RemoteX" with the right WM_CLASS
  3. A screenshot of the live panel shows its QR code, which decodes to the host URL
  4. Fuzz mode (thousands of synthetic clicks, scrolls, keys, resizes) exits cleanly
     against a port where no host runs, so it cannot open a LAN listener

Usage: python3 tests/linux/test_x11_panel.py --bin linux/build/remotex [--display :78]
"""

from __future__ import annotations

import argparse
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path


def read_xwd(path: Path):
    """Minimal XWD reader for 24/32-bit TrueColor ZPixmap dumps (what Xvfb gives)."""
    import numpy as np
    d = path.read_bytes()
    hdr = struct.unpack(">25I", d[:100])
    header_size, w, h = hdr[0], hdr[4], hdr[5]
    byte_order, bpp, bpl, ncolors = hdr[7], hdr[11], hdr[12], hdr[19]
    off = header_size + ncolors * 12
    _assert(bpp in (24, 32), f"unexpected xwd bpp {bpp}")
    bp = bpp // 8
    raw = np.frombuffer(d[off:off + bpl * h], np.uint8).reshape(h, bpl)[:, :w * bp].reshape(h, w, bp)
    # byte_order 0 = LSBFirst: bytes are B, G, R(, X)
    rgb = raw[:, :, [2, 1, 0]] if byte_order == 0 else raw[:, :, [bp - 3, bp - 2, bp - 1]]
    return rgb.copy()


def decode_qr(rgb):
    """Find the white QR badge (largest bright blob), enlarge it, and decode it."""
    import cv2
    import numpy as np
    gray = cv2.cvtColor(rgb, cv2.COLOR_RGB2GRAY)
    mask = cv2.morphologyEx((gray > 235).astype(np.uint8), cv2.MORPH_CLOSE, np.ones((9, 9), np.uint8))
    n, _, st, _ = cv2.connectedComponentsWithStats(mask)
    if n < 2:
        return None
    i = 1 + int(np.argmax(st[1:, cv2.CC_STAT_AREA]))
    x, y, w, h = (int(v) for v in st[i, :4])
    crop = gray[y:y + h, x:x + w]
    for scale in (4, 6, 8, 3, 2):
        im = cv2.resize(crop, None, fx=scale, fy=scale, interpolation=cv2.INTER_NEAREST)
        im = cv2.copyMakeBorder(im, 60, 60, 60, 60, cv2.BORDER_CONSTANT, value=255)
        data, _, _ = cv2.QRCodeDetector().detectAndDecode(im)
        if data:
            return data
    return None


def _assert(cond, msg):
    if not cond:
        raise AssertionError(msg)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    ap.add_argument("--display", default=":78")
    ap.add_argument("--port", type=int, default=17452)
    ap.add_argument("--fuzz-steps", type=int, default=3000)
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    if os.environ.get("DISPLAY") == args.display:
        print("refusing to run on the session display", file=sys.stderr)
        return 2

    binary = str(Path(args.bin).resolve())
    web_dir = Path(__file__).resolve().parents[2] / "web"
    tmp = Path(tempfile.mkdtemp(prefix="remotex-panel-"))
    home = tmp / "home"
    home.mkdir()
    (tmp / "run").mkdir(mode=0o700)
    env = {k: v for k, v in os.environ.items()
           if k not in ("WAYLAND_DISPLAY", "XAUTHORITY", "HYPRLAND_INSTANCE_SIGNATURE")}
    env.update(DISPLAY=args.display, HOME=str(home), XDG_CONFIG_HOME=str(tmp / "config"),
               XDG_STATE_HOME=str(tmp / "state"), XDG_RUNTIME_DIR=str(tmp / "run"),
               REMOTEX_PANEL_NO_PEER_PROBE="1")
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

    try:
        def preview():
            out = tmp / "preview.png"
            r = subprocess.run([binary, "panel", "--render-preview", str(out), "--scale", "1"],
                               env=env, capture_output=True, timeout=30)
            _assert(r.returncode == 0 and out.exists() and out.stat().st_size > 5000,
                    f"rc={r.returncode} {r.stderr.decode()[:200]}")
            return f"{out.stat().st_size} bytes"
        check("1. Render preview", preview)

        xvfb = spawn(["Xvfb", args.display, "-screen", "0", "1280x900x24", "-nolisten", "tcp"], "xvfb.log")
        sock = Path(f"/tmp/.X11-unix/X{args.display.lstrip(':')}")
        for _ in range(50):
            if sock.exists():
                break
            time.sleep(0.1)
        time.sleep(0.3)
        _assert(xvfb.poll() is None, "Xvfb died")

        spawn([binary, "up", "--no-serve", "--port", str(args.port), "--web-dir", str(web_dir)], "host.log")
        for _ in range(100):
            try:
                urllib.request.urlopen(f"http://127.0.0.1:{args.port}/api/status", timeout=1).read()
                break
            except Exception:  # noqa: BLE001
                time.sleep(0.15)

        panel = spawn([binary, "panel", "--port", str(args.port)], "panel.log")
        time.sleep(3.0)

        def window():
            _assert(panel.poll() is None, f"panel exited: {(tmp / 'panel.log').read_text()[-300:]}")
            tree = subprocess.run(["xwininfo", "-root", "-tree"], env=env, capture_output=True,
                                  timeout=5).stdout.decode()
            line = next((ln for ln in tree.splitlines() if '"RemoteX"' in ln), None)
            _assert(line, "no RemoteX window")
            wid = line.split()[0]
            info = subprocess.run(["xwininfo", "-id", wid], env=env, capture_output=True,
                                  timeout=5).stdout.decode()
            props = subprocess.run(["xprop", "-id", wid, "WM_CLASS"], env=env, capture_output=True,
                                   timeout=5).stdout.decode()
            depth = next((ln.split(":")[1].strip() for ln in info.splitlines() if "Depth:" in ln), "?")
            _assert('"RemoteX"' in props, f"WM_CLASS {props}")
            _assert("IsViewable" in info, "window not mapped")
            geo = [ln.strip() for ln in info.splitlines() if "-geometry" in ln]
            return f"window {wid} depth {depth} {geo[0] if geo else ''}"
        check("2. Panel window maps", window)

        def screenshot_qr():
            shot = tmp / "panel.xwd"
            with open(shot, "wb") as f:
                subprocess.run(["xwd", "-root", "-silent"], env=env, stdout=f, check=True, timeout=10)
            rgb = read_xwd(shot)
            try:
                from PIL import Image
                Image.fromarray(rgb).save(tmp / "panel.png")
            except Exception:  # noqa: BLE001
                pass
            url = urllib.request.urlopen(f"http://127.0.0.1:{args.port}/api/status", timeout=3).read()
            import json
            url = json.loads(url).get("url", "")
            data = decode_qr(rgb)
            _assert(data, "no QR code found in the panel screenshot")
            _assert(data == url, f"QR {data!r} != host URL {url!r}")
            return f"QR decodes to {data}"
        check("3. Panel QR code", screenshot_qr)

        panel.send_signal(signal.SIGTERM)
        try:
            panel.wait(timeout=5)
        except subprocess.TimeoutExpired:
            panel.kill()

        def fuzz():
            r = subprocess.run([binary, "panel", "--port", "17499", "--fuzz-seed", "7",
                                "--fuzz-steps", str(args.fuzz_steps)],
                               env=env, capture_output=True, timeout=180)
            out = (r.stdout + r.stderr).decode()
            _assert(r.returncode == 0, f"rc={r.returncode} {out[-400:]}")
            last = [ln for ln in out.splitlines() if "fuzz" in ln.lower()]
            return last[-1] if last else f"{args.fuzz_steps} steps, rc=0"
        check("4. Panel fuzz", fuzz)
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
        else:
            shutil.rmtree(tmp, ignore_errors=True)

    ok_all = True
    for name, ok, detail in results:
        ok_all &= ok
        print(f"{'PASS' if ok else 'FAIL'}  {name:<24}  {detail}")
    return 0 if ok_all and len(results) == 4 else 1


if __name__ == "__main__":
    sys.exit(main())
