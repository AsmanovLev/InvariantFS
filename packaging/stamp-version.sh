#!/bin/sh
set -eu
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT_DIR"

if [ "${1:-}" = "--check" ]; then
    TAG="${2:-}"
    if [ -z "$TAG" ]; then
        TAG=$(sed -n 's/^#define INVFS_VERSION_STRING "\(.*\)"/\1/p' src/core/invarifs.h | tr -d '\r' | head -1)
    fi
    [ -n "$TAG" ] || { echo "stamp-version --check: cannot determine version" >&2; exit 1; }
    VER="${TAG#v}"
    ARCHVER=$(printf '%s' "$VER" | tr -d '-')
    RPMVER=$(printf '%s' "$VER" | tr '-' '~')
    GENTOO_VER=$(printf '%s' "$VER" | sed 's/-rc/_rc/')
    bad=0
    check_eq() {
        label="$1"; got=$(printf '%s' "$2" | tr -d '\r'); want=$(printf '%s' "$3" | tr -d '\r')
        if [ "$got" != "$want" ]; then
            echo "stamp-version --check: MISMATCH in $label: got '$got', expected '$want'" >&2
            bad=1
        fi
    }
    hver=$(sed -n 's/^#define INVFS_VERSION_STRING "\(.*\)"/\1/p' src/core/invarifs.h | head -1)
    check_eq "src/core/invarifs.h" "$hver" "v$VER"
    pkgv=$(sed -n 's/^pkgver=//p' packaging/PKGBUILD | head -1)
    pkgr=$(sed -n 's/^_releasever=//p' packaging/PKGBUILD | head -1)
    check_eq "packaging/PKGBUILD pkgver" "$pkgv" "$ARCHVER"
    check_eq "packaging/PKGBUILD _releasever" "$pkgr" "$VER"
    specv=$(sed -n 's/^Version:[[:space:]]*//p' packaging/invfs.spec | head -1)
    check_eq "packaging/invfs.spec" "$specv" "$RPMVER"
    voidv=$(sed -n 's/^_releasever=\${INVFS_TEMPLATE_VERSION:-\(.*\)}/\1/p' packaging/void/template | head -1)
    check_eq "packaging/void/template" "$voidv" "$VER"
    apkv=$(sed -n 's/^_releasever=\${INVFS_APK_VERSION:-\(.*\)}/\1/p' packaging/alpine/APKBUILD | head -1)
    check_eq "packaging/alpine/APKBUILD" "$apkv" "$VER"
    nixv=$(sed -n 's/^[[:space:]]*version = "\(.*\)";/\1/p' packaging/nix/default.nix | head -1)
    check_eq "packaging/nix/default.nix" "$nixv" "$VER"
    debv=$(sed -n '1s/^invfs (\([^)]*\)-1).*/\1/p' packaging/debian/changelog)
    check_eq "packaging/debian/changelog" "$debv" "$VER"
    wfv=$(sed -n "s/^[[:space:]]*default:[[:space:]]*'\(v[^']*\)'.*/\1/p" .github/workflows/release.yml | head -1)
    check_eq ".github/workflows/release.yml dispatch default" "$wfv" "v$VER"
    eb_count=0
    for eb in packaging/gentoo/invfs-*.ebuild; do
        [ -f "$eb" ] || continue
        eb_count=$((eb_count + 1))
        if [ "$eb" != "packaging/gentoo/invfs-$GENTOO_VER.ebuild" ]; then
            echo "stamp-version --check: stale ebuild present: $eb (expected only invfs-$GENTOO_VER.ebuild)" >&2
            bad=1
        fi
    done
    if [ ! -f "packaging/gentoo/invfs-$GENTOO_VER.ebuild" ] || [ "$eb_count" -ne 1 ]; then
        echo "stamp-version --check: expected single packaging/gentoo/invfs-$GENTOO_VER.ebuild (found $eb_count)" >&2
        bad=1
    fi
    [ "$bad" -eq 0 ] || exit 1
    echo "stamp-version --check: ok ($TAG across all recipes)"
    exit 0
fi

TAG=${1:-${INVFS_VERSION:-}}
[ -n "$TAG" ] || { echo "stamp-version: usage: stamp-version.sh <vX.Y.Z> | --check [vX.Y.Z]"; exit 1; }
VER="${TAG#v}"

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

# 4. void/template & alpine/APKBUILD
if [ -f packaging/void/template ]; then
    sed -i "s/^_releasever=.*/_releasever=\${INVFS_TEMPLATE_VERSION:-$VER}/" packaging/void/template
fi
if [ -f packaging/alpine/APKBUILD ]; then
    sed -i "s/^_releasever=.*/_releasever=\${INVFS_APK_VERSION:-$VER}/" packaging/alpine/APKBUILD
fi

# 5. nix/default.nix
if [ -f packaging/nix/default.nix ]; then
    sed -i "s/^[[:space:]]*version = \".*\";/  version = \"$VER\";/" packaging/nix/default.nix
fi

# 6. release.yml workflow_dispatch fallback
if [ -f .github/workflows/release.yml ]; then
    sed -i "s/^\([[:space:]]*default:[[:space:]]*\)'v[^']*'/\1'v$VER'/" .github/workflows/release.yml
fi

# 7. gentoo ebuild: keep only the current release ebuild in the tree
if [ -d packaging/gentoo ]; then
    GENTOO_VER=$(printf '%s' "$VER" | sed 's/-rc/_rc/')
    target="packaging/gentoo/invfs-$GENTOO_VER.ebuild"
    if [ ! -f "$target" ]; then
        latest_ebuild=$(printf '%s\n' packaging/gentoo/invfs-*.ebuild | sort -V | tail -1)
        if [ -n "$latest_ebuild" ] && [ -f "$latest_ebuild" ]; then
            cp "$latest_ebuild" "$target"
        fi
    fi
    for eb in packaging/gentoo/invfs-*.ebuild; do
        [ -f "$eb" ] || continue
        [ "$eb" = "$target" ] || rm -f "$eb"
    done
fi

# 8. debian/changelog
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
