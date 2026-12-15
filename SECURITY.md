# Security Policy

## Security model

RemoteX gives full remote control of a Linux desktop, so it is built to refuse
anything it cannot attribute to the host's owner.

- **Transport.** Video, audio and input travel over WebRTC with DTLS-SRTP encryption,
  through Tailscale's WireGuard network or your LAN. No relay server or vendor account
  is involved.
- **Tailscale mode (default).** The viewer is served through `tailscale serve` HTTPS on
  port 7443 and is reachable from the tailnet only. RemoteX accepts a request only when:
  - the loopback connection is owned by `tailscaled` (root), and
  - `Tailscale-User-Login` names the account that owns the host, or an account listed
    in `REMOTEX_ALLOWED_LOGINS`.
- **Local access.** The panel and CLI talk to the host on `127.0.0.1:7442`. Only
  processes running as the host's own user are trusted. Other local accounts get no
  access.
- **Direct Network (LAN / VPN) mode.** This mode is off by default. It listens on all
  interfaces over plain HTTP and is protected by a random token, per-IP rate limiting
  and HttpOnly, SameSite=Strict cookies. Use it only on networks you trust, and never
  expose it to the internet.
- **Installation.** The installer is per-user. It never changes firewall rules and
  needs no root.

## Supported versions

Only the latest commit on `main` gets security fixes.

## Reporting a vulnerability

Report problems privately through
[GitHub security advisories](https://github.com/saad-git-007/remotex/security/advisories/new).
Don't open a public issue. Include the commit, the steps to reproduce, and the
impact.

If the problem is in code inherited unchanged from TailRemote (for example `tailrtc/`,
or the macOS and Windows hosts), please also report it upstream:
https://github.com/LewisOrton/tailremote/security
