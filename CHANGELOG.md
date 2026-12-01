# Changelog

All notable changes to InvariantFS will be documented in this file.

## [Unreleased: v0.7.0-rc1] - 2026-12-01

The release where the checkers stopped being able to lie, and the last silent
data-loss class in the reclaim path was found and fixed.

### Released without entries (v0.6.8 … v0.6.12)

Five tags went out with no section here. Rather than invent history, the range
is named: `git log v0.6.7..v0.6.12 --oneline`. Everything they carried is
subsumed by this release; a reader on 0.6.12 wants the list below, and a reader
on 0.6.7 gets it too.

### Changed
- **Commits are batched by default.** A flush happens at 1 GiB dirty, 1000 ms,
  or 500 ms idle (`INVFS_COMMIT_BYTES`, `INVFS_COMMIT_MS`,
  `INVFS_COMMIT_IDLE_MS`); `INVFS_COMMIT_STRICT=1` restores fsync-per-flush.
  Measured on the HDD stand: strict gave ~7 fsync per file and ~1 MB/s, which
  made `emerge-webrsync` unusable; batching gives ~30 MB/s. The cost is stated
  where an operator looks for it, `docs/SECURITY.md`: a power cut loses at most
  the last interval, and the volume still reconciles CLEAN.
- **The retire drain waits for the background warmup instead of rebuilding the
  block reference map per batch.** The old path walked the whole namespace
  whenever a retire batch held a recipe-form entry -- the ordinary shape of a
  file delete -- even with a ready map in hand. Measured on the stand, 100 small
  files: 54.8 s before, 6.11 s after; rebuilds fell from 15 per 100 files to one
  per session. `INVFS_RETIRE_SYNC_REBUILD=1` restores the old behaviour for A/B.
- **The initramfs runs a pre-mount check**, as the dracut module always has:
  `fsck.invfs -a` (check-only, never repairs), warn-only, verdict kept in
  `/var/log/invfs-bootcheck.log`. `tools/sbin/fsck.invfs` is now staged into the image;
  without it the check silently degraded to "no fsck.invfs in this image".
- **Man pages are checked against the code.** `tools/check-man-coverage.sh`
  derives the long options from each tool's source and every `getenv("INVFS_*")`
  from `src/`, and fails when a page does not mention one; the ratchet file
  `tools/man-coverage-allow.txt` holds the internal knobs with a category each.
  A ru page carrying a "translated from" marker must also be in parity with its
  English source.

### Fixed
- **`zone_count_free()` counted free blocks one bit at a time.** Byte-wise
  popcount now, eight blocks per iteration: opening a 300 GB volume and importing
  into it went from 1717 ms to 432 ms, with identical free counts on the 8 GiB
  image.
- **A deferred flush could claim durability it never had.** The batching default
  made reachable a gate that ran before the descriptor check, so a broken fd took
  the skip and returned 0 -- and `vol_close` then wrote CLEAN. The gate now
  requires a live descriptor; `blkio_test`'s "barrier on a broken fd fails" pins
  it.
- **`groupcommit_test` pins the commit policy it measures.** It asserts exact
  fsync counts (5, 42, 3..40), which the batching default turned into 0.
- **`SIGUSR1` both sweeps and dumps the performance counters.** `main` installed
  its handler after `vol_open` installed the dump handler, so `INVFS_PERF_DUMP=1`
  promised a dump and delivered a sweep.

### Fixed
- **`vol_spt0.c`: the save point's protected-block set was computed from a
  layout-dependent comparison.** `memcmp()` compared a 32-byte recipe address
  against an 8-character literal (nine bytes with the terminator), so 23 bytes of
  whatever `.rodata` followed took part in the answer: "does this inode have a
  recipe" came down to the link layout. A wrong answer there lets a block a live
  row still needs be reclaimed, and the directory that lived in it stops being
  readable — `invf-ls` returns EIO, the nlink audit fails, `invf-fsck` says
  DAMAGED and `invf-sweep` refuses to run, on a volume whose data is intact.
  Found by AddressSanitizer in one run of the walker path.
- **`WP630-OWN-REFS`: the retire drain charged a survivor's reference.** The
  drain rebuilds the reference map from the live rows, and a retire entry's row
  is already gone by then (staging that retire is what the unlink did), so the
  entry's `-1` discharged somebody else's reference and freed a block under a
  live file. Measured on a deterministic, rootless repro: one release, refcount
  2 → 0 while the sharer was live. The drain now charges what the collected
  entries still own before their `-1`s, mirroring `free_recipe_level`'s filters
  exactly, and drops the whole batch if a recipe will not resolve.
- **`ext4fs classify` called the journal GARBAGE**, so an absorbed image came out
  with a zeroed journal and would not open (`e2fsck: Superblock has an invalid
  journal (inode 8)`). The reserved inodes' extents (journal, resize) are now
  `meta_structure`, and the walk stops at inode 11 whatever `s_first_ino` claims.
- **`absorb.c` under-reserved the tail of every non-4096-aligned range** — i.e.
  every range of a `mkfs.ext4` default (1 KiB) image — so the published
  `old.ext4` read zeros where the source had data.
- **`invf-verify` printed the same "OK … valid volume" after reading every file
  and after reading none.** The shallow verdict now names its scope
  (`STRUCTURE ONLY: no file content was read`), and `--deep` exits 2 on content
  damage instead of sharing code 1 with "could not run".

### Added
- **`invf-absorb`** — adopt an existing ext4/XFS filesystem in place. The core
  knows nothing about the filesystem: the containerpack declares
  `absorb = 1`/`absorb_name`/`classify` in its manifest, `mkfs --reserve` marks
  the used bytes, and `invf-absorb plan|publish|verify` writes and checks the
  result. `--absorb-commit` refuses while the commit stage does not exist.
  `mkfs --size-bytes` sizes the volume 1:1, which in-place adoption requires.
- **`invf-convert`** — import an ext4 tree: modes, owners, nanosecond mtimes,
  symlinks, hardlinks, xattrs, sparse files preserved as holes. Verified on a
  real Ubuntu 24.04 rootfs: 343 files, 23.4 MiB, `DIFFS 0`.
- **`invf-verify --list-damaged`** — the same per-file damage ledger
  `invf-fsck --list-damaged` prints, from the same core function
  (`vol_damaged_ledger`), byte-identical for the same image.
- **XFS containerpack `classify`** — GCFG v1 table verified against `xfs_db`
  (per-AG free space, member/free disjointness, `zero_verified` measured), with
  reflink/rmapbt/external-log refused by name.
- **`make SAN=address,undefined`** — a sanitizer build that appends to CFLAGS
  instead of replacing it (a command-line override loses every `-I` and dies in
  `zconf.h`). This is the instrument that found the `vol_spt0` bug in one run.
- `mkfs --absorb`, `mkfs --reserve`, and an `absorb prefix:` line in the summary.
- **`invf-absorb commit <image|device> <reserve.list>`** — the in-place adoption, end
  to end: stage the used bytes outside the device, save the prefix, `mkfs --reserve`,
  publish the old filesystem as `old.<fs>`, verify the read-back. On a 128 MiB ext4
  fixture the result is byte-identical to the source and `e2fsck -fn` opens it. The
  staging step is the design: reading the ranges from the target while writing into
  the target's own free space destroys source the copy has not read yet (measured).
  `tools/test-absorb-commit.sh` holds five legs, including "a source with no room is
  refused by name" and "the staging copy is kept when mkfs fails".
- `invf-absorb` warns when a pack's binary is older than the source it was built from:
  a stale `bin/ext4fs` produced a reserve list with no journal in it, and the absorbed
  image was refused by e2fsck while every suite that builds its own pack was green.

### Changed
- **One exit-code vocabulary** (`docs/EXIT-CODES.md`): 0 clean at the level
  performed, 1 the check could not run, 2 content damage, 3 structure damage.
  `invf-fsck` keeps its own axis (3 = damage remains) and the document says why.
- **`invf-verify --deep` reports its denominator**: `deep: 29 of 34 live
  inode(s)`, and names the inodes it never attempted instead of printing a
  perfect score over a partial walk.
- **`scope` names every skip** in the run summary, with the changed-file list:
  a docs-only push or an explicit `[skip ci]` can no longer look like "the tests
  passed".
- Test drivers are rebuilt on every run (`make` unconditionally): a five-day-old
  driver paired with fresh tools reported a failure on a healthy volume, and the
  same pairing can print a convincing PASS.
- Failed soak artifacts are left world-readable and deletable, so a shared
  checkout's next `rsync --delete` does not stop on them.
- The optimisation level is a variable (`make OPT=-O3 OUT=bin-o3
  OBJ=build/obj-o3`), defaulting to `-O2`, so the two can be built side by side.
  Measured on 79 MiB / 356 files (sources + shared libraries + binaries +
  urandom), medians of 3 runs: import 257 ms vs 296 ms, **sweep 26.1 s vs
  33.4 s** (the codec/batch/dedupe path, where -O3 is 28% slower), decode 1481 ms
  vs 1745 ms, with `.text` 27% larger. So the default stays -O2, which is also
  what every package builds.

### Tests
- `tools/test-absorb-ext4.sh`: two fixtures (1 KiB and 4 KiB blocks), `e2fsck
  -fn` on the absorbed image, a red leg that zeroes the journal and demands
  e2fsck refuse it, and the invariant that no block called garbage holds
  non-zero bytes in the source.
- `tools/test-fence-doom-doubleretire.sh`: in `e2e`. It ran under a
  self-destructing `WP630_EXPECT_RED` while the defect was open; the flag is
  gone and both legs are hard gates.
- `tools/test-contentcut.sh` legs B1/B2: the shallow verdict's scope sentence,
  and verify's damage ledger being byte-identical to fsck's.
- `tools/test-convert-ext4.sh`, `tools/test-xfs-classify.sh`,
  `tools/test-rename-siblings.sh` (container members follow their container on
  rename, and truncate no longer leaks them).


## [v0.6.7] - 2026-11-01

### Added
- `invf-boot-setup`: automated UEFI bootloader configuration tool for InvariantFS root filesystems.
  - Automatically identifies root block device and dual-device mirror configuration (`invfs.dev1`).
  - Auto-locates mounted ESP partition (FAT32) and its UUID.
  - Generates standalone GRUB EFI binary (`BOOTX64.EFI`) and `grub.cfg` without requiring `grub-probe`.
  - Registers UEFI boot entry with `efibootmgr` when available.

### Fixed
- `packaging/bootstrap.sh`: check SHA256SUMS for distro packages only when corresponding entry is present.

## [v0.6.6] - 2026-11-01

### Added
- FUSE: emit clear stderr note when root mounts without `-o allow_other` advising use of `allow_other` for rootfs/chroot usage.
- `mount.invfs`: warn when root mounts without `-o allow_other`.
- Initramfs boot integration: `mkinitcpio`, `dracut`, and `debian/initramfs-tools` rootfs mount handlers now pass `allow_other,survive_term` by default.
- `packaging/bootstrap.sh`: automatically detect Arch Linux (`pacman`) and Debian/Ubuntu (`dpkg`) to fetch and install native distro packages with SHA256 verification.
- `packaging/install.sh`: stage `mkinitcpio` hooks into `/usr/lib/initcpio` regardless of custom `PREFIX`.

### Changed
- Packaging cleanup: removed obsolete external `optdepends` and `Recommends` (`libjxl`, `p7zip`) across PKGBUILD, RPM spec, Debian control, Gentoo ebuild, and Void template since media/container handling is self-contained.

## [v0.6.5] - 2026-11-01

### Fixed
- `invf-stats`: Always print zones detail (RAW/SHADOW/TEXT/unclaimed) and two-device
  mirror state by default alongside the visual bar; preserve `-v` for extended metadata churn.
- `vol_compute_stats`: Accurately track `biggest_size` and `biggest_name` during live v3 inode iteration.
- `helper_exec_test`: Isolate Landlock read fixture path from pack directory parent whitelist.
- `iso-gentoo-install`: Ensure SHA512 hash extraction skips preceding 128-char BLAKE2B lines in Gentoo DIGESTS.
- Packaging updates across Arch Linux, Gentoo, Debian, Fedora, and Void Linux.

## [v0.6.4] - 2026-10-21

### Added
- Multi-level recipe trees via CHLD descriptors (WP635/WP660): lifts the flat
  file size limit (128 GiB stream cap) to 64 PiB by organizing segments into
  4 GiB child recipes referenced by top-level descriptors. Small files remain
  byte-identical to flat recipes.
- Optical media containerpack `iso9660.codecpack` (WP636): supports ISO9660,
  Joliet, and UDF Bridge media with seekable MRMP partition maps and full member
  extraction.
- Windows Imaging Format containerpack `wim.codecpack` (WP637): extracts
  unmodified resource streams and enables cross-WIM resource deduplication.
- Containerpack streaming admission (WP641): containers larger than host RAM
  stream via ranged pin and private mmap without full-file heap allocations.
- Storage domain encapsulation (WP651 slice 1): introduces `src/core/vol_storage.h`
  and moves DEVT/multidev fields behind accessor APIs.
- Block 0 static assertion grid & layout test (WP650): guarantees compile-time
  offsets for RT30, SPT0, SPN0, and PCK0 descriptors.

### Fixed
- FUSE on-demand writeback stall (WP626): 1Hz drain yields to active foreground
  write bursts, eliminating D-state stalls during systemd journal flushes and shutdown.
- Read path thread pool safety on EAGAIN (WP657): checks `pthread_create` return
  and pre-initializes thread handles to prevent joining stack garbage or silent
  zero-filled read errors.
- Sweep stack buffer length bound (WP658): explicitly bounds segment entry length
  against stack destination buffer before decoding.
- Savepoint broken extent containment (WP632): torn frame headers prevent premature
  reclamation of live blocks.
- E2E administrative tool discovery (WP655): resolves mkfs.* and losetup from
  system sbin paths under unprivileged runner environments.

## [v0.6.3] - 2026-10-12

### Added
- Sweep-lane retire-on-fence (WP612): offline sweep lanes, the dedupe
  loser loop and the migrate move commit route superseded frees through
  `vol_retire_pbas` / `vol_release_superseded_blob` (the write-path WP607
  shape); the drain runs at the covering fence. Proven by the documented
  one-sweep savepoint lag pair (pin on sweep #1, discharge on #2).
- v3 content-cut recovery path (WP613): torn data segments are detected
  (segment probe in the recipe audit, `segment-torn` ledger), proposed
  (`invf-fsck --cut --dry-run`) and explicitly repaired (`--cut` prefix
  rewrite through the delta/fence path with byte-exact verify).
  Uncuttable files stay EIO; no silent healing, ever.

### Fixed
- CI gentoo ISO job: finished the stage3 pin bump (guest 20261004 ->
  20261011 with the full sha512); the half-bumped pin failed every run
  in phase 1.

## [v0.6.2] - 2026-10-12

### Changed
- `install` defaults to the release bundle (`.ivpack`, tarball fallback);
  raw-tree sources are now opt-in via `install --fetch-source` (dev/audit:
  manifests + helper sources, no binaries -- a C pack installed that way
  does not run).
- Pack manager renamed `invfs-pack` -> `invf-pack` (one family prefix).
  Clean break, no compat shim (v0.x): update scripts. Side effect fixed:
  the old name silently dropped the manager from every install.sh-driven
  package (deb/rpm/Arch/tarball installs had no pack manager at all).
- `meta_probe` (mutating debug probe) no longer ships in the release
  tarball/packages; e2e still builds it for its suites.

## [v0.6.1] - 2026-10-12

Pack registry fetch (WP608) + per-distro release pipeline.

### Added
- `invfs-pack` fetches packs from the registry (WP608): raw-tree mode
  (`install <name>[@<version>]` via the registry index), source-tarball
  release mode, and `.ivpack` mode (prefers `.ivpack` bundles from registry
  releases, loud fallback to tarballs). Same sha256 + WP203 signature gate
  on every path (bad refuses, missing prompts); no-shell curl/tar/unzip
  (fork+execvp); SIGPIPE-safe list output. Registry companion: v1.1.0
  publishes 14 `.ivpack` assets (9 with lib/.so, helpers as fallback).
- Release workflow (`.github/workflows/release.yml`, tag-triggered):
  tarball + .deb + Arch pkg + .rpm + published GitHub release.
  `bootstrap.sh` attached as the README one-liner entry point.

### Fixed
- Test harnesses (`invf-arctest`, `invf-blkio_test`) no longer ship in the
  release tarball or .deb.
- Restored the source-build `packaging/invfs.spec` after an accidental
  overwrite (history: 76f616b clobbered, e35447d restored).
- Merge with conflict markers briefly pushed to main (60db71b); reverted
  (737f3dc) and relanded cleanly (e7d7749). Process note: `git status`
  exits 0 on conflicts -- merge exit codes must be checked explicitly.
- Soak leg4 silent-MISMATCH under seal: second occurrence logged
  (INCIDENTS.md); soak now stages failure artifacts for dissection.

## [v0.6.0-post] — everything below shipped in the v0.6.0 tag (notes merged post-tag)

### Added
- Native v3 seal parity (WP201, par2-inspired, no byte-compat): per-chunk
  Reed-Solomon groups + footer written last; `--seal [5|10|20|25]`, `--unseal`.
- Seal scrub / heal / policy (WP401-404): `--verify-seal` read-only drift report,
  explicit `--heal` rebuild from parity, `--stale-mode` gating auto-reseal,
  incremental re-seal of dirty groups only.
- Sweep `migrate` stage (WP601): defrag relocation of fragmented live segments
  into consolidated extents, plus explicit recompress.
- Delta group-commit barrier batching (WP602); staged rewrite ahead of
  post-failure fences (WP605); tombstone pads for doomed spans, rename abort
  compensation, fence-before-ack (WP606); retire-on-fence for superseded frees,
  op-abort doom, heal-before-every-barrier (WP607).
- Unlink rolls back the namespace when reclaim fails (WP604); TAR lane batch
  durability fencing across members (WP603).
- Pack signatures: vendored ed25519, signature gate on install (WP203).

### Changed
- Soak/flakey legs accept proven-exhausted verdicts where chaos wins (WP502/503
  + gates); e2e-full re-enabled in CI with fuzz, usr1-savepoint,
  fuse-sweep-thread and ext4fs unskipped (fixed by WP301/302/305).
- `invf-verify` tolerates a larger backing file, refuses only truncation.

### Fixed
- fsck detects row/recipe incoherence (WP303); sweep remap put-failure guard
  regression test (WP304); fuzz bitflip `--seal-every` runs exactly once (WP301).

## [v0.6.0] - 2026-10-08

Crash-consistency hardening release.

### Added
- Durability contract: fsync on v3 + close barrier (WP80; see
  `docs/adr/ADR-009-durability-contract.md`) — acknowledged writes are
  durable, failures leave the pre-call state, never a torn prefix.
- SPT0 savepoint capture wired into both sweep paths (WP77); every sweep
  (offline, watermark, `kill -USR1`, xattr) arms a rollback window.
- Sweep parity on v3 (WP78): text PPMd + binary ZSTD/BCJ batching, restored
  transcode/codecpack lanes; PNGR lane transcodes (WP91).
- xattr security namespaces + permission matrix (WP82).
- Every C containerpack as a versioned `.ivpack`/`.so` plugin (WP71); qcow2
  pack emits the full guest disk image (WP100); zlib-qcow2 e2e coverage (WP107).
- Two-device durability: tier/RAW-mirror indexes durable on Meta-v3 (WP98),
  commit protocol + DEVT `sync_seq` advance with stale-mirror reporting (WP99).
- Codecpack retry: a zero-scoring pack is retried after the text lane and
  exe carve (WP103).

### Fixed
- SPT0 P0: rollback could publish a recipe onto reused blocks (WP96).
- ext4fs/ntfs TEXT{PPMd} expectations (WP90); DEFER_ENOSPC gate +
  INVFS_PROFILE contract, four masked e2e failures unbroken (WP106).
- Test isolation per-command in a mount namespace (WP104); no hardcoded
  host-owned values in tests (WP105).

## [v0.5.0] - 2026-09-22

### Summary
Major release establishing **Meta-v3** as the primary, default filesystem format with B+ tree base metadata, append-only Delta Log, concurrent lock-free metadata reads, and complete retirement of legacy v2 metadata mechanisms.

### Added
- **Meta-v3 Core Architecture:**
  - Double-slot descriptor (`RT30`) at offset `0x9D0` pointing to dual atomic root slots.
  - Asymmetric B+ tree base tier with 4096-byte nodes (nodes 1..64 pinned, dynamic growth).
  - High-performance, append-only circular Delta Log (`DL30`) for low-latency writes and metadata mutations.
  - Background asynchronous fold mechanism (`vol_v3_fold`) merging delta mutations into the base B+ tree.
  - Savepoint generation engine (`SPT0`) enabling consistent transaction rollback (`invf-rollback`).
- **v3 POSIX & Linux Rootfs Support (WP-M24):**
  - Full symlink support: symlink targets stored in content-addressed BLAKE3 recipe store with transparent resolution via `vol_get_meta` and `readlink`.
  - Special device support: `mknod` support for FIFO, SOCK, CHR, and BLK devices with preserved `rdev` and mode attributes.
  - FUSE integration: accurate `st_rdev` propagation in `getattr`.
- **Id-Keyed Sweep Publication (WP-M23):**
  - Inode-id-keyed sweep updates (`vol_v3_publish_blob_inode`) eliminating root collision risks for nested directories.
  - Sweep active session protection (`vol_write_active_id`) preventing write/sweep race conditions.
  - Manual and daemon sweep support on v3 (`vol_sweep_file`).
- **Thread-Safety & Concurrent I/O:**
  - Thread-safe, position-explicit I/O (`vmux_pread`, `vmux_pwrite`, `io_pread`, `io_pwrite`) across active metadata and data read/write paths.
  - Concurrency validation suite (`concurrency_test`) running 6.4M+ concurrent lock-free operations alongside background folds.
- **CI & Validation:**
  - Automated GitHub Actions workflow (`.github/workflows/engine-ci.yml`) running builds, unit tests, and e2e test suites.
  - Comprehensive unit test suites for v3 symlinks (`symlink_v3_test`), v3 sweep (`sweep_v3_test`), delta log (`delta_test`), and btree (`btree_test`).

### Changed
- `invf-mkfs` creates Meta-v3 volumes by default.
- Deprecated legacy `INVFS_V2=1` format flag with explicit rejection.
- Path resolution and directory iteration in `invf-verify --deep` and `invf-sweep` modernized to single-pass hierarchical `vol_v3_walk` (O(n) runtime).
- `vol_sweep_one_v3` memory usage bounded by `INVFS_SWEEP_MAX_FILE` (256 MiB default cap).

### Removed
- Legacy v2 INOD record scan, INO2 metadata extents, and mapper machinery.

---

## [v0.4.0] - 2026-09-20

### Added
- Experimental Meta-v3 engine prototype and base B+ tree implementation.
- Multi-device volume support (dev0 metadata/RAW + dev1 Shadow).
- Initial delta recording and segment layout.
