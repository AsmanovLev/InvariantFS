# the engine Makefile builds -O2 without -g; there is no debuginfo to split
%global debug_package %{nil}
# _unitdir comes from systemd-rpm-macros (a Fedora BuildRequires). Ubuntu's
# rpm has no such macro package, so without this fallback every unit-dir
# entry expands to a relative path and %files dies with 'File must begin
# with "/"'. The value matches packaging/install.sh's SYSTEMDDIR
# ($PREFIX/lib/systemd/system with this spec's PREFIX, i.e. /usr -- written
# out longhand because even a macro-looking token inside a comment expands
# and warns.)
%{!?_unitdir: %global _unitdir /usr/lib/systemd/system}

Name:           invfs
Version:        0.7.0~rc2
Release:        1%{?dist}
Summary:        Semantic content-addressed filesystem with a bit-exactness invariant

License:        GPLv2
URL:            https://github.com/AsmanovLev/InvariantFS
Source0:        %{name}-%{version}.tar.gz

# the engine is C11 + bundled zstd/lz4/miniz/blake3/flacx; the FUSE daemon
# needs libfuse3; the Makefile links the zstd/z shared libraries directly
BuildRequires:  gcc
BuildRequires:  make
# install.sh compresses the man pages itself (WITH_GZIP_MAN=1, gzip -9 -n for
# reproducible bytes) and EXITS 1 when gzip is missing -- which is what failed
# rpmbuild here, once the zstd problem in front of it was fixed.
BuildRequires:  gzip
BuildRequires:  pkgconf-pkg-config
BuildRequires:  fuse3-devel
BuildRequires:  zlib-devel
BuildRequires:  libzstd
BuildRequires:  systemd-rpm-macros

Requires:       fuse3

%description
InvariantFS is a FUSE filesystem with a bit-exactness invariant: every
compression is verified by decompress-and-compare before it is trusted;
containers (ZIP/TAR, disk images) are decomposed into member inodes that
flow through the whole codec pipeline recursively. Ships the CLI tools,
the FUSE daemon, the system codecpacks, systemd sweep/verify timers
(disabled by default) and a dracut module for booting from an
InvariantFS root (rootfstype=invfs).

%prep
%autosetup

%build
mkdir -p bin
%make_build

%install
# packaging/install.sh is the single source of truth for the FHS layout
# (shared with the debian/arch packaging and unpackaged installs)
DESTDIR=%{buildroot} PREFIX=%{_prefix} \
    WITH_SYSTEMD=1 WITH_DRACUT=1 WITH_MKINITCPIO=0 WITH_INITRAMFS_TOOLS=0 \
    sh packaging/install.sh
# NOTE: no manual README install here: %doc below packages README.md into
# the versioned docdir by itself, and a second copy under the unversioned
# docdir trips 'Installed (but unpackaged) file(s)'.

%post
%systemd_post invfs-sweep.timer invfs-verify.timer

%preun
%systemd_preun invfs-sweep.timer invfs-verify.timer

%postun
%systemd_postun_with_reload invfs-sweep.timer invfs-verify.timer

%files
%license src/LICENSE
%doc README.md
%{_bindir}/invf*
/usr/sbin/fsck.invfs
/usr/sbin/mkfs.invfs
/usr/sbin/mount.invfs
/usr/sbin/invf-boot-setup
/usr/lib/invfs/codecpacks/
%{_mandir}/man7/invarifs.7*
%{_mandir}/man1/invf-*.1*
%{_mandir}/man8/invf-*.8*
%{_mandir}/man8/*.invfs.8*
# The ru/ tree carries its own *.invfs.8 pages (fsck/mkfs/mount), and the
# invf-* globs above do not match them: rpmbuild refused with 'Installed
# (but unpackaged) file(s) found' the moment those translations landed.
%{_mandir}/man*/ru/*.invfs.8*
%{_mandir}/man*/ru/invf-*.8*
%{_mandir}/man*/ru/invf-*.1*
%{_mandir}/man*/ru/invarifs.7*
%{_unitdir}/invfs-sweep.service
%{_unitdir}/invfs-sweep.timer
%{_unitdir}/invfs-verify.service
%{_unitdir}/invfs-verify.timer
/usr/lib/dracut/modules.d/90invfs/

%changelog
* Wed Oct 21 2026 InvariantFS Developers <invfs@localhost> - 0.6.4-1
- CHLD recipe trees (WP635/WP660); containerpack streaming (WP641); ISO9660 & WIM packs (WP636/WP637)
- FUSE writeback deferral (WP626); spt0 broken extent containment (WP632); block 0 static assert grid (WP650)
- Storage domain header (WP651); read/sweep safety fixes (WP657/WP658)
* Mon Oct 12 2026 InvariantFS Developers <invfs@localhost> - 0.6.3-1
- sweep-lane retire-on-fence (WP612); v3 content-cut recovery (WP613)
* Mon Oct 12 2026 InvariantFS Developers <invfs@localhost> - 0.6.2-1
- invf-pack installs release bundles by default; --fetch-source for sources
- Pack manager renamed invfs-pack -> invf-pack
* Mon Oct 12 2026 InvariantFS Developers <invfs@localhost> - 0.6.1-1
- Pack registry fetch (WP608): raw-tree, tarball and .ivpack install modes
- Per-distro release pipeline (release.yml) with .rpm
* Thu Oct 08 2026 InvariantFS Developers <invfs@localhost> - 0.6.0-1
- Crash-consistency hardening: complete-or-absent writes, savepoint capture verification, fail-closed generation walks, refused-sweep purity
* Tue Sep 22 2026 InvariantFS Developers <invfs@localhost> - 0.5.0-1
- Meta-v3 default cutover: B+-tree base + append-only delta architecture
- Inode-id-keyed sweep publication and RAW block reclamation
- Native symlinks and special files (FIFO/SOCK/CHR/BLK with rdev)
- Thread-safe pread/pwrite concurrency model
- Hierarchical directory walk with full path resolution
- Automated CI testing matrix

* Mon Sep 14 2026 InvariantFS Developers <invfs@localhost> - 0.2.1-1
- WP28: embed INO2 metadata in vol_create_file for 2x import speedup
- WP29: deferred flush with watermarks in vol_pre_record (115x import speedup)
- mkfs: cap RAW zone at dev0 capacity in multi-device mode
- All unit + e2e + crash-fail tests pass

* Sun Sep 13 2026 InvariantFS Developers <invfs@localhost> - 0.2.0-1
- Legacy cleanup: removed 36 dead Windows-only files from legacy/
- New man pages: invf-stats, invf-import, invf-migrate-v2, invf-ls (read-side)
- Russian man page translations
- Gentoo install guide (docs/GENTOO-INSTALL.md)
- Packaging polish: debian/copyright, Homepage URLs, Architecture: any
- configure-guest.sh bug fix ($MNT -> $M)

* Fri Sep 04 2026 InvariantFS Developers <invfs@localhost> - 0.1.0-1
- Initial packaging (WP-PKG): CLI tools, FUSE daemon, system codecpacks,
  man pages, systemd sweep/verify timers (disabled by default), and a
  dracut module (90invfs) for root-on-InvariantFS boots.
