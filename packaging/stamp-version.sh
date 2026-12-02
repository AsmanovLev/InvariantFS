#!/bin/sh
set -eu
TAG=${1:-${INVFS_VERSION:-}}
[ -n "$TAG" ] || { echo "stamp-version: usage: stamp-version.sh <vX.Y.Z>"; exit 1; }
VER="${TAG#v}"

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT_DIR"

# USE THIS SCRIPT, never a hand edit of one file. Every packaging lane derives
# the version from its own file (PKGBUILD pkgver, the spec, the ebuild name, the
# nix version, the header fallback) AND from `git describe`, so bumping one of
# them ahead of a tag splits the tree in two. Measured 2026-11-27: the header was
# hand-bumped to v0.7.0 while the tree was untagged, and both packaging jobs died
# with a missing DIRECTORY rather than a version complaint:
#   PKGBUILD  cd .../arch/src/invfs-v0.6.12-x86_64: No such file or directory
#   ebuild    packaging/gentoo/invfs-0.7.0.ebuild: No such file or directory
# Order that works: tag first, then run this, then commit the stamped files.

# 1. invarifs.h
if [ -f src/core/invarifs.h ]; then
    sed -i "s/#define INVFS_VERSION_STRING .*/#define INVFS_VERSION_STRING \"v$VER\"/" src/core/invarifs.h
fi

# 2. PKGBUILD: keep the tag's spelling for the published source archive.
if [ -f packaging/PKGBUILD ]; then
    ARCHVER=$(printf '%s' "$VER" | tr -d '-')
    sed -i -e "s/^pkgver=.*/pkgver=$ARCHVER/" \
        -e "s/^_releasever=.*/_releasever=$VER/" packaging/PKGBUILD
fi

# 3. invfs.spec: RPM's tilde sorts the prerelease before the final version.
if [ -f packaging/invfs.spec ]; then
    RPMVER=$(printf '%s' "$VER" | tr '-' '~')
    sed -i "s/^Version:.*/Version:        $RPMVER/" packaging/invfs.spec
fi

# 4. void/template
if [ -f packaging/void/template ]; then
    sed -i "s/^_releasever=.*/_releasever=\${INVFS_TEMPLATE_VERSION:-$VER}/" packaging/void/template
fi
if [ -f packaging/alpine/APKBUILD ]; then
    sed -i "s/^_releasever=.*/_releasever=\${INVFS_APK_VERSION:-$VER}/" packaging/alpine/APKBUILD
fi

# 5. gentoo ebuild
if [ -d packaging/gentoo ]; then
    GENTOO_VER=$(printf '%s' "$VER" | sed 's/-rc/_rc/')
    target="packaging/gentoo/invfs-$GENTOO_VER.ebuild"
    if [ ! -f "$target" ]; then
        latest_ebuild=$(printf '%s\n' packaging/gentoo/invfs-*.ebuild | sort -V | tail -1)
        if [ -n "$latest_ebuild" ] && [ -f "$latest_ebuild" ]; then
            cp "$latest_ebuild" "$target"
        fi
    fi
fi

# 6. debian/changelog
if [ -f packaging/debian/changelog ]; then
    if ! head -n 1 packaging/debian/changelog | grep -q "($VER-"; then
        date_str=$(date -R 2>/dev/null || date)
        tmpfile=$(mktemp)
        printf 'invfs (%s-1) unstable; urgency=medium\n\n  * Release %s\n\n  -- InvariantFS Developers <invfs@localhost>  %s\n\n' "$VER" "$TAG" "$date_str" > "$tmpfile"
        cat packaging/debian/changelog >> "$tmpfile"
        mv "$tmpfile" packaging/debian/changelog
    fi
fi

echo "stamp-version: stamped version $VER ($TAG) successfully"
