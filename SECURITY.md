# Security Policy

## Security model

RemoteX gives full remote control of a Linux desktop, so it is built to refuse
anything it cannot attribute to the host's owner.

- **Transport.** Video, audio and input travel over WebRTC with DTLS-SRTP encryption,
  through Tailscale's WireGuard network or your LAN. No relay server or vendor account
  is involved.
- **Tailscale mode (default).** The viewer is served through `tailscale serve` HTTPS on
  port 7443 and is reachable from the tailnet only. RemoteX accepts a request only when:
  - the loopback connection is live and owned by `tailscaled` (root), checked when the
    host accepts it;
  - `Tailscale-User-Login` names the account that owns the host, or an account listed
    in `REMOTEX_ALLOWED_LOGINS`;
  - it does not come from the host's own tailnet address. A request made on the host
    itself, by any local account, carries the owner's login, so it is refused.
- **`tailscale serve` lifetime.** The host runs `tailscale serve` in the foreground as
  its child. The mapping exists only while the host runs, and disappears if the host
  stops or crashes, so another local account can't take over port 7442 and receive
  the owner's traffic.
- **Local access.** The panel and CLI talk to the host over a Unix socket in
  `$XDG_RUNTIME_DIR/remotex/` (mode 0600, in a 0700 directory). Both ends check the
  other's user with `SO_PEERCRED`. On `127.0.0.1:7442`, only processes running as the
  host's own user are trusted. Other local accounts get no access.
- **Direct Network (LAN / VPN) mode.** This mode is off by default. It listens on all
  interfaces over plain HTTP and is protected by a random token, per-IP rate limiting
  and HttpOnly, SameSite=Strict cookies. Use it only on networks you trust, and never
  expose it to the internet.
- **File manager.** The viewer's Files panel lists folders and downloads files only
  inside the host user's home folder. The host resolves every path with `realpath()`
  and refuses `..`, absolute paths and links that lead out of the home folder. Listing
  a folder and preparing a download are POST requests that must carry the viewer's own
  Origin. Listing a folder allows uploads into it for 15 minutes. Each download gets a
  random 128-bit link that expires after 30 minutes; cancelling a download makes its
  link useless at once. A folder is sent as a ZIP file made while it downloads, with
  nothing written to disk. Links inside it are followed only to regular files in the
  home folder, checked on the opened file rather than its path, and a download that can't
  be completed is cut off so it isn't mistaken for a whole one. Uploads never overwrite
  an existing file. Set `REMOTEX_DISABLE_FILE_BROWSER=1` to turn the file manager off.
- **Installation.** Neither the `.deb` nor the per-user installer changes firewall
  rules. The `.deb` has no install scripts and starts nothing. The per-user installer
  needs no root.

## What RemoteX can't protect against

- **Your other devices.** Tailscale identifies a request by the account signed in on
  the device it came from. Anyone who can use one of your signed-in devices, including
  other accounts on a shared computer, can connect as you. Sign other people's
  devices in with their own Tailscale accounts.
- **Direct Network mode** has no owner check. It is reachable from every network the
  host is on, including your tailnet and local virtual machines, and the token travels
  over plain HTTP. Anyone who can see the traffic can copy the token.
- **Root and your own account.** Processes running as root, or as your own user, are
  trusted.

## Supported versions

Security fixes go into the latest release and `main`.

## Reporting a vulnerability

Report problems privately through
[GitHub security advisories](https://github.com/saad-git-007/remotex/security/advisories/new).
Don't open a public issue. Include the version or commit, the steps to reproduce, and
the impact.

If the problem is in code inherited unchanged from TailRemote (for example `tailrtc/`,
or the macOS and Windows hosts), please also report it upstream:
https://github.com/LewisOrton/tailremote/security
