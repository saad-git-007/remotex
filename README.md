<div align="center">

<img src="web/icon.svg" width="112" height="112" alt="RemoteX icon" />

# RemoteX

**Self-hosted, low-latency remote desktop for Linux Xorg desktops.**<br />
Open your desktop in any browser over your private Tailscale network, or scan a QR code to open it on your phone.

[![CI](https://github.com/saad-git-007/remotex/actions/workflows/ci.yml/badge.svg)](https://github.com/saad-git-007/remotex/actions/workflows/ci.yml)
[![License: AGPL-3.0](https://img.shields.io/badge/license-AGPL--3.0-blue)](LICENSE)
![Platform: Linux Xorg](https://img.shields.io/badge/platform-Linux%20·%20Xorg-informational)
[![Fork of TailRemote](https://img.shields.io/badge/fork%20of-TailRemote-6f42c1)](https://github.com/LewisOrton/tailremote)

</div>

---

RemoteX is a fork of **[TailRemote](https://github.com/LewisOrton/tailremote)** by
[Lewis Orton](https://lewiso.com/about). TailRemote is a remote desktop host in native
C, about half a megabyte in size. It streams hardware-encoded video to any web browser
over WebRTC, through your own Tailscale tailnet or LAN, with no relay server, no vendor
account and no viewer app to install.

TailRemote's Linux host only runs on Hyprland and other wlroots Wayland compositors.
RemoteX adds a **native Xorg backend**. It therefore runs on desktops TailRemote's Linux
host can't reach: Ubuntu and other distributions running GNOME, KDE Plasma or Xfce on
Xorg, plus headless servers that use the Xorg dummy driver. RemoteX also **tightens the
host's security model** (see [Security](#security)).

All the hard parts come from TailRemote: the TailRTC WebRTC engine, the hardware encoder
pipeline and the browser viewer. RemoteX would not exist without that work.

## Contents

- [How RemoteX differs from TailRemote](#how-remotex-differs-from-tailremote)
- [Features](#features)
- [Quick start](#quick-start)
- [Connecting](#connecting)
- [Configuration](#configuration)
- [Security](#security)
- [Performance](#performance)
- [How it works](#how-it-works)
- [Development](#development)
- [Status and limitations](#status-and-limitations)
- [Credits](#credits)
- [License](#license)

## How RemoteX differs from TailRemote

| | TailRemote (upstream) | RemoteX |
| :--- | :--- | :--- |
| **Linux desktops** | Hyprland / wlroots Wayland (Omarchy, Arch) | **Xorg**: GNOME, KDE Plasma, Xfce, headless dummy-driver screens. The upstream Wayland backend still builds. |
| **Screen capture** | Wayland screencopy | MIT-SHM capture driven by XDamage, RandR multi-monitor, XFixes cursor overlay |
| **Input** | Wayland virtual pointer / keyboard | XTEST (mouse, wheel, keyboard, modifier sync) |
| **Clipboard** | `wl-clipboard` | `xclip`. Desktop copies are pushed to the viewer as they happen (XFixes), so Ctrl+C on the PC reaches the phone. |
| **Phone keyboard on Linux hosts** | Text typed or pasted on a phone keyboard is dropped; only Backspace and Enter arrive | Typed, predicted and pasted text arrives as Unicode, including characters missing from the desktop's layout, with Caps Lock and held modifiers handled |
| **Phone special-keys bar (Linux hosts)** | Ctrl, Super, Alt, Shift, ^C, ^V | Ctrl, Ctrl+R, Ctrl+C, Ctrl+V, Ctrl+Shift+V (terminal paste) and Shift+← (extend selection) |
| **Host panel** | Wayland window | Native X11 window. Its QR code snaps to whole pixels so phones scan it reliably. |
| **Who can connect over Tailscale** | Any device on the tailnet | Only the Tailscale account that owns the host, plus an optional allowlist |
| **Proxy trust** | Any local process could pose as `tailscale serve` by setting `X-Forwarded-For` | Only connections owned by `tailscaled` (root) count as proxied |
| **Local trust** | Any local process or user account gets full control | Only processes running as the host's own user |
| **Firewall** | Arch package runs `ufw allow in on tailscale0` | Never touches the firewall |
| **Clickjacking** | No framing protection | `X-Frame-Options: DENY` and `frame-ancestors 'none'` |
| **Access-token randomness** | Falls back to a time-seeded generator if `/dev/urandom` fails | Kernel CSPRNG (`getrandom`) only, fails closed |
| **"Copy for AI" prompt** | Tells AI agents to fetch and follow a remote `SKILL.md` | Self-contained, no remote instructions |
| **Terminal QR code** | Not available | `remotex qr` prints the viewer URL as a scannable code |
| **GPU / codec choice** | First render node that works | `REMOTEX_VAAPI_DEVICE` and `REMOTEX_DISABLE_HEVC` |
| **Install** | System package (needs root) | Per-user installer: no sudo, no system files |
| **App icon** | TailRemote's icon | RemoteX's own icon, with Android adaptive and iPhone home-screen versions |
| **CI** | Some third-party actions unpinned | Every action pinned to a commit SHA; Xorg and Wayland builds both tested |
| **Platforms maintained** | macOS, Windows, Linux | Linux. The upstream macOS and Windows sources are kept unchanged but not maintained here. |

Every behaviour change in the source is marked with a `RemoteX:` comment.

## Features

From TailRemote:

- **No viewer app.** The viewer is a web app: open a link in Chrome, Edge, Firefox or Safari
  on a desktop, tablet or phone. On Android it installs to the home screen.
- **Hardware video.** H.264 and HEVC through VA-API (Intel, AMD) or NVENC (NVIDIA), up to
  the display's refresh rate, with adaptive bitrate.
- **Peer-to-peer WebRTC.** TailRTC is a small pure-C WebRTC stack with DTLS-SRTP
  encryption. Media goes straight between the two devices, with no relay.
- **Two network modes.** *Tailscale* mode uses `tailscale serve` HTTPS on the tailnet.
  *Direct Network* mode works on a LAN or any VPN, with a token.
- **Desktop and touch input.** The mobile UI has a local cursor, touch gestures and a
  special-keys bar.
- **Clipboard sync and file transfer** in both directions. Uploaded files go to `~/Downloads`.
- **Multi-monitor.** You pick the screen to show from the viewer.

Added by RemoteX:

- The Xorg capture, input, clipboard and panel backend.
- Phone typing and paste on the Linux host, desktop-to-phone copy, and a key bar with
  Ctrl+R, Ctrl+C, Ctrl+V, Ctrl+Shift+V and Shift+←.
- `remotex qr` prints a QR code in the terminal.
- Owner-only Tailscale access and the other [security](#security) changes.
- A per-user systemd service and installer.
- Isolated end-to-end tests that run on a private Xvfb display.

## Quick start

Tested on Ubuntu 24.04 with GNOME on Xorg. Other Xorg desktops with the same libraries
should work.

**1. Prerequisites**

- [Tailscale](https://tailscale.com/download) installed and signed in on the host.
- HTTPS certificates turned on in the Tailscale admin console, under DNS → HTTPS
  Certificates.
- Your user set as Tailscale operator, so RemoteX can run `tailscale serve` without sudo:
  `sudo tailscale set --operator=$USER`.
- A VA-API driver for your GPU (`intel-media-va-driver` or `mesa-va-drivers`) or the
  NVIDIA driver.

**2. Build**

```bash
sudo apt install build-essential cmake ninja-build pkg-config libssl-dev libpipewire-0.3-dev \
  libx11-dev libxext-dev libxtst-dev libxfixes-dev libxdamage-dev libxrandr-dev \
  libwayland-dev libwayland-bin wayland-protocols xclip

git clone https://github.com/saad-git-007/remotex.git
cd remotex
cmake -S linux -B linux/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build linux/build
```

**3. Install and start**

```bash
linux/packaging/install-user.sh --enable
remotex status
```

The installer only writes to your home directory:

- the binary goes to `~/.local/bin/remotex`;
- the web viewer goes to `~/.local/share/remotex/web`;
- a menu entry and the `remotex-host.service` user service are added. The service starts
  with your graphical session.

The host listens on `127.0.0.1:7442` only. It publishes the viewer to your tailnet with
`tailscale serve` on port 7443.

To uninstall, run `linux/packaging/install-user.sh --uninstall`, then
`tailscale serve --https=7443 off`.

## Connecting

1. On the viewing device (a laptop, phone or tablet), install Tailscale and sign in with
   **the same Tailscale account that owns the host**.
2. Open `https://<host>.<tailnet>.ts.net:7443`. To find the address:
   - run `remotex status` on the host;
   - run `remotex qr` to show a QR code in the terminal;
   - or open the panel (**RemoteX** in the app menu, or `remotex panel`) and scan its QR code.
3. On Android, use Chrome's menu and pick **Add to Home screen**. The viewer then opens full
   screen like an app.

**Direct Network (LAN / VPN).** Turn it on from the panel's *LAN / VPN* tab, then share
the address with `remotex qr --direct`. This mode is plain HTTP protected by a token, so
use it only on networks you trust.

## Configuration

Settings go in `~/.config/remotex/env`, one `KEY=value` per line. Apply changes with
`systemctl --user restart remotex-host.service`.

| Variable | Purpose |
| :--- | :--- |
| `REMOTEX_ALLOWED_LOGINS` | Extra Tailscale logins allowed to connect, comma-separated. The host owner is always allowed. |
| `REMOTEX_VAAPI_DEVICE` | Pin the encoder to one GPU, e.g. `/dev/dri/renderD129` or `129`. |
| `REMOTEX_DISABLE_HEVC=1` | Offer H.264 only, e.g. when the only HEVC-capable GPU is slow. |

| Command | Description |
| :--- | :--- |
| `remotex up [--port N] [--https-port N] [--direct] [--no-serve]` | Run the host in the foreground |
| `remotex status` | Host, Tailscale, display and encoder status |
| `remotex qr [--direct]` | Print the viewer URL and a QR code |
| `remotex panel` | Open the host panel (URL, QR code, devices, LAN mode) |

## Security

RemoteX keeps TailRemote's design: end-to-end encrypted WebRTC (DTLS-SRTP) over
Tailscale's WireGuard network, the TLS certificate from `tailscale serve`, and DTLS
fingerprints bound to the signalling channel. It changes these things:

- **Owner-only access.** In Tailscale mode, `tailscale serve` adds a
  `Tailscale-User-Login` header to each request with the caller's verified identity.
  RemoteX accepts only the account that owns the host and any accounts in
  `REMOTEX_ALLOWED_LOGINS`. Tagged devices and shared-in users from other accounts are
  refused. Upstream accepted any device on the tailnet.
- **The proxy can't be faked.** A request counts as coming from `tailscale serve` only if
  the loopback socket belongs to root (`tailscaled`). RemoteX checks this when it accepts
  the connection. Upstream trusted `X-Forwarded-For` from any local process.
- **Local trust is per user.** The panel and CLI talk to the host on `127.0.0.1`, and
  only processes running as the same user are treated as local. Other accounts on the
  machine get no access, and can't read the Direct Network token either.
- **Hardening:**
  - anti-framing headers on the viewer;
  - tokens from the kernel CSPRNG only;
  - no remote instructions in the troubleshooting prompt;
  - no firewall changes;
  - all CI actions pinned to commit SHAs.

The isolated end-to-end test checks each of these.

Remote control is powerful. Allow only accounts you trust, and turn on Direct Network
only on trusted networks. To report a security problem, open a private
[security advisory](https://github.com/saad-git-007/remotex/security/advisories/new).
Report problems in upstream TailRemote code to
[TailRemote](https://github.com/LewisOrton/tailremote/security).

## Performance

Measured on an Intel NUC8i7HVK (Core i7-8809G) with a 1920×1080 Xorg screen showing
full-screen 60 fps video, which is the worst case:

| Encoder | Stream | Delivered fps | Host CPU | Bitrate |
| :--- | :--- | ---: | ---: | ---: |
| VA-API H.264, Intel HD 630 | 1920×1080 | 57 | ~54 % of one core | 12.7 Mbps |
| VA-API H.264, AMD Radeon RX Vega M | 1920×1080 | 4 | ~37 % of one core | 0.8 Mbps |

On this hardware the AMD GPU is far slower and is the only one that can encode HEVC.
That is why `REMOTEX_VAAPI_DEVICE` and `REMOTEX_DISABLE_HEVC` exist. On a normal,
mostly still desktop, bandwidth drops to a few hundred kbps because frames are only
captured when XDamage reports a change.

## How it works

```mermaid
flowchart LR
    subgraph Host["Linux host (Xorg)"]
        X["X server<br/>XDamage + MIT-SHM capture<br/>XTEST input · xclip"] --> C["remotex<br/>capture → VA-API / NVENC encode"]
        C --> R["TailRTC<br/>WebRTC · DTLS-SRTP"]
        H["HTTP API + viewer<br/>127.0.0.1:7442"]
    end
    TS["tailscaled<br/>tailscale serve :7443<br/>identity headers"] -->|"owner-only"| H
    B["Browser viewer<br/>desktop · Android · iPad"] -->|"HTTPS signalling"| TS
    R <-->|"P2P media over WireGuard"| B
```

| Area | Files |
| :--- | :--- |
| Xorg backend | `linux/src/x11/`, `linux/src/capture/tr_capture_x11.c`, `linux/src/tr_input_x11.c`, `linux/src/tr_clipboard_x11.c`, `linux/src/panel/tr_panel_x11.c` |
| HTTP host and access control | `linux/src/host/`, `linux/src/tailhttp/` |
| Encoders | `linux/src/encoder/` |
| WebRTC engine (upstream) | `tailrtc/` |
| Browser viewer (upstream, rebranded) | `web/` |
| Packaging | `linux/packaging/` (`install-user.sh`, `remotex-host.service`, `remotex.desktop`) |

## Development

```bash
# Xorg build (default) and the upstream Wayland build
cmake -S linux -B linux/build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build linux/build
cmake -S linux -B build-wayland -G Ninja -DREMOTEX_BACKEND=wayland && cmake --build build-wayland

# Unit tests
ctest --test-dir linux/build --output-on-failure

# End-to-end tests on a private Xvfb display; the real desktop is never touched
python3 tests/linux/test_x11_e2e.py   --bin linux/build/remotex   # 11 checks
python3 tests/linux/test_x11_panel.py --bin linux/build/remotex   # panel, QR, 3,000-step fuzz
python3 tests/linux/test_x11_mobile.py --bin linux/build/remotex  # Android Chrome emulation, 11 checks

# Upstream web viewer tests (Node 22; set CHROME=/path/to/chrome if it is not found)
node --test tests/*.test.mjs && python3 tests/web_smoke.py
```

The end-to-end test starts a throwaway Xvfb display and HOME, runs the host, and connects
headless Chromium as the viewer. It then checks:

- video, live screen updates, mouse position and buttons, the wheel and the keyboard
  (verified with `xev`);
- clipboard sync in both directions, file upload and the CLI;
- the security guarantees above;
- that the `remotex qr` output decodes back to the viewer URL.

The phone test emulates Chrome on Android (touch, mobile viewport, IME input) against a
Tk text box on its own Xvfb display. It checks soft-keyboard typing with non-US
characters, predictive-text commits, pasted multi-line text, the key bar, copy to and
paste from the phone clipboard, sticky Ctrl, Caps Lock, and that the keyboard map is
back to its original state after the host exits.

It needs `Xvfb`, `xev`, `xclock`, `xclip`, Playwright with Chromium, and OpenCV. A real
VA-API or NVENC GPU is also required, which is why CI runs the build and unit tests only.

## Status and limitations

- Tested on Ubuntu 24.04 (GNOME on Xorg) with Intel and AMD VA-API. NVENC and other
  desktops have not been tested.
- System audio (PipeWire) and Wake-on-LAN come from upstream. They have not yet been
  checked on Xorg.
- There is no virtual display creation on Xorg. Use a real screen or the Xorg dummy driver.
- RemoteX can't take control of a GNOME **Wayland** session. Use an Xorg session, or
  upstream TailRemote on wlroots compositors.
- Dropping files onto the remote desktop saves them to `~/Downloads`. On Hyprland,
  upstream drops them onto the window under the cursor.

## Credits

- **[TailRemote](https://github.com/LewisOrton/tailremote)** by
  [Lewis Orton](https://lewiso.com/about) is the foundation of this project. It
  provides the TailRTC WebRTC engine, the encoders, the browser viewer, the HTTP host,
  the panel and the overall design. If RemoteX is useful to you, please star TailRemote
  and consider [supporting its author](https://buymeacoffee.com/lewisorton).
- Third-party components are listed in [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
- Upstream's own documentation is kept under [`docs/`](docs/). `docs/i18n/` holds
  TailRemote's translated READMEs, and `docs/upstream/` its agent guide. They describe
  TailRemote, not RemoteX.

## License

RemoteX is free software under the **GNU Affero General Public License v3.0**
([LICENSE](LICENSE)). It is a modified version of TailRemote, which uses the same
license. See [NOTICE](NOTICE) for the modification notice.

The AGPL requires that anyone who uses a modified version over a network can get its
source code. If other people connect to your RemoteX host, make your source available
to them, for example by keeping this repository public or giving them access, and by
pointing the viewer's source link (`web/index.html`, `.connectionSource`) at it.
