#!/usr/bin/env bash
# Build the RemoteX .deb (Xorg backend) for Ubuntu 24.04+ and Debian 13+.
#
#   linux/packaging/deb/build-deb.sh [--skip-tests] [OUTPUT_DIR]
#
# Needs: build-essential cmake ninja-build pkg-config dpkg-dev and the -dev packages
# listed in README.md. Output: OUTPUT_DIR/remotex_<version>_<arch>.deb (default: dist/).
#
# The package installs files only: no maintainer scripts run as root, nothing is
# started or enabled, and the firewall is never touched.
set -euo pipefail

RUN_TESTS=1
if [[ "${1:-}" == "--skip-tests" ]]; then RUN_TESTS=0; shift; fi
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
OUT="$(mkdir -p "${1:-$ROOT/dist}" && cd "${1:-$ROOT/dist}" && pwd)"
BUILD="$ROOT/build-deb"
PKG="$ROOT/linux/packaging"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
STAGE="$WORK/root"

VERSION="$(sed -n 's/.*set(TAILREMOTE_VERSION "\(.*\)").*/\1/p' "$ROOT/linux/CMakeLists.txt")"
[[ -n "$VERSION" ]] || { echo "cannot read the version from linux/CMakeLists.txt" >&2; exit 1; }
DEB_VERSION="${VERSION/-rx/+rx}-1"            # 2.1.0-rx3 -> 2.1.0+rx3-1
ARCH="$(dpkg --print-architecture)"
DEB="$OUT/remotex_${DEB_VERSION}_${ARCH}.deb"
# Reproducible timestamps: the last commit's time.
SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(git -C "$ROOT" log -1 --format=%ct 2>/dev/null || date +%s)}"
export SOURCE_DATE_EPOCH

# 1. Build with Debian's hardening flags (fortify, stack protector, stack clash,
#    control-flow protection, full RELRO, immediate binding, PIE).
export DEB_BUILD_MAINT_OPTIONS="hardening=+all"
CFLAGS="$(dpkg-buildflags --get CFLAGS) $(dpkg-buildflags --get CPPFLAGS)"
LDFLAGS="$(dpkg-buildflags --get LDFLAGS)"
cmake -S "$ROOT/linux" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release -DREMOTEX_BACKEND=x11 \
      -DCMAKE_C_FLAGS="$CFLAGS" -DCMAKE_EXE_LINKER_FLAGS="$LDFLAGS" >/dev/null
cmake --build "$BUILD"
if (( RUN_TESTS )); then ctest --test-dir "$BUILD" --output-on-failure; fi

# 2. Stage the file tree.
install -Dm755 "$BUILD/remotex" "$STAGE/usr/bin/remotex"
strip --strip-unneeded --remove-section=.comment "$STAGE/usr/bin/remotex"
mkdir -p "$STAGE/usr/share/remotex/web"
cp -r "$ROOT/web/." "$STAGE/usr/share/remotex/web/"
install -Dm644 "$ROOT/web/icon.svg" "$STAGE/usr/share/icons/hicolor/scalable/apps/remotex.svg"
install -Dm644 "$PKG/remotex.desktop" "$STAGE/usr/share/applications/remotex.desktop"
# /usr/bin/remotex finds its viewer in /usr/share/remotex/web on its own.
mkdir -p "$STAGE/usr/lib/systemd/user"
sed 's#^ExecStart=.*#ExecStart=/usr/bin/remotex up#' "$PKG/remotex-host.service" \
    > "$STAGE/usr/lib/systemd/user/remotex-host.service"
DOC="$STAGE/usr/share/doc/remotex"
mkdir -p "$DOC"
{
    cat "$PKG/deb/copyright.head"
    echo
    echo "License: AGPL-3.0"
    sed -e 's/^[[:space:]]*$/./' -e 's/^/ /' "$ROOT/LICENSE"
    echo
    echo "License: BSD-3-Clause"
    sed -n '/^```text$/,/^```$/p' "$ROOT/THIRD_PARTY_LICENSES.md" | sed '1d;$d' \
        | sed -e 's/^[[:space:]]*$/./' -e 's/^/ /'
} > "$DOC/copyright"
gzip -9n < "$ROOT/CHANGELOG.md" > "$DOC/changelog.gz"
gzip -9n < "$ROOT/README.md" > "$DOC/README.md.gz"
install -m644 "$ROOT/NOTICE" "$DOC/NOTICE"

find "$STAGE" -type d -exec chmod 0755 {} +
find "$STAGE" -type f ! -path "$STAGE/usr/bin/remotex" -exec chmod 0644 {} +

# 3. Control file. Linked libraries come from dpkg-shlibdeps; libraries loaded at run
#    time (panel drawing, VA-API, curl) and helper programs are listed by hand.
mkdir -p "$WORK/shlibs/debian" "$STAGE/DEBIAN"
printf 'Source: remotex\n\nPackage: remotex\nArchitecture: any\n' > "$WORK/shlibs/debian/control"
SHLIBS="$(cd "$WORK/shlibs" && dpkg-shlibdeps -O -e "$STAGE/usr/bin/remotex" 2>/dev/null \
          | sed -n 's/^shlibs:Depends=//p')"
[[ -n "$SHLIBS" ]] || { echo "dpkg-shlibdeps found no dependencies" >&2; exit 1; }
INSTALLED_KB="$(du -sk --apparent-size "$STAGE/usr" | cut -f1)"
sed -e "s/@VERSION@/$DEB_VERSION/" -e "s/@ARCH@/$ARCH/" -e "s/@SHLIBS@/$SHLIBS/" \
    -e "s/@INSTALLED_SIZE@/$INSTALLED_KB/" "$PKG/deb/control.in" > "$STAGE/DEBIAN/control"
(cd "$STAGE" && find usr -type f -print0 | LC_ALL=C sort -z | xargs -0 md5sum) > "$STAGE/DEBIAN/md5sums"
chmod 0644 "$STAGE/DEBIAN/control" "$STAGE/DEBIAN/md5sums"
find "$STAGE" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +

# 4. Assemble: root-owned files, no maintainer scripts.
dpkg-deb --root-owner-group -Zxz --build "$STAGE" "$DEB" >/dev/null
echo "Built $DEB"
dpkg-deb --field "$DEB" Package Version Architecture Installed-Size Depends
