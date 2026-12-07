# Copyright 2026 InvariantFS Developers
# Distributed under the terms of the GNU General Public License v2

EAPI=8

VERIFY_SIG_METHOD=sigstore
inherit verify-sig

# Consumes the PUBLISHED RELEASE ARTIFACT (see docs/INSTALL-MATRIX.md).
# Gentoo already has the build deps installed by the ebuild; the artifact
# ships prebuilt bin/invf-* and the codecpack helpers, so this ebuild
# compiles nothing and only drives packaging/install.sh -- the one place
# the FHS layout is defined, shared with the Arch/Debian/Void packaging.
#
# AUR-style local install:
#     mkdir -p /var/db/repos/local/invfs
#     cp invfs-0.7.0_rc8.ebuild /var/db/repos/local/invfs/
#     echo 'sys-apps/invfs' >> /etc/portage/package.accept_keywords
#     emerge --ask sys-apps/invfs
#
# BLAKE2B_256 is a separate BLAKE2b-256 digest of the archive, not a
# re-expression of its SHA-256. The ebuild verifies it and SIZE before
# unpacking. With USE=verify-sig, the checksum manifest's Sigstore bundle is
# checked against the exact GitHub Actions release workflow identity.

MY_RELEASE="${PV/_rc/-rc}"
MY_PN="invfs-v${MY_RELEASE}-x86_64"
# The tarball unpacks to WORKDIR/${MY_PN}, not WORKDIR/${P}.
S="${WORKDIR}"

# Additional release digest checked before unpacking. The pin helper and
# release-sums target calculate BLAKE2b-256 independently of SHA256SUMS.
BLAKE2B_256="6eef148b04dd29986db8576f82d3047aeee83c08039f8e7b0ce22dc39f80821a"
SIZE="3196435"

DESCRIPTION="Semantic content-addressed filesystem with a bit-exactness invariant"
HOMEPAGE="https://github.com/AsmanovLev/InvariantFS"
SRC_URI="
	https://github.com/AsmanovLev/InvariantFS/releases/download/v${MY_RELEASE}/${MY_PN}.tar.zst
	https://github.com/AsmanovLev/InvariantFS/releases/download/v${MY_RELEASE}/SHA256SUMS -> ${MY_PN}-SHA256SUMS
	verify-sig? (
		https://github.com/AsmanovLev/InvariantFS/releases/download/v${MY_RELEASE}/SHA256SUMS.sigstore -> ${MY_PN}-SHA256SUMS.sigstore
	)
"

VERIFY_SIG_CERT_IDENTITY="https://github.com/AsmanovLev/InvariantFS/.github/workflows/release.yml@refs/tags/v${MY_RELEASE}"
VERIFY_SIG_CERT_OIDC_ISSUER="https://token.actions.githubusercontent.com"

LICENSE="GPL-2"
SLOT="0"
KEYWORDS="~amd64 ~x86"

# The artifact is prebuilt: nothing is compiled here, so there are no
# BUILD_DEPENDS. The RDEPENDs below are what the installed binaries and the
# codecpack helpers actually dlopen/exec at runtime.
RDEPEND="
	app-arch/zstd
	sys-libs/zlib
	sys-fs/fuse:3
"
BDEPEND+=" sys-apps/coreutils"

# Nothing to build: the artifact ships the compiled engine.
src_compile() {
	: # prebuilt
}

# Explicit unpack: verify archive size, BLAKE2b-256, optional Sigstore bundle,
# and SHA256SUMS before extracting anything into WORKDIR.
src_unpack() {
	mkdir -p "${WORKDIR}" && cd "${WORKDIR}" || die "cannot cd WORKDIR"
	local archive="${DISTDIR}/${MY_PN}.tar.zst"
	local sums="${DISTDIR}/${MY_PN}-SHA256SUMS"
	local sig="${DISTDIR}/${MY_PN}-SHA256SUMS.sigstore"
	local actual_size actual_blake2b_256
	actual_size=$(wc -c < "${archive}" | tr -d '[:space:]')
	[[ ${actual_size} == "${SIZE}" ]] || die "release archive size mismatch: ${actual_size} != ${SIZE}"
	actual_blake2b_256=$(b2sum -l 256 "${archive}")
	actual_blake2b_256=${actual_blake2b_256%% *}
	[[ ${actual_blake2b_256} == "${BLAKE2B_256}" ]] || die "release archive BLAKE2b-256 mismatch"
	if use verify-sig; then
		verify-sig_verify_detached "${sums}" "${sig}"
	fi
	(cd "${DISTDIR}" && sha256sum --check --strict "${MY_PN}-SHA256SUMS") || die "release SHA256SUMS mismatch"
	local t
	for t in ${A}; do
		case "$t" in
			*.tar.zst|*.tar.zstd)
				tar --zstd -xf "${DISTDIR}/$t" || die "tar failed: $t" ;;
			*.sigstore|*-SHA256SUMS) : ;;
			*)
				cp "${DISTDIR}/$t" . || die "cp failed: $t" ;;
		esac
	done
}

src_install() {
	if [ ! -d "${S}/${MY_PN}" ]; then
		echo "--- WORKDIR layout (unpack produced something unexpected) ---" >&2
		ls -la "${S}" >&2
		die "artifact did not unpack to ${MY_PN}"
	fi
	cd "${S}/${MY_PN}" || die "artifact did not unpack to ${MY_PN}"

	local -x DESTDIR="${ED}"
	local -x PREFIX=/usr
	local -x SBINDIR=/usr/bin
	# Gentoo's initramfs generator is dracut; the mkinitcpio hook is Arch's.
	local -x WITH_SYSTEMD=1
	local -x WITH_DRACUT=1
	local -x WITH_MKINITCPIO=0
	local -x WITH_INITRAMFS_TOOLS=0
	sh packaging/install.sh || die "packaging/install.sh failed"
}

pkg_postinst() {
	elog "InvariantFS ${PV} installed. The sweep/verify timers are DISABLED."
	elog "Enable the periodic sweep with:  systemctl enable --now invfs-sweep.timer"
	elog "Verify a volume offline with:     invf-verify --deep <volume.img>"
}
