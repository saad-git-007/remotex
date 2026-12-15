#!/usr/bin/env bash
# RemoteX per-user install (no sudo, no firewall changes).
#
#   linux/packaging/install-user.sh            install or update files
#   linux/packaging/install-user.sh --enable   ...and enable + start the user service
#   linux/packaging/install-user.sh --uninstall
#
# Installs into ~/.local and ~/.config/systemd/user only. It never runs ufw or
# iptables: Tailscale already lets tailnet traffic in, and the host only listens
# on 127.0.0.1 unless you turn on Direct Network in the panel.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BIN_SRC="$ROOT/linux/build/remotex"
PREFIX="$HOME/.local"
BIN="$PREFIX/bin/remotex"
WEB="$PREFIX/share/remotex/web"
ICON="$PREFIX/share/icons/hicolor/scalable/apps/remotex.svg"
DESKTOP="$PREFIX/share/applications/remotex.desktop"
UNIT_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
UNIT="$UNIT_DIR/remotex-host.service"

if [[ "${1:-}" == "--uninstall" ]]; then
    systemctl --user disable --now remotex-host.service 2>/dev/null || true
    rm -f "$BIN" "$ICON" "$DESKTOP" "$UNIT"
    rm -rf "$PREFIX/share/remotex"
    systemctl --user daemon-reload
    echo "RemoteX removed. Settings in ~/.config/remotex were kept."
    exit 0
fi

[[ -x "$BIN_SRC" ]] || { echo "Build first: cmake -S linux -B linux/build -G Ninja && cmake --build linux/build" >&2; exit 1; }
command -v tailscale >/dev/null || echo "warning: tailscale CLI not found" >&2
command -v xclip >/dev/null || echo "warning: xclip not found (clipboard sync needs: sudo apt install xclip)" >&2

install -Dm755 "$BIN_SRC" "$BIN"
rm -rf "$WEB.new"
mkdir -p "$WEB.new"
cp -a "$ROOT/web/." "$WEB.new/"
rm -rf "$WEB"
mv "$WEB.new" "$WEB"
install -Dm644 "$ROOT/web/icon.svg" "$ICON"
install -Dm644 "$ROOT/linux/packaging/remotex.desktop" "$DESKTOP"
install -Dm644 "$ROOT/linux/packaging/remotex-host.service" "$UNIT"
systemctl --user daemon-reload

ENV_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/remotex/env"
if [[ ! -e "$ENV_FILE" ]]; then
    install -Dm600 /dev/null "$ENV_FILE"
    cat > "$ENV_FILE" <<'ENVEOF'
# RemoteX host settings (read by remotex-host.service). Uncomment to use.
#
# Extra Tailscale accounts allowed to connect, besides this machine's owner:
#REMOTEX_ALLOWED_LOGINS=someone@example.com,other@example.com
#
# Pin the video encoder to one GPU render node:
#REMOTEX_VAAPI_DEVICE=/dev/dri/renderD128
#
# Offer H.264 only (use when the only HEVC-capable GPU is slow):
#REMOTEX_DISABLE_HEVC=1
ENVEOF
fi

echo "Installed RemoteX $("$BIN" --version 2>/dev/null || true)"
echo "  binary  $BIN"
echo "  web UI  $WEB"
echo "  service $UNIT"

if [[ "${1:-}" == "--enable" ]]; then
    systemctl --user enable --now remotex-host.service
    sleep 2
    "$BIN" status || true
else
    echo
    echo "Start it with:  systemctl --user enable --now remotex-host.service"
fi
