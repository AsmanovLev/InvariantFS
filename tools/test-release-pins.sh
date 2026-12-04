#!/bin/sh
# Focused regression test for version sync and release recipe pin generation.
set -eu

REPO=$(cd "$(dirname "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

# 1. All tracked packaging recipes in the repo must match INVFS_VERSION_STRING.
sh "$REPO/packaging/stamp-version.sh" --check

archive=${1:-}
tag=${2:-v0.7.0-rc8}
if [ -z "$archive" ]; then
	archive="$TMP/invfs-test-x86_64.tar.zst"
	printf 'release pin fixture\n' > "$archive"
elif [ "${archive#/}" = "$archive" ]; then
	archive="$PWD/$archive"
fi
[ -f "$archive" ] || { echo "missing test archive: $archive" >&2; exit 1; }

version=${tag#v}
gentoo_version=$(printf '%s' "$version" | sed 's/-rc/_rc/')
ebuild="packaging/gentoo/invfs-$gentoo_version.ebuild"
mkdir -p "$TMP/packaging/gentoo" "$TMP/packaging/void" "$TMP/packaging/alpine" \
         "$TMP/packaging/nix" "$TMP/packaging/debian" "$TMP/src/core" \
         "$TMP/.github/workflows"
cp "$REPO/packaging/stamp-version.sh" "$REPO/packaging/pin-release-recipes.sh" "$TMP/packaging/"
printf '#define INVFS_VERSION_STRING "v%s"\n' "$version" > "$TMP/src/core/invarifs.h"
printf 'pkgver=stale\n_releasever=stale\n' > "$TMP/packaging/PKGBUILD"
printf 'Version:        stale\n' > "$TMP/packaging/invfs.spec"
printf 'BLAKE2B_256="stale"\nSIZE="0"\n' > "$TMP/$ebuild"
printf 'BLAKE2B_256="stale"\nSIZE="0"\n' > "$TMP/packaging/gentoo/invfs-0.6.12.ebuild"
printf '_releasever=${INVFS_TEMPLATE_VERSION:-stale}\nchecksum="stale"\n' > "$TMP/packaging/void/template"
printf '_releasever=${INVFS_APK_VERSION:-stale}\nsha256sums="stale"\n' > "$TMP/packaging/alpine/APKBUILD"
printf '  version = "stale";\n' > "$TMP/packaging/nix/default.nix"
printf 'invfs (stale-1) unstable; urgency=medium\n' > "$TMP/packaging/debian/changelog"
printf "      default: 'v0.6.9'\n" > "$TMP/.github/workflows/release.yml"

sha=$(sha256sum "$archive")
sha=${sha%% *}
blake2b_256=$(b2sum -l 256 "$archive")
blake2b_256=${blake2b_256%% *}
size=$(wc -c < "$archive" | tr -d '[:space:]')

(cd "$TMP" && sh packaging/stamp-version.sh "v0.9.9-rc1" && sh packaging/stamp-version.sh --check "v0.9.9-rc1")
[ ! -f "$TMP/packaging/gentoo/invfs-0.6.12.ebuild" ] || { echo 'stale ebuild was not pruned' >&2; exit 1; }

mkdir -p "$TMP/pin" "$TMP/pin/packaging/gentoo" "$TMP/pin/packaging/void" "$TMP/pin/packaging/alpine"
cp "$REPO/packaging/pin-release-recipes.sh" "$TMP/pin/packaging/"
printf "sha256sums=('stale')\n" > "$TMP/pin/packaging/PKGBUILD"
printf 'BLAKE2B_256="stale"\nSIZE="0"\n' > "$TMP/pin/$ebuild"
printf 'checksum="stale"\n' > "$TMP/pin/packaging/void/template"
printf 'sha256sums="stale"\n' > "$TMP/pin/packaging/alpine/APKBUILD"

(cd "$TMP/pin" && sh packaging/pin-release-recipes.sh "$tag" "$archive")
grep -Fqx "sha256sums=('$sha')" "$TMP/pin/packaging/PKGBUILD"
grep -Fqx "BLAKE2B_256=\"$blake2b_256\"" "$TMP/pin/$ebuild"
grep -Fqx "SIZE=\"$size\"" "$TMP/pin/$ebuild"
grep -Fqx "checksum=\"$sha\"" "$TMP/pin/packaging/void/template"
grep -Fqx "sha256sums=\"$sha  ${archive##*/}\"" "$TMP/pin/packaging/alpine/APKBUILD"
[ "$sha" != "$blake2b_256" ] || { echo 'SHA-256 and BLAKE2b-256 unexpectedly match' >&2; exit 1; }

echo "ok: release recipes stay version-synced and pin SHA-256, BLAKE2b-256, and size"
