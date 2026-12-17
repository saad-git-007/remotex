# Changelog

## RemoteX 2.1.0-rx12 (2026-12-16)

### Fixed
- The display menu said "All 4 displays are in use" with only one display when the computer
  can't make extra displays, for example because openbox isn't installed. It now says what
  to install. The message about four displays shows only when there are four.

## RemoteX 2.1.0-rx11 (2026-12-16)

### Fixed
- **Snap apps open on extra displays.** Firefox and Chromium installed as snaps (as on
  Ubuntu) didn't open on an extra display: nothing appeared. A snap app only starts in a
  systemd scope of its own, which `snap run` asks for over the session bus, and an extra
  display's apps have a bus of their own without systemd on it. RemoteX now makes the
  scope first (`systemd-run --user --scope`), and the app still uses the display's bus
  and its own browser profile for that display. Other apps start as before.

## RemoteX 2.1.0-rx10 (2026-12-16)

### Added
- **Windows** in the toolbar, on Xorg hosts: the open windows of the remote desktop, with
  where each one is. Pick one and put it in a quarter, the left or right half, or full
  screen. **Tile** puts the most recent windows side by side: two as halves, three as a
  half and two quarters, four in quarters. **Undo** puts back what moved last.
  - The top bar and the dock stay free.
  - Terminals are sized in whole characters without spilling into the next quarter.
  - A window that can't be made that small is placed as close as it allows, and the
    panel says so.
  - Only windows move: displays and their resolution are never changed.
- **More displays**, on Xorg hosts: up to four in all, the desktop and up to three extra
  displays. Each extra display is a separate desktop of its own, the size of the
  desktop's screen, that RemoteX starts and stops (Xvfb with openbox).
  - Add one from the display menu, or from the empty cell of the grid. **All displays**
    shows them together: two side by side, three or four in a 2×2 grid. Every display is
    live: click in one to work in it. Typing goes to the one clicked last, outlined in
    blue. The button on a display's name shows it on its own, and the button there goes
    back to all of them.
  - **Apps** on an extra display's name opens the Windows panel there, with the installed
    apps to open on it. On the grid, the Windows panel has a display picker.
  - Text copied on any display can be pasted on all of them, and text pasted from the
    viewer reaches whichever display it goes to.
  - Removing a display asks first, then closes its apps.
  - Each extra display lets in only this user, never over TCP, and has its own session
    bus with app services only and its own settings over the desktop's. Windows can't be
    dragged between displays, a browser needs a separate profile on each display, and
    extra displays have no GPU acceleration.
  - The desktop's screen, its resolution, the Xorg configuration and the login manager
    are never changed. Extra displays keep running when the host restarts; if one stops,
    the host keeps running and drops it.

### Changed
- On phones narrower than 360 px, the toolbar uses a little more of the screen width so
  that its buttons stay at least 28 px wide.

## RemoteX 2.1.0-rx9 (2026-12-16)

### Added
- **Full screen** on phones and tablets: the toolbar button that computers already had.
  Browsers that don't allow it, such as Safari on an iPhone, don't show it.
- **Settings** in the toolbar on phones and tablets, with **Mouse size**: the mouse
  buttons and scroll wheel can be made smaller or bigger, from 25% to 200% of their normal
  size, with a slider or − and +, and are reset with one tap. The dock changes as you
  go, and the size is kept on the device. A size too big for the screen is shown as big
  as fits, and Settings says so; when the dock is too wide to have the keyboard button
  beside it, the button moves above it.

### Changed
- On phones and tablets the toolbar runs almost the whole width of the screen and is a
  little taller, with bigger icons.

## RemoteX 2.1.0-rx8 (2026-12-15)

### Fixed
- After Tailscale was switched off and on again, `remotex status` kept reporting "listener
  already exists for port 7443" and the host retried every few seconds until it was
  restarted. The host now stops its own `tailscale serve` process while Tailscale is off and
  starts a new one when Tailscale is back. A status check that fails for a moment no longer
  causes this either: the working link is left alone.
- A folder ZIP could finish as if nothing was wrong when the disk or a network folder
  (NFS, sshfs) failed part-way through listing a folder: the files after the failure were
  missing from it. The download now fails, so the browser doesn't keep an incomplete ZIP.
  A file that is deleted while the ZIP is made is still just left out.
- Cancelling a download now makes its link stop working straight away in every case, as
  SECURITY.md says. Before, the links of downloads up to 64 MB and of folders that hadn't
  started yet kept working until they expired, 30 minutes later.
- A download the browser paused near its end, for more than 30 seconds, was reset and
  failed although the host had sent all of it. It now arrives once the browser carries
  on.
- A link to a folder was downloaded under the name of the folder it leads to: ticking
  `Current`, a link to `Projects/2026`, saved `2026.zip` while the transfers list said
  `Current.zip`. Links to folders and files now keep their own name.

## RemoteX 2.1.0-rx7 (2026-12-15)

### Added
- Folder downloads. Tick a folder in the **Files** panel and press **Download ZIP**: the
  host packs it while it downloads, so nothing is written to its disk and the download
  starts straight away. Files and folders can be ticked together. Hidden files are
  included; links to other folders, links out of the home folder and unreadable items are
  left out and counted. Folders of up to 200,000 items, files over 4 GiB and names in any
  language work. If something goes wrong part-way the browser reports a failed download
  instead of keeping half a file. This adds zlib as a dependency.
- A progress bar for every download and upload, with the percentage, the size so far and
  in total, the speed and the time left. Downloads can be cancelled, as uploads could.
  Files and folders up to 64 MB are counted as they arrive; for bigger ones, which the
  browser downloads itself, the host reports what has been received. Transfers started
  from the Files panel always show their bar; before, a small upload only showed a note
  once it had finished. With reduced motion turned on, the bar doesn't animate.

### Changed
- In the Files panel, every row has a tick box. Clicking a folder's name still opens it;
  on a keyboard, Enter opens a folder and Space ticks it.

## RemoteX 2.1.0-rx6 (2026-12-15)

### Added
- File manager in the viewer. A **Files** button in the toolbar opens a panel that
  browses the host's home folder:
  - upload files, or whole folders on a computer, into the folder shown, from a phone
    too;
  - drop files and folders on the panel;
  - select files and download them to the viewing device.

  Paths are resolved on the host and must stay inside the home folder: `..`, absolute
  paths and links that lead out of it are refused. Uploads reuse the drag-and-drop
  upload, so a file never overwrites another. Each download gets a random link that
  expires after 30 minutes. `REMOTEX_DISABLE_FILE_BROWSER=1` turns it off. New C unit
  tests cover the path checks, and a new end-to-end check (12) lists, downloads,
  uploads and tries the refused paths in a real browser.

### Fixed
- Cmd on a Mac did the wrong thing on a Linux desktop. The viewer sent Cmd as the Super
  key, so Cmd+C and Cmd+V didn't copy or paste, Cmd+V opened GNOME's notification list
  and Cmd on its own opened the Activities overview. When the viewer runs on a Mac, or on
  an iPad with a keyboard, and the host isn't a Mac, Cmd is now sent as Ctrl: Cmd+C,
  Cmd+V, Cmd+Z, Cmd+A and Cmd+click work as they do on the Mac. Holding Control and Cmd
  together counts as one Ctrl. Other keyboards keep the Super key. New unit tests cover
  the mapping.

## RemoteX 2.1.0-rx5 (2026-12-15)

### Fixed
- Blurry picture in Chrome on Linux. Chrome there offers H.264 Main but not High, at
  level 3.1, and the viewer raised the level only for High and Constrained Baseline. The
  host prefers Main to Constrained Baseline, so it took Main at level 3.1 and streamed a
  1920×1080 screen at 896×504, which the viewer then stretched. The viewer now raises
  every offered profile the decoder can handle, and Chrome gets the full resolution.
  Firefox and the phones were not affected. The end-to-end test now requires the stream
  to match the screen size, and new unit tests cover the offer.

## RemoteX 2.1.0-rx4 (2026-12-15)

### Changed
- Bigger phone mouse controls. When they fit in the empty band below the picture, as on a
  portrait phone showing a wide desktop, the left and right buttons, the scroll wheel and
  the keyboard button are about 40% larger, and the keyboard icon goes from 20 to 28 px.
  The mouse and the keyboard button are centred together so they still fit a 320 px wide
  screen. Where the controls sit over the picture (landscape, a tablet in landscape, or
  after "Match my screen") they keep the old size.
- On phones, the file-transfer list and the stats overlay now sit above the mouse
  controls instead of under them.

### Fixed
- No video when built against OpenSSL 3.0.2 (Ubuntu 22.04): the viewer connected but
  stayed black, and mouse and keyboard input stopped with it. TailRTC re-armed its SRTP
  HMAC context with `EVP_MAC_init(ctx, NULL, 0, NULL)`, which gives wrong tags on that
  OpenSSL, so the browser dropped every RTP packet after the first. Each tag is now
  computed on a copy of the keyed context. CI runs the TailRTC OpenSSL tests on
  Ubuntu 22.04 too.
- Distorted video (smearing, ghosting, doubled text that grows until the next keyframe)
  on Intel GPUs where the HuC firmware isn't loaded, e.g. Tiger Lake Iris Xe on Ubuntu
  22.04. The driver then offers HEVC only on its low-power entrypoint in constant-QP
  mode, and those P-frames decode wrongly. On Intel's iHD driver, RemoteX no longer uses
  that mode for HEVC. It uses the GPU's regular encoder if it has one; otherwise viewers
  get H.264, which that path encodes correctly. Other drivers are unaffected.
  `REMOTEX_FORCE_HEVC=1` restores the old behaviour.

## RemoteX 2.1.0-rx3 (2026-12-15)

### Security
- Another local account could pass as the owner by opening the host's own
  `https://….ts.net:7443` address on the host itself: `tailscale serve` labels such a
  request with the owner's login. Requests from the node's own tailnet address are now
  refused; use the panel on the host itself.
- Another local account could forge a proxied request by sending it and closing the
  connection at once: a closed client socket is listed in `/proc/net/tcp` as TIME_WAIT
  with uid 0, which passed the "is this tailscaled?" check. Only ESTABLISHED sockets
  count now. A unit test (`test_tailhttp_peer`) reproduces the old behaviour.
- `tailscale serve` now runs in the foreground as a child of the host, so its mapping
  exists only while the host runs. It no longer persists across crashes or reboots,
  when another local account could bind port 7442 and receive the owner's traffic. A
  background mapping left by an older version is replaced.
- The panel and CLI talk to the host over a private Unix socket in
  `$XDG_RUNTIME_DIR/remotex/` (0600, in a 0700 directory), and check that the host at the
  other end runs as the same user, so nobody else can feed them a fake address or QR code.
- File transfer tokens came from a clock-seeded generator when `/dev/urandom` failed.
  They now come from the kernel CSPRNG (`getrandom`) only, and fail closed.

### Added
- A Debian package, `remotex_amd64.deb`, for Ubuntu 24.04+ and Debian 13+. It is built
  with Debian's hardening flags and has no install scripts. Build it with
  `linux/packaging/deb/build-deb.sh`.
- A release workflow that builds, checks and publishes the package with SHA256SUMS and a
  signed build-provenance attestation.
- `SKILL.md`: a step-by-step install guide for AI coding assistants, and a copy-paste
  prompt in the README.

### Changed
- Phone key bar on Linux hosts: the sticky Shift key is replaced by a Ctrl+R key.
- New RemoteX icon in place of TailRemote's: a computer monitor on a dark red tile,
  whose screen shows an X made of two chevrons (this device and the remote desktop).
  The web manifest now lists 192 and 512 px icons and a separate full-bleed Android
  adaptive icon; the iPhone home-screen icon is full-bleed. `scripts/render-icons.py`
  renders the PNGs from the SVG sources.
- The viewer's source link and `remotex --help` point to the RemoteX repository, as
  AGPL-3.0 section 13 requires for a modified version.

### Removed
- Upstream's Arch / Omarchy packaging (`PKGBUILD`, the Waybar module and the old
  `tailremote` unit and desktop files). The Arch package's install script opened the
  firewall (`ufw allow in on tailscale0`).

## RemoteX 2.1.0-rx2 (2026-12-14)

### Fixed
- Typing and pasting from a phone keyboard (Android Chrome) did nothing on the Linux
  host; only Backspace and Enter arrived. The host now types the viewer's text messages
  through XTEST: Unicode, IME commits and pasted text, with characters missing from the
  desktop layout typed through a temporarily borrowed keycode that is restored after.
  Held modifiers are lifted while typing and Caps Lock is cleared and restored, so the
  text arrives exactly as written.
- Ctrl+C on the desktop never reached the phone: the Linux host now watches the
  CLIPBOARD selection (XFixes) and pushes changes to connected viewers, like the
  Windows and macOS hosts.

### Changed
- Phone special-keys bar on Linux hosts: Super and Alt removed; Ctrl+C, Ctrl+V,
  Ctrl+Shift+V (syncs the phone clipboard first) and Shift+← added. Labels size to fit
  on 360 px screens.

### Added
- `tests/linux/test_x11_mobile.py`: an Android Chrome emulation test (10 checks).

## RemoteX 2.1.0-rx1 (2026-12-14)

First RemoteX release, based on TailRemote v2.1.0.

### Added
- Native Xorg backend for the Linux host:
  - MIT-SHM capture driven by XDamage, with RandR multi-monitor and the XFixes cursor;
  - XTEST input;
  - `xclip` clipboard sync;
  - an X11 host panel with a pixel-snapped QR code;
  - idle inhibit through `gnome-session-inhibit`.
- `remotex qr [--direct]` prints the viewer URL as a QR code in the terminal.
- `REMOTEX_ALLOWED_LOGINS`, `REMOTEX_VAAPI_DEVICE` and `REMOTEX_DISABLE_HEVC` settings.
- A per-user installer (`linux/packaging/install-user.sh`) and the `remotex-host.service`
  user service.
- Isolated end-to-end and panel tests that run on Xvfb (`tests/linux/test_x11_*.py`).

### Security
- Tailscale mode accepts only the host owner's account, plus any allowlisted accounts.
- Proxied requests must come from `tailscaled`, and local trust is limited to the
  host's own user.
- Anti-framing headers on the viewer.
- Access tokens come from the CSPRNG only.
- The troubleshooting prompt no longer tells AI agents to follow a remote `SKILL.md`.
- No firewall changes.
- CI actions are pinned to commit SHAs.

### Changed
- Renamed from TailRemote to RemoteX. Settings now live in `~/.config/remotex`.
- The upstream release, Windows build and auto-close-PR workflows are replaced by one
  CI workflow, which covers the Xorg build, the Wayland build, the web viewer and TailRTC.

---

The entries below are upstream TailRemote's changelog.

All notable changes to TailRemote are documented in this file.
Each release section is the single source of truth for GitHub Release notes (extracted via `python3 scripts/extract-changelog.py <version>`).

## v2.1.0 (2026-12-15)

### Highlights
- **Faster trans-Pacific WAN and Wi-Fi frame pacing**: Aligned Windows and macOS capture cadence with RTT-adaptive playout delay, PeakConstrainedVBR, and congestion pacing for smoother 60 fps browser streaming with zero freezes.
- **Windows Ctrl+Alt+Del (SAS) support**: Added a Ctrl+Alt+Del button in the viewer toolbar backed by the Windows Remote Unlock service (#24, #51).
- **Native file drag-and-drop and Linux Direct Network persistence**: Improved macOS/Windows drop-target handling and native drag injection, plus Linux Direct Network persistence, Wake-on-LAN relay, and XDG Omarchy theme support.
- **Linux system OpenSSL 3 and leaner binaries**: Switched Linux `tailrtc` builds to system OpenSSL 3 with leaner macOS, Windows, and Arch Linux packages.
- **Signed installer sizes**: macOS `.dmg` `540 KB` (`522 KB` `.tar.xz` OTA), Windows `setup.exe` `512 KB`, Arch Linux `.pkg.tar.zst` `258 KB`.

### Fixes
- **macOS self-updater bundle validation**: Resolve symlinks via `realpath` and verify bundle ID and app structure before replacing the installed app (#27), and fix menu bar update click handling (#19).
- **Linux Xwayland startup crash**: Added XKB lock indicator definitions to the Linux virtual keyboard keymap so `fcitx5` and Xwayland no longer crash on host startup (#30).
- **Windows lock screen and display switching**: Respawn the Windows capture thread on secure desktop switches (#33), preserve virtual display refresh rate across mode changes, and keep WebRTC sessions connected during display mode switches (#42).
- **Direct Network adapter ranking**: Prioritize physical LAN interfaces over virtual/host-only adapters on Windows and exclude `198.18.0.0/15` on macOS (#38).
- **Notch-aware Match Screen and display mode sync**: Use usable fullscreen viewport dimensions on notched MacBooks (#40) and prevent stale status refreshes from overwriting applied display modes.
- **Input and wake reliability**: Forward mouse Back/Forward side buttons instead of triggering browser navigation (#25), preserve physical key forwarding with active CJK IMEs (#26), and recover macOS capture cleanly after sleep/wake.
- **Release pipeline hardening**: Pin build tool and action versions and restrict release asset overwrites to drafts (#56).

## v2.0.0 (2026-12-12)

### Highlights
- **Native Linux / Omarchy (Arch Linux & Hyprland) host**: Pure-C11 host packaged as a `~293 KB` Arch `.pkg.tar.zst` with a native Wayland control panel, hardware VA-API (AMD & Intel) and NVENC H.264/HEVC encoding, PipeWire Opus stereo audio, virtual displays, Wayland drag-and-drop and clipboard sync, automatic DPMS display wake and sleep inhibit, Wake-on-LAN (`/api/wake`), and automatic `ufw` `tailscale0` rule setup on package install.
- **Cross-platform file drag-and-drop & clipboard polish**: Seamless file drag-and-drop, file-manager drop targeting, and clipboard sync across macOS, Windows, and Linux.
- **Streaming, TailHTTP & visual polish**: Streaming and latency improvements, TailHTTP static file and bundled web asset optimizations, automatic system and browser language detection across all 9 locales, updated 3D app icons, and mobile touch viewer refinements (one-handed mouse dock hold-and-slide drag, responsive dock scaling, grouped arrow keys, **Maxxing** and **Data Saver** stream modes, and compact WebRTC stats in **Copy for AI** diagnostics).
- **Reliability & updates**: Windows GPU-less VM software capture and H.264 fallback, more reliable automatic Windows Firewall setup across all network profiles, independent per-platform update version tracking, and improved Hub window stability across platforms.

## v1.2.2 (2026-12-10)

### Fixes
- **macOS launch crash fix**: Fixed an Objective-C runtime crash (`SIGABRT`) that could occur when opening or resizing the TailRemote Hub window in `v1.2.1`. Windows binaries are unchanged from the signed `v1.2.1` release.

## v1.2.1 (2026-12-10)

### Highlights
- **Both installers back under 500 KB**: Trimmed binary and packaging overhead across both platforms and added a strict `< 500 KB` CI size gate on every release.
- **Windows hardware encoder sharpness & bitrate control**: Improved NVIDIA NVENC, Intel Quick Sync, and AMD AMF rate control and post-scroll text refinement across 1080p, 1440p, and 4K.
- **High-RTT weak-network recovery**: Improved TailRTC congestion recovery, NACK/RTX pacing, and static-frame refinement on 150-240 ms links.

### Fixes
- **macOS Spaces & Mission Control shortcuts (#14)**: Preserved native CoreGraphics arrow and function key classification flags so `Ctrl+Arrow` switches Spaces and triggers Mission Control reliably from remote browsers.
- **Windows hybrid-GPU Remote Unlock Lock Screen (#16)**: Hardened secure desktop capture with cross-adapter DXGI output fallback and a safe secure-desktop fallback path on hybrid-GPU laptops running in SYSTEM service mode.

## v1.2.0 (2026-12-10)

### Highlights
- **Razor-sharp 1440p60 / 4K60 text clarity & weak-network recovery**: Overhauled TailRTC pacing, congestion recovery, and post-scroll refinement across macOS and Windows. Cuts 1440p60 HEVC full p99 latency by 85% (17.2 ms vs. 113.0 ms), cuts 4K60 HEVC CPU usage by 50%, snaps dense text sharp within half a second of stopping, and keeps high-RTT / lossy links crisp and responsive.
- **Wake-on-LAN & Tailnet relay wake**: Wake sleeping machines on your LAN directly from the macOS/Windows panel, browser viewer, or `tailremote wake` CLI, automatically relaying magic packets through any online peer on the same network.
- **Self-contained Windows `TailOpus` (128 kbps) & `MiniQr`**: Replaced third-party `libopus` and `qrcodegen` with zero-dependency in-tree encoders for cleaner 128 kbps stereo audio and a leaner Windows host.
- **Folder drag-and-drop & instant clipboard transfer**: Drop full folders recursively with independent transfer jobs, live progress queue, and immediate remote clipboard upload.
- **Windows HDR-to-SDR tone-mapping**: Automatically captures Windows HDR desktops in FP16 and tone-maps to BT.709 SDR so colors stay accurate instead of washed out.
- **Chrome-first frameless Connect**: Clicking Connect on macOS or Windows now prioritizes Chrome (`--app` frameless window) for the best WebRTC hardware HEVC experience, falling back cleanly to Edge, Brave, or the system browser.

### Fixes
- **Non-US keyboards & dead keys**: Inject Windows Set-1 hardware scan codes and forward dead keys accurately across international layouts.
- **Windows reliability**: Skip background Tailscale peer discovery in LAN-only mode (#8), fix WGC `FrameArrivedHandler` COM marshaling (#10), accept Tailscale `/subproc` in non-elevated Serve checks (#11), and fix Win10 WGC stalls and cross-GPU readback.
- **Web & mobile viewer**: Click-to-expand top bar, 120s auto-reconnect across host reboots, iPad Safari pinch-zoom and Magic Keyboard cursor fixes, Android Chrome tab-switcher zoom preservation, English-only diagnostic telemetry, and hardened viewer state transitions.
- **macOS virtual displays & viewport scaling**: Retry virtual display activation cleanly and cap ScreenCaptureKit capture size to the viewer's physical display resolution.
- **Release integrity**: Added SLSA build-provenance attestations and pinned all release workflow actions to immutable commit SHAs.

## v1.1.0 (2026-12-08)

### Highlights
- **Both installers under 500 KB**: Offloaded DTLS/SRTP crypto to native OS libraries (`CommonCrypto`/`Security.framework` on macOS, Windows CNG on Windows), trimmed DTLS client code and unused dependencies, bringing both signed installers below 500 KB (macOS notarized `.dmg` 474 KB, Windows EV-signed `setup.exe` 484 KB, `TailRemote.exe` under 1 MB).
- **10-byte binary input protocol**: Replaced JSON on the high-frequency mouse, wheel, and keyboard DataChannel hot path with fixed-size binary frames (-92% payload size).
- **Streamlined zero-JSON CLI**: Removed `--json`, `devices`, and `open` (run `tailremote` with no arguments to open the window). `tailremote status` now expands version, displays, active sessions, and Tailnet peers in one plain-text view, and `tailremote update` upgrades in place.

### Fixes
- **Android Chrome + Retina macOS**: Probe and upgrade HEVC `level-id` so Android Chrome no longer clamps Retina Mac capture down to 922x598.
- **Windows audio**: Auto-reopen WASAPI loopback on `AUDCLNT_E_DEVICE_INVALIDATED` (display wake / resolution switch) and keep web Sound button state in sync.
- **macOS**: Fixed background Tailscale peer refresh flicker in LAN-only Direct Network mode (#8).
- **Windows**: Fixed physical display adapter resolution via CCD on hybrid-GPU laptops (#7).
- **Windows**: Direct-launch the user's default browser via `AssocQueryStringW(ASSOCF_IS_PROTOCOL)` to avoid the Windows 11 "Select an app to open this 'https' link" prompt with Firefox and other non-Chromium browsers.
- **macOS & Windows**: Added a brief grace window on wake / network switch so transient Tailscale blips do not flash disconnect errors.
- **Web**: Stripped dangling `<link rel="modulepreload">` tags from release bundles (eliminating console 404s on load).

## v1.0.2 (2026-12-07)

### Highlights
- **Instant sharp Frame 0 & overhauled congestion control**: 12 Mbps LAN startup with crisp idle keyframes on macOS, 72% lower P95 queue delay, and eliminated 4K semi-idle bitrate starvation.
- **Native image & rich HTML clipboard**: Preserved images and rich HTML across macOS, Windows, and web viewer paste without breaking remote clipboard ownership.
- **One-click "Copy for AI" troubleshooting**: Concise plain-language error cards across macOS, Windows, and web with a sanitized diagnostic bundle referencing `SKILL.md`.

### Fixes
- **macOS & Web**: Fixed >4K Retina codec negotiation so high-DPI displays no longer fall back to 720p.
- **Windows**: Fixed Tailscale Serve 403 errors for non-admin users via Win32 SCM status checks and `net.selfIps`.
- **Windows**: Restored the fullscreen button in Chromium `--app=` standalone windows and replaced raster badges with crisp Direct2D vectors.
- **macOS**: Handled stale `/usr/local/bin/tailscale` wrapper scripts cleanly.

## v1.0.1 (2026-12-07)

### Highlights
- **Lower end-to-end latency**: Decoupled A/V sync, 1 ms Windows capture/pacing, and split hover mouse movement onto an unreliable unordered DataChannel (`PR-SCTP`) to eliminate head-of-line blocking on lossy Wi-Fi.
- **Smarter large-file transfer pacing**: Dynamically throttles HTTP file uploads (`HTTPTransferPacer`) when TailRTC GCC detects congestion during an active desktop session, restoring full speed once clear.
- **Native image & file paste**: Browser `paste` event now handles images (including TIFF) and Finder/Explorer file paste cleanly.

### Fixes
- **Web**: Instant sharp recovery when returning to a backgrounded browser tab or macOS fullscreen Space.
- **macOS**: Fixed bottom-bar updater layout bounce and refreshed `latest.json` before retrying failed updates.

## v1.0.0 (2026-12-06)

### Highlights
- **Custom pure-C WebRTC engine (`TailRTC`)**: Hardware-accelerated HEVC/H.264 video (`VideoToolbox`, NVENC, AMF, QuickSync), Opus audio, congestion control, and data channels with zero `libwebrtc` dependency.
- **Zero-framework native hosts**: Pure AppKit + `Network.framework` (`TailHTTP`) on macOS (signed & notarized `.dmg`), and pure Win32/Direct2D + Winsock2 (`TailHTTP`) on Windows (GlobalSign EV-signed installer).
- **In-session hot display switching & virtual displays**: Native HiDPI virtual displays on headless Macs, 1-click signed virtual display driver on Windows, and seamless display switching without reconnecting.
- **Desktop & touch viewer**: Frameless desktop app window, GPU local cursor and touch dock on phones/tablets, 3-zone drag-and-drop file transfer, and optional Lock Screen / UAC unlock helper.
- **CLI & AI agent ready**: `tailremote` CLI and `SKILL.md`.
