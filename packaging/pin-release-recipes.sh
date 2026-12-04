#!/bin/sh
# Run after stamp-version.sh, once the final release archive exists.
set -eu

[ "$#" -eq 2 ] || { echo "usage: $0 <tag> <archive.tar.zst>" >&2; exit 2; }
version=${1#v}
archive=$2
gentoo_version=$(printf '%s' "$version" | sed 's/-rc/_rc/')
ebuild="packaging/gentoo/invfs-$gentoo_version.ebuild"
test -f "$ebuild"

sha=$(sha256sum "$archive")
sha=${sha%% *}
blake=$(b2sum -l 256 "$archive")
blake=${blake%% *}
size=$(wc -c < "$archive" | tr -d ' ')

sed -i "s/^sha256sums=(.*)/sha256sums=('$sha')/" packaging/PKGBUILD
sed -i "s/^BLAKE2B=.*/BLAKE2B=\"$blake\"/; s/^SIZE=.*/SIZE=\"$size\"/" "$ebuild"
sed -i "s/^checksum=.*/checksum=\"$sha\"/" packaging/void/template
sed -i "s|^sha256sums=.*|sha256sums=\"$sha  ${archive##*/}\"|" packaging/alpine/APKBUILD
