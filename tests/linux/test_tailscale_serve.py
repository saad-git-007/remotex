#!/usr/bin/env python3
"""How `remotex up` keeps its `tailscale serve` link while Tailscale goes away and returns.

Uses a stand-in `tailscale` command, so the real Tailscale is never touched. Like tailscaled,
the stand-in lets one process at a time serve a port and refuses a second one.

  1. Tailscale is switched off and on again: the link is served once, with no error left
  2. `tailscale status` fails for a moment: the working link is left alone
  3. The `tailscale serve` process dies: it is started again

The host looks at Tailscale every 30 s, so the scenarios run side by side (about 45 s).

Usage: python3 tests/linux/test_tailscale_serve.py --bin linux/build/remotex
"""

from __future__ import annotations

import argparse
import concurrent.futures
import http.client
import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HTTPS_PORT = 17443
URL = f"https://test-host.example.ts.net:{HTTPS_PORT}"

FAKE_TAILSCALE = r'''#!/usr/bin/env python3
import fcntl, json, os, signal, sys
from pathlib import Path

root = Path(os.environ["FAKE_TAILSCALE_DIR"])
args = sys.argv[1:]
if args[:1] == ["status"]:
    mode = (root / "mode").read_text()
    if mode == "broken":
        sys.exit("failed to connect to local tailscaled")
    print(json.dumps({
        "BackendState": mode,
        "Self": {"HostName": "test-host", "DNSName": "test-host.example.ts.net.",
                 "UserID": 1, "TailscaleIPs": ["100.64.0.1"]},
        "User": {"1": {"LoginName": "owner@example.com"}},
    }))
elif args[:1] == ["serve"] and args[-1] == "off":
    sys.exit("error: failed to remove web serve: handler does not exist")
elif args[:1] == ["serve"]:
    with open(root / "attempts", "a") as log:
        log.write("serve\n")
    port = args[1].partition("=")[2]
    lock = open(root / "port.lock", "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        sys.exit("sending serve config: updating config: listener already exists for port " + port)
    (root / "serving").write_text(str(os.getpid()))
    print("Available within your tailnet:\nPress Ctrl+C to exit.", flush=True)
    signal.pause()
else:
    sys.exit("unexpected arguments: " + " ".join(args))
'''


def wait_until(fn, timeout, what):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = fn()
        if value:
            return value
        time.sleep(0.1)
    raise AssertionError(f"timed out after {timeout} s waiting for {what() if callable(what) else what}")


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def running(pid):
    try:
        return Path(f"/proc/{pid}/stat").read_text().rpartition(")")[2].split()[0] != "Z"
    except FileNotFoundError:
        return False


class UnixConnection(http.client.HTTPConnection):
    def __init__(self, path, port):
        super().__init__("127.0.0.1", port, timeout=5)
        self.path = path

    def connect(self):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(self.timeout)
        self.sock.connect(str(self.path))


class Host:
    def __init__(self, binary, tmp):
        self.tmp = tmp
        self.port = free_port()
        for name in ("home", "run", "bin"):
            (tmp / name).mkdir(mode=0o700)
        fake = tmp / "bin" / "tailscale"
        fake.write_text(FAKE_TAILSCALE)
        fake.chmod(0o755)
        self.mode("Running")
        env = {k: v for k, v in os.environ.items()
               if k not in ("DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "HYPRLAND_INSTANCE_SIGNATURE")}
        env.update(PATH=f"{tmp / 'bin'}:{env['PATH']}", FAKE_TAILSCALE_DIR=str(tmp), HOME=str(tmp / "home"),
                   XDG_CONFIG_HOME=str(tmp / "config"), XDG_STATE_HOME=str(tmp / "state"),
                   XDG_RUNTIME_DIR=str(tmp / "run"))
        web = Path(__file__).resolve().parents[2] / "web"
        with open(tmp / "host.log", "wb") as log:
            self.proc = subprocess.Popen(
                [binary, "up", "--port", str(self.port), "--https-port", str(HTTPS_PORT), "--web-dir", str(web)],
                env=env, stdout=log, stderr=subprocess.STDOUT, start_new_session=True)

    def mode(self, value):
        new = self.tmp / "mode.new"
        new.write_text(value)
        new.rename(self.tmp / "mode")

    def status(self):
        conn = UnixConnection(self.tmp / "run" / "remotex" / f"http-{self.port}.sock", self.port)
        try:
            conn.request("GET", "/api/status")
            return json.loads(conn.getresponse().read())
        except (OSError, http.client.HTTPException):
            return None
        finally:
            conn.close()

    def ready(self):
        s = self.status()
        return s and s["url"] == URL and s["networkError"] == ""

    def error(self):
        return (self.status() or {}).get("networkError", "")

    def serving(self):
        """The process serving the link, or 0."""
        try:
            pid = int((self.tmp / "serving").read_text() or 0)
        except FileNotFoundError:
            return 0
        return pid if pid and running(pid) else 0

    def attempts(self):
        return (self.tmp / "attempts").read_text().count("serve")

    def stop(self):
        self.proc.send_signal(signal.SIGTERM)
        try:
            self.proc.wait(15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            raise AssertionError("the host didn't stop within 15 s") from None


def off_and_on(host):
    first = host.serving()
    host.mode("Stopped")
    wait_until(lambda: "Stopped" in host.error(), 45, "the host to notice that Tailscale is off")
    wait_until(lambda: not running(first), 5, "the old link process to end")
    host.mode("Running")
    wait_until(host.ready, 15, lambda: f"the link to return (error: {host.error()!r})")
    attempts = host.attempts()
    time.sleep(9)  # two retry intervals
    assert host.serving() and host.ready(), f"the link didn't stay up: {host.error()!r}"
    assert (attempts, host.attempts()) == (2, 2), f"tailscale serve was started {host.attempts()} times, not 2"


def status_fails(host):
    first = host.serving()
    host.mode("broken")
    wait_until(lambda: "not running" in host.error(), 45, "the host to notice that the status check failed")
    host.mode("Running")
    wait_until(host.ready, 15, lambda: f"the error to clear (error: {host.error()!r})")
    assert host.serving() == first, "the working link was replaced"
    assert host.attempts() == 1, f"tailscale serve was started {host.attempts()} times, not once"


def serve_dies(host):
    first = host.serving()
    os.kill(first, signal.SIGKILL)
    wait_until(lambda: host.serving() not in (0, first) and host.ready(), 20, "a new link process")
    assert host.attempts() == 2, f"tailscale serve was started {host.attempts()} times, not twice"


def run(binary, scenario):
    with tempfile.TemporaryDirectory(prefix="rx-serve-") as tmp:
        host = Host(binary, Path(tmp))
        try:
            try:
                wait_until(lambda: host.ready() and host.serving(), 20, "the host to start")
                scenario(host)
                last = host.serving()
            finally:
                host.stop()
            assert not running(last), "the link process outlived the host"
        except AssertionError as e:
            log = (Path(tmp) / "host.log").read_text(errors="replace")[-1500:]
            return f"{e}\n--- host log\n{log}"
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    binary = str(Path(ap.parse_args().bin).resolve())
    scenarios = {
        "1. Tailscale switched off and on": off_and_on,
        "2. Status check fails for a moment": status_fails,
        "3. Link process dies": serve_dies,
    }
    with concurrent.futures.ThreadPoolExecutor(len(scenarios)) as pool:
        jobs = {name: pool.submit(run, binary, fn) for name, fn in scenarios.items()}
    failed = 0
    for name, job in jobs.items():
        problem = job.result()
        failed += problem is not None
        print(f"{'FAIL' if problem else 'PASS'}  {name}{': ' + problem if problem else ''}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
