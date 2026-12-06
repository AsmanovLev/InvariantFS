# InvariantFS — native Linux build (incremental).
# This Makefile is the ONLY build system: every object list derives from
# $(CORE), so a new core module cannot silently go missing. `make` builds
# everything, `make invf-fuse` one target.
CC      ?= gcc
SRC     := src
OUT     := bin
OBJ     := build/obj
# The NEAREST TAG, verbatim -- never `sed 's/-.*//'` on `git describe` output.
# That cut at the first hyphen, so a pre-release tag `v0.7.0-rc1` became
# `v0.7.0`: `make release` then named the artifact after a final release that
# does not exist while PKGBUILD/spec/ebuild still looked for the previous one
# -- the same "No such file or directory" that cost three red packaging runs
# on 2026-11-27. `--abbrev=0` answers the tag itself at any distance; the
# `--always` form stays only as the no-tags-in-this-repo fallback.
VERSION_GIT := $(shell git describe --tags --abbrev=0 2>/dev/null || git describe --always --tags 2>/dev/null)
# A build from a SOURCE TARBALL has no .git -- and a tarball build is exactly
# what the Debian/Arch/Gentoo/Void recipes do, so `git describe` answers
# nothing. The old `|| echo unknown` never fired (the pipeline's status is
# sed's, which is 0), so VERSION was empty, the -D below defined
# INVFS_VERSION_STRING as "", and that DEFEATED the #ifndef fallback in
# src/core/invarifs.h:18 -- producing a binary that reports
# "version  (build ...)" with no version at all. Fall back to that header's
# own value instead, which is the canonical one.
VERSION := $(if $(VERSION_GIT),$(VERSION_GIT),$(shell sed -n 's/^#define INVFS_VERSION_STRING "\(.*\)"/\1/p' $(SRC)/core/invarifs.h | head -1))
# Reproducible builds: the date stamped into binaries comes from the
# commit hash, not the wall clock. SOURCE_DATE_EPOCH wins when set
# (the distro/CI convention); otherwise the current commit's timestamp
# is used, so the same commit always builds the same bytes; wall clock
# is the last resort (dirty tree with no git).
EPOCH_DEFAULT := $(shell git log -1 --format=%ct 2>/dev/null)
SOURCE_DATE_EPOCH ?= $(EPOCH_DEFAULT)
ifeq ($(strip $(SOURCE_DATE_EPOCH)),)
BUILD_DATE := $(shell date '+%Y-%m-%d')
else
BUILD_DATE := $(shell date -u -d '@$(SOURCE_DATE_EPOCH)' '+%Y-%m-%d')
endif
AUTHOR_NAME := Lev_Asmanov
AUTHOR_EMAIL := asmanovlev@gmail.com
LICENSE := GPL-2.0-only

# Sources live in per-role subdirs under $(SRC); objects stay flat in $(OBJ)
# (basenames are unique across subdirs, and tools/test-*.sh link lines use
# $(OBJ)/<basename>.o).
SRCDIRS := $(SRC)/core $(SRC)/codecs $(SRC)/recipes $(SRC)/cli $(SRC)/vendor7z $(SRC)/legacy
vpath %.c $(SRCDIRS)

# Optimisation level is a variable, so -O2 and -O3 can be built side by side and
# measured instead of argued about: `make OPT=-O3 OUT=bin-o3 OBJ=build/obj-o3`.
# It stays -O2 by default, and that is now a MEASURED choice rather than inertia.
# 79 MiB / 356 files (sources + shared libraries + binaries + 4 MiB urandom),
# medians of 3 runs, both builds producing the same result (359 of 360 inodes ok,
# 0 corrupt):
#
#                        -O2        -O3
#   import               257 ms     296 ms
#   sweep (codecs)     26.1 s      33.4 s     <-- -O3 is 28% SLOWER
#   --deep (decode)      1481 ms    1745 ms
#   .text, 6 tools       5.89 MB    7.48 MB   (+27%)
#
# -O3 inlines and vectorises the codec loops until the code stops fitting the
# i-cache, and the work being optimised is not arithmetic. On an 11 MiB tree the
# two are identical, which is what made the naive benchmark look like a tie.
# Also: a flag change is a change to generated code in a filesystem, and the last
# layout-dependent defect in this tree (vol_spt0) produced EIO under one flag set
# and a healthy volume under another.
# Full reasoning + protocol: impl_docs/BENCH-OPTIMISATION.md; re-measure with
# tools/bench-opt.sh (it fails if the variants do not produce the same result).
OPT     ?= -O2
CFLAGS  := -std=gnu11 $(OPT) -Wall -MMD -MP -I$(SRC) $(addprefix -I,$(SRCDIRS)) -pthread \
           -include $(SRC)/core/glibc_compat.h \
           -DINVFS_EMBED_FLACX -DMINIZ_NO_ZLIB_APIS \
           -DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512 \
           -DINVFS_VERSION_STRING=\"$(VERSION)\" \
           -DINVFS_BUILD_DATE=\"$(BUILD_DATE)\" \
           -DINVFS_AUTHOR_NAME=\"$(AUTHOR_NAME)\" \
           -DINVFS_LICENSE=\"$(LICENSE)\"
# ThreadSanitizer build: `make TSAN=1 OUT=bin-tsan OBJ=build/obj-tsan`.
#
# The engine is threaded (sweep lanes, the FUSE daemon's workers) and has ~185
# mutex sites with nothing that verifies their order. The kernel filesystems get
# `lockdep` for that; a userspace daemon gets nothing unless it is built with a
# thread checker. TSan is the closest equivalent: it reports lock-order
# inversions (deadlock risk) and unsynchronised access at run time.
#
# Appended to CFLAGS, which the Makefile also passes to the LINK line, so the
# runtime is linked without a separate LDFLAGS variable. OUT/OBJ are separate on
# purpose: a TSan build must not overwrite the binaries the tests use.
# The flags go in their own variable because a SECOND link path needs them: the
# codecpack .so rules use PLUGIN_CFLAGS and link $(STOCK_ZLIB_O), which is built
# with $(CFLAGS) -- so a TSan build produced instrumented objects and an
# uninstrumented shared object, i.e. "undefined reference to __tsan_read4" from
# src/zlib/trees.c at plugin-so time (2026-11-25).
TSAN_FLAGS :=
ifeq ($(TSAN),1)
TSAN_FLAGS := -fsanitize=thread -fno-omit-frame-pointer -g -O1
CFLAGS     += $(TSAN_FLAGS)
endif
# Sanitizer build for memory and undefined behaviour:
# `make SAN=address,undefined OUT=bin-san OBJ=build/obj-san`.
#
# Why this exists as its own knob and not as a command-line override: passing
# `CFLAGS="-fsanitize=address ..."` on the command line REPLACES the file's
# CFLAGS, which carries every -I flag in this tree, and the build dies in
# /usr/include/zconf.h with "conflicting type qualifiers for 'voidpc'". Two runs
# were spent on that before the knob existed.
#
# The case that made it necessary: a volume built by bin/invf-orphan_test lists
# its directory under a CORRUPT_DEBUG build and answers EIO under the normal one,
# on the same machine and compiler, while `make -B` reproduces the failure. A
# defect that flips with a build flag is the signature of an uninitialised or
# out-of-bounds read, and ASan/UBSan names it in one run instead of a week of
# bisecting flags.
SAN_FLAGS :=
ifneq ($(strip $(SAN)),)
SAN_FLAGS := -fsanitize=$(SAN) -fno-omit-frame-pointer -g -O1
CFLAGS    += $(SAN_FLAGS)
endif
# gprof build: `make PROF=1 OUT=bin-prof OBJ=build/obj-prof`, then
# `bin-prof/invf-verify ...` writes gmon.out and `gprof bin-prof/invf-verify
# gmon.out` says where the time went. This exists because "the walk is slow"
# is not an answer: attributing 47 s of mount to a function needs a profile,
# not a bigger budget (2026-11-25).
ifeq ($(PROF),1)
CFLAGS  += -pg -g -O2 -fno-omit-frame-pointer
endif
LDLIBS  := -Wl,-l:libzstd.so.1 -lz -lpthread -ldl
STOCK_ZLIB_SRC := $(wildcard $(SRC)/zlib/*.c)
STOCK_ZLIB_O := $(patsubst $(SRC)/zlib/%.c,$(OBJ)/zlib_stock_%.o,$(STOCK_ZLIB_SRC))
FUSE_CFLAGS := $(shell pkg-config --cflags fuse3)
FUSE_LIBS   := $(shell pkg-config --libs fuse3)
FUSE_STATIC_A := $(wildcard $(shell pkg-config --variable=libdir fuse3 2>/dev/null)/libfuse3.a /usr/lib/libfuse3.a /usr/lib64/libfuse3.a /usr/lib/*-linux-gnu/libfuse3.a)
ifneq ($(strip $(FUSE_STATIC_A)),)
FUSE_DAEMON_LIBS := $(firstword $(FUSE_STATIC_A)) -lpthread -ldl
else
FUSE_DAEMON_LIBS := $(FUSE_LIBS)
endif

CORE    := volume vol_format vol_cpack vol_cpack_hostio helper_exec ivpack_loader tool_scratch vol_plugin_client vol_plugin_inproc pack_sig vol_png vol_seal vol_repair \
           vol_resize vol_fsck vol_crash vol_exer vol_dedupe vol_recshare vol_reflink vol_textzone vol_cut \
            vol_heat vol_sweep vol_migrate vol_read vol_write vol_records vol_ast \
            vol_dirs vol_tier vol_meta_merge vol_metabuf vol_btree vol_delta \
            vol_fold vol_reclaim vol_spt0 vol_anchor vol_walk \
            arc crc32c lz4 flacx tarx pngx blkio miniz blake3 blake3_dispatch blake3_portable ppmd8 ppmd8enc ppmd8dec ppmd_codec codec bcj_x86 rs deflate_repro ed25519 glibc_compat \
            deflate_backend_system deflate_backend_stock
CORE_O  := $(addprefix $(OBJ)/,$(addsuffix .o,$(CORE))) $(STOCK_ZLIB_O)

# --- PERF_PROFILING (src/core/perf_counters.c) ------------------------------
# Build with:  make PERF=1
#
# Counters only, no behaviour change. perf_counters.o is linked ONLY under
# this flag, because it defines the counter array and the dump; without the
# array, every INVFS_PERF_ADD() in volume.c and blkio.c would be a link error.
# With PERF unset the macros expand to ((void)0) and neither the array nor the
# dump code is in the binary at all -- which is the point of a compile flag over
# an env-gated one: the binary you measure is the binary you ship.
#
# Deliberately NOT named INVFS_PROFILE: that env var is taken, in volume.c:1298,
# by the WP16b codec profile (fast|balanced|dense|archive) which selects the
# sweep's ZSTD level.
ifdef PERF
CFLAGS  += -DPERF_PROFILING
CORE_O  += $(OBJ)/perf_counters.o
endif
$(OBJ)/perf_counters.o: $(SRC)/core/perf_counters.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

# Switching PERF on/off changes CFLAGS, and this Makefile does not track
# CFLAGS as a prerequisite -- so a `make PERF=1` followed by a plain `make`
# links PERF-built objects against a non-PERF link line and dies with
#
#     undefined reference to `invfs_perf_counters'
#
# which reads like a source bug and is not one. The stamp makes the flag
# change force the rebuild that actually reflects it. Cost is one file and a
# rebuild the first time PERF is toggled; benefit is never again mistaking a
# stale object for a compile error.
# A NORMAL prerequisite, not an order-only one: an order-only prereq (written
# `| stamp`) is never consulted when deciding whether a target is stale, which
# is the whole point of order-only -- so the first attempt at this fix created
# the stamp, made it newer than volume.o, and still did not rebuild. The stamp
# is also created at PARSE time via $(shell ...), so it exists before any
# staleness comparison happens.
PERF_STAMP := $(OBJ)/.perf-$(if $(PERF),1,0)
$(shell mkdir -p $(OBJ); [ -f $(PERF_STAMP) ] || touch $(PERF_STAMP))
$(CORE_O) $(OBJ)/volume.o $(OBJ)/blkio.o: $(PERF_STAMP)

# --- CORRUPT_DEBUG (sweep-time corruption tracing) --------------------------
# Build with:  make CORRUPT_DEBUG=1
#
# Every block alloc/free is logged with the stage tag in force on that
# thread, so a corrupt recipe PBA greps back to the stage that freed or
# handed it out. Adds -g (the trace is for gdb post-mortems too) and keeps
# -O2, so the traced binary still behaves like the shipped one -- but it
# is NOT the shipped binary: tracing changes timing, and this flag must
# never be set in CI. Off by default: zero footprint (see volume.h).
# The stamp forces the rebuild that reflects a flag toggle, same mechanism
# as PERF_STAMP above. Call sites live in CORE (volume.c) and in two
# non-core objects (invf-sweep, fuse_fs), so all three are stamped: a
# flagged caller against an unflagged volume.o would die at the link with
# "undefined reference to `invfs_cd_set_tag'", which reads like a source
# bug and is not one.
ifdef CORRUPT_DEBUG
CFLAGS  += -DINVFS_CORRUPT_DEBUG -g
endif
CD_STAMP := $(OBJ)/.cd-$(if $(CORRUPT_DEBUG),1,0)
$(shell mkdir -p $(OBJ); [ -f $(CD_STAMP) ] || touch $(CD_STAMP))
$(CORE_O) $(OBJ)/invf-sweep.o $(OBJ)/fuse_fs.o: $(CD_STAMP)
B3      := blake3 blake3_dispatch blake3_portable

# Canonical core object list for the e2e helper link lines in tools/test-*.sh.
# Emitted by `all` so it can never go stale against $(CORE). Kept as a list of
# individual .o files (NOT a .a archive) so link order does not matter.
# The default path is what thirty-five suites read literally
# ($REPO/build/core_objs.txt), so it stays. A build with a different OBJ (the
# TSan and gprof ones) must NOT write that file: it lists the objects of the last
# build, so a `make TSAN=1 OBJ=build/obj-tsan` would leave every later suite
# linking instrumented objects with a plain gcc -- "undefined reference to
# __tsan_read4" from src/zlib (seen locally 2026-11-25, and the same shape as the
# CI failure in the tsan job, one layer down).
CORE_OBJS_FILE := $(if $(filter build/obj,$(OBJ)),build/core_objs.txt,$(OBJ)/core_objs.txt)

# WP101: hermetic unit-suite env, applied per recipe line (see `test:`).
# Unset in production: pack_scan_all() scanning /usr/lib/invfs/codecpacks
# is the deployed behaviour.
#
# WP214: ...and /sbin on PATH. mkfs.ext4, e2fsck, debugfs, mkfs.xfs,
# mkfs.vfat, mkfs.ntfs, losetup and mkfs.btrfs all live in /sbin, which is on
# root's PATH and on NOBODY ELSE'S. So every filesystem-suite gate in `make
# test` and `make e2e` -- test-ext4fs, test-xfs, test-fatfs, test-ntfs,
# test-vdi, test-resize, test-multidev -- could not find its own tools for an
# ordinary developer, and reported the missing tool as a failure rather than
# as a missing capability. Found by running `make e2e` as a normal user: the
# sweep died three times on capability gaps that were installed the whole time,
# and the diagnosis was four rounds of installing packages before someone
# checked `command -v mkfs.ext4`.
#
# APPENDED, not prepended: a developer's own PATH keeps priority, so this
# adds what is missing rather than overriding a deliberate choice. A /sbin
# that does not exist is harmless in a PATH search.
override TESTENV := INVFS_LAZY_RECLAIM=0 INVFS_RAW_MIRROR=1 INVFS_CODECPACKS_SYS=0 PATH="$(PATH):/sbin" $(TESTENV)

# WP104: run every unit-suite command in a private /tmp + /dev/shm (mount
# namespace, no root required, same shape as run-e2e.sh's ISOLATED mode).
# The unit binaries write to FIXED /tmp names and take their scratch dir
# from argv, and the recipe hands them /tmp -- which is shared with every
# worktree and every concurrent `make test`, and is a tmpfs on most hosts.
# A killed run therefore leaves residue the next run trips over. See
# tools/run-unit-isolated.sh for what this does and does NOT fix.
TESTISO := bash tools/run-unit-isolated.sh

# WP204: the scratch root the volume-building unit binaries get.
#
# It used to be /srv/bench/scratch, baked into this file at three recipe
# lines and into four test binaries as a compiled-in default. That
# directory is the AUTHOR's bench disk: it does not exist on a CI runner,
# on a container, or on any host that is not that one box, so four unit
# suites failed with "mkfs failed" / "Permission denied" before running a
# single check -- on this host, and on the project's own GitHub workflow,
# which is `make test` with no /srv at all.
#
# /tmp is what the surrounding recipes already pass (and TESTISO gives each
# command a private tmpfs there anyway, which is exactly the property the
# unit tier wants). An author who keeps volumes on a real disk sets
# INVFS_UNIT_SCRATCH; nothing else has to change.
UNIT_SCRATCH ?= $(if $(INVFS_UNIT_SCRATCH),$(INVFS_UNIT_SCRATCH),/tmp)
# wp/dirs-free-before-publish needs cross-process state, and $(TESTISO) gives
# every command a private /tmp. build/ is gitignored and per-worktree.
FRB_T := $(CURDIR)/build/frbtest
# WP610 (handler doom verdict) needs the same cross-process property: one
# process per fault leg, shared image under build/. See HD_T legs below.
HD_T := $(CURDIR)/build/hdtest

TOOLS   := invf-mkfs invf-verify invf-fsck invf-cp invf-cat invf-ls invf-stat \
           invf-zip invf-fuse invf-import invf-convert invf-sweep invf-fold invf-concat \
           invf-stats invf-verbatim invf-reconsolidate invf-resize invf-rollback invf-pack invf-absorb \
           invf-vnode invf-plugin-host

# Declared FIRST so it stays the default goal: make uses the first target in
# the file, and the PERF_PROFILING rules below (line ~69) would otherwise
# become the default -- `make` then built exactly one object and exited 0,
# which is what broke `make && make helpers` in CI.
.DEFAULT_GOAL := all

all: $(TOOLS:%=$(OUT)/%) $(CORE_OBJS_FILE)

$(CORE_OBJS_FILE): $(CORE_O) | $(OBJ)
	@printf '%s\n' $(CORE_O) > $@

$(OBJ):
	mkdir -p $@

# WP114: $(OUT) is where every binary is LINKED, and unlike $(OBJ) it had
# no rule at all -- so a build in a tree that had no bin/ yet died with
# "ld: cannot open output file bin/invf-mkfs". It only ever worked because
# every developer's tree already had a bin/ in it. That is why
# `dpkg-buildpackage` (which builds from a pristine source package, so
# there is no bin/ yet) could not build at all.
$(OUT):
	mkdir -p $@

# Several test binaries #include a .c file rather than linking it --
# acl_eio_test.c and its descendants include fuse_fs.c, so make would have no
# dependency edge from the test's object to that file and an edit to it would
# leave the binary stale. That is not hypothetical: the mtime guard inside
# those binaries caught it, and `make test` failed with the binary refusing to
# measure. Every source and header under src/ is a prerequisite, which is blunt
# but never wrong -- a rebuild that was not needed costs a second, and a build
# that was needed and did not happen costs an afternoon of measuring the wrong
# tree.
SRC_ALL := $(shell find $(SRC) -name '*.c' -o -name '*.h' 2>/dev/null)

$(OBJ)/%.o: %.c $(SRC_ALL) | $(OBJ)
	$(CC) $(CFLAGS) $(if $($(basename $*)_FUSE),$(FUSE_CFLAGS)) -c -o $@ $<

$(OBJ)/deflate_repro.o: $(SRC)/codecs/deflate_repro.c $(SRC)/codecs/deflate_backend.h $(SRC)/codecs/deflate_repro.h | $(OBJ)
	$(CC) $(CFLAGS) -fPIC -c -o $@ $<

$(OBJ)/zlib_stock_%.o: $(SRC)/zlib/%.c | $(OBJ)
	$(CC) $(CFLAGS) -I$(SRC)/zlib -DZ_PREFIX -fPIC -c -o $@ $<

$(OBJ)/deflate_backend_system.o: $(SRC)/codecs/deflate_backend_zlib.c $(SRC)/codecs/deflate_backend.h $(SRC)/codecs/deflate_repro.h | $(OBJ)
	$(CC) $(CFLAGS) -DINVFS_BACKEND_ENGINE=INVFS_DEFLATE_ENGINE_ZLIB_SYSTEM -DINVFS_BACKEND_SYM=invfs_deflate_backend_system -fPIC -c -o $@ $<

$(OBJ)/deflate_backend_stock.o: $(SRC)/codecs/deflate_backend_zlib.c $(SRC)/codecs/deflate_backend.h $(SRC)/codecs/deflate_repro.h | $(OBJ)
	$(CC) $(CFLAGS) -I$(SRC)/zlib -DZ_PREFIX -DINVFS_BACKEND_ENGINE=INVFS_DEFLATE_ENGINE_ZLIB_STOCK -DINVFS_BACKEND_SYM=invfs_deflate_backend_stock -fPIC -c -o $@ $<

# tools that embed their own miniz copy must not double-link ours:
# zip.c includes miniz internally, so it links without $(OBJ)/miniz.o
MINIZLESS := $(filter-out miniz.o,$(notdir $(CORE_O)))

# Sources that call FUSE entry points (fuse_new, fuse_main, fuse_session, ...)
# need BOTH $(FUSE_CFLAGS) to compile and $(FUSE_LIBS) to link. A source that
# uses them and appears only in CLI_MAINS gets the generic TOOL_RULE, which
# passes no libraries -- so the whole build succeeds and then THAT one binary
# fails at the link with "undefined reference to `fuse_new'". It has now
# happened in two consecutive CI rounds (readdir_error_test, then
# acl_eio_test), so it is fixed here for the class rather than file by file.
FUSE_LINKED := acl_eio_test acl_inherit_test chmod_acl_write_test \
               meta_clobber_test otrunc_test table_sync_evict_test \
               walk_status_fuse_test sweep_refuse_fuse_test

# TOOL_RULE and the object pattern rule both read <name>_FUSE, so adding a
# FUSE-using test is one line in this list rather than a bespoke rule that
# would collide with the one CLI_MAINS already generated for it.
$(foreach t,$(FUSE_LINKED),$(eval $(t)_FUSE = 1))

define TOOL_RULE
$(OUT)/invf-$(1): $$(OBJ)/$(1).o $$($(1)_EXTRA) $(CORE_O) | $(OUT)
	$$(CC) $$(CFLAGS) $$(if $$($(1)_FUSE),$$(FUSE_CFLAGS)) -o $$@ $$< $$($(1)_EXTRA) $$(CORE_O) $$(LDLIBS) $$(if $$($(1)_FUSE),$$(FUSE_LIBS))
endef

# CLI tools (main in src/cli/<name>.c)
CLI_MAINS := verify fsck cp cat concat ls why dedupe_sim arctest blkio_test resize \
             metabuf_test btree_test btree_repair_test vnode overlay_test fold_test concurrency_test \
             sweep_test sweep_orig_len_test sweep_collect_test symlink_test large_file_test dedupe_test deflate_repro_test window_test \
             read_parallel_bitexact_test arc_concurrency_test \
             nlink_test recipe_fsck_test doubleown_test contentcut_test cpack_guard_test orphan_test rt_slot_test anchor_test \
             fsck_rootslot_test batch_owner_test plugin_host_test plugin_mt_test rs_stability_test seal_test \
             fsck_liveness_test scratch_policy_test v2rb_rollback_test keycmp_test \
             lane_release_test pbaref_test v2_open_test recipe_tree_test chld_producer_test \
             sweep_publish_rollback_test \
             rollback_symlink_test \
             sibling_retire_test tar_cap_test entry_v3_test fold_delta_read_test \
             tz_reg_collapse_test \
             spn_walk_tear_test spn_broken_extent_test \
             reclaim_reader_epoch_test dedupe_symlink_test dirs_free_before_publish_test \
             stat_counts_test acl_eio_test acl_inherit_test meta_clobber_test spn_skip_recipe_test \
             touched_domain_test \
             walk_status_test walk_status_fuse_test sweep_refuse_fuse_test no_v2_surface_test \
             heat_walk_test no_ckp0_surface_test noautopack_test \
table_sync_evict_test write_create_path_test tz_registry_test \
otrunc_test sib_walk_test chmod_acl_write_test bang_name_test sweep_bang_test \
read_named_test sweep_report_bang_test sweep_tree_bang_test \
crc32c_test handler_doom_test concat_reflink_test fold_mt_test
# WP-ABSORB: mkfs is the only tool that links the absorb module (a niche
# in-place adoption; see src/cli/absorb.h). It is defined explicitly rather than
# from CLI_MAINS, and the extra object travels in mkfs_EXTRA so the shared rule
# can see it as both a prerequisite and an input to the link.
mkfs_EXTRA := $(OBJ)/absorb.o
$(eval $(call TOOL_RULE,mkfs))

# invf-absorb: the tool half. Same module, different main (src/cli/absorb_cli.c),
# so it needs a rule of its own rather than a TOOL_RULE (which would look for
# src/cli/absorb.c, and that file is the module).
$(OUT)/invf-absorb: $(OBJ)/absorb_cli.o $(OBJ)/absorb.o $(CORE_O) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(OBJ)/absorb_cli.o $(OBJ)/absorb.o $(CORE_O) $(LDLIBS)

$(foreach t,$(CLI_MAINS),$(eval $(call TOOL_RULE,$(t),)))

# reclaim_reader_epoch_test was, for one commit, a red control that built but
# did not run: it is the deterministic control for the base-reclaim-vs-reader
# race, and vol_reclaim_drain waited on a count nothing incremented. That
# defect is fixed (wp/reclaim-blocking-drain), so it is in the run recipe
# below, next to fold_delta_read_test, which is the same interleave on the
# delta side.

# WP71: loads every containerpack .so through dlmopen/dlopen -> needs -ldl,
# and resolves tools/codecpacks/... relative to the repo root.
$(eval $(call TOOL_RULE,ivpack_packs_test,-ldl))

# WP625: in-process loader trust matrix (dlopen gates + hostile-.so
# probe legs + estimate routing). Needs -ldl, resolves the pilot .so
# relative to the repo root like ivpack_packs_test.
$(eval $(call TOOL_RULE,dlopen_trust_test,-ldl))

# WP203: pack signatures (src/cli/pack_sig.o) gate install; ed25519.o
# comes in through CORE_O above.
$(OUT)/invf-pack: $(OBJ)/pack.o $(CORE_O) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(OBJ)/pack.o $(CORE_O) $(LDLIBS)
$(OBJ)/pack.o: $(SRC)/cli/pack.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OBJ)/invf-zip.o: $(SRC)/recipes/zip.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<
$(OUT)/invf-zip: $(OBJ)/invf-zip.o $(filter-out $(OBJ)/miniz.o,$(CORE_O))
	$(CC) $(CFLAGS) -o $@ $< $(filter-out $(OBJ)/miniz.o,$(CORE_O)) $(LDLIBS)

# readdir_error_test calls fuse_new(), so it needs the FUSE cflags AND the FUSE
# libs. In CLI_MAINS it went through the generic TOOL_RULE, which passes no
# libs, so CI failed at the link with
#     readdir_error_test.c: undefined reference to `fuse_new'
# after the whole build had already succeeded. Own rules instead, mirroring the
# invf-fuse ones below.
# WP203: pack signatures v1. Unit round trip (keygen->sign->verify->
# tamper->refuse) plus the RFC 8032 vectors that pin the vendored
# ed25519, the malformed-sidecar corpus, and the install-gate matrix.
# Explicit rules (not CLI_MAINS): like readdir_error_test, the link needs
# pack_sig.o beside the test object, which TOOL_RULE cannot express.
$(OUT)/invf-pack_sign_test: $(OBJ)/pack_sign_test.o $(CORE_O) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(OBJ)/pack_sign_test.o $(CORE_O) $(LDLIBS)
$(OBJ)/pack_sign_test.o: src/cli/pack_sign_test.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<
$(OBJ)/pack_sig.o: src/cli/pack_sig.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OUT)/invf-readdir_error_test: $(OBJ)/readdir_error_test.o $(CORE_O) | $(OUT)
	$(CC) $(CFLAGS) $(FUSE_CFLAGS) -o $@ $< $(CORE_O) $(LDLIBS) $(FUSE_LIBS)
$(OBJ)/readdir_error_test.o: src/cli/readdir_error_test.c | $(OBJ)
	$(CC) $(CFLAGS) $(FUSE_CFLAGS) -c -o $@ $<

$(OUT)/invf-fuse: $(OBJ)/fuse_fs.o $(OBJ)/tmpstore.o $(CORE_O)
	$(CC) $(CFLAGS) $(FUSE_CFLAGS) -o $@ $< $(OBJ)/tmpstore.o $(CORE_O) $(LDLIBS) $(FUSE_DAEMON_LIBS)
$(OBJ)/fuse_fs.o: $(SRC)/cli/fuse_fs.c | $(OBJ)
	$(CC) $(CFLAGS) $(FUSE_CFLAGS) -c -o $@ $<
$(OBJ)/tmpstore.o: $(SRC)/cli/tmpstore.c | $(OBJ)
	$(CC) $(CFLAGS) $(FUSE_CFLAGS) -c -o $@ $<

$(OUT)/invf-import: $(OBJ)/invf-import.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $< $(CORE_O) $(LDLIBS)
$(OBJ)/invf-import.o: tools/invf-import.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

# invf-convert (WP-CONVERT-EXT4): the ext4 -> InvFS pipeline and its
# verification harness. One binary for both halves because the comparison is
# the deliverable, not an afterthought: `convert` cannot claim a result the
# same tool will not check.
# Links absorb.o for ONE reason: the pack resolver (sniff -> manifest -> command
# line) lives there and is shared with invf-absorb. convert used to spell out
# tools/codecpacks/ext4fs.codecpack and bin/ext4fs, which is why XFS could not be
# converted at all; two resolvers would drift the same way the retire map did.
$(OUT)/invf-convert: $(OBJ)/invf-convert.o $(OBJ)/absorb.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $(OBJ)/invf-convert.o $(OBJ)/absorb.o $(CORE_O) $(LDLIBS)
$(OBJ)/invf-convert.o: tools/invf-convert.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OUT)/invf-sweep: $(OBJ)/invf-sweep.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $< $(CORE_O) $(LDLIBS)
$(OBJ)/invf-sweep.o: tools/invf-sweep.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OUT)/invf-fold: $(OBJ)/invf-fold.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $< $(CORE_O) $(LDLIBS)
$(OBJ)/invf-fold.o: tools/invf-fold.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OUT)/invf-rollback: $(OBJ)/invf-rollback.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $< $(CORE_O) $(LDLIBS)
$(OBJ)/invf-rollback.o: tools/invf-rollback.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OUT)/invf-plugin-host: $(OBJ)/invf-plugin-host.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $< $(CORE_O) $(LDLIBS) -ldl
$(OBJ)/invf-plugin-host.o: tools/invf-plugin-host.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

# ---- ADR-007 containerpack plugins (.so) ----------------------------------
# Every C containerpack ships as BOTH a CLI helper (bin/<name>, built by its
# tools/test-<pack>.sh with cc -std=c11 -Wall -Wextra -Werror) and a shared
# object (lib<name>.so, -DIVPACK_SHARED_LIB) that invf-plugin-host dlmopen()s.
# Both come from the same .c, and the plugin glue is compiled into the CLI
# build too (unused there), so the two can never drift apart.
CPACKS      := qcow2 ext4fs fatfs ntfs rawdisk vdi xfs p7z iso9660 wim
PACKDIR      = tools/codecpacks/$(1).codecpack
PLUGIN_CFLAGS := -std=gnu11 $(OPT) -fPIC -shared -Wall -Wextra -Werror \
                 -I$(SRC)/include -I$(SRC)/codecs -DIVPACK_SHARED_LIB
# qcow2 links both repro backends; its own zlib calls use the bundled stock copy.
PLUGIN_CFLAGS += $(TSAN_FLAGS)
# A sanitizer build must instrument the shared objects too, and with a SHARED
# -fsanitize=address the packs need the runtime linked in: leave them
# uninstrumented and every later plugin test fails on an undefined
# __asan_* symbol from a stock zlib object built with $(CFLAGS) -- the same
# failure mode the TSAN note above records, so the same fix applies.
PLUGIN_CFLAGS += $(SAN_FLAGS)
PLUGIN_CFLAGS_qcow2 := $(PLUGIN_CFLAGS) -I$(SRC)/zlib -DZ_PREFIX
PLUGIN_EXTRA_qcow2 := $(OBJ)/deflate_repro.o $(OBJ)/deflate_backend_system.o \
                      $(OBJ)/deflate_backend_stock.o $(STOCK_ZLIB_O)

# WP113: a pack's LINK LIBRARIES come from its own manifest, `libs = -lz`,
# exactly as the registry's build-helpers.sh pack_libs() reads them
# (registry tools/build-helpers.sh:47). Before this, the .so rule hardcoded
# `-lz` for all eight packs, so the manifest field was dead here and a pack
# that gained a dependency was invisible to this repo's build -- the same
# class of bug as WP109, one layer up. The filter (flag-shaped tokens only,
# everything else reported and dropped) lives in tools/pack-libs.sh, which is
# also what `make print-libs-<pack>` runs, so there is exactly one reader.
PACK_LIBS = $(shell bash tools/pack-libs.sh $(call PACKDIR,$(1)))

define PLUGIN_SO_RULE
$(call PACKDIR,$(1))/lib$(1).so: $(call PACKDIR,$(1))/$(1).c $(call PACKDIR,$(1))/manifest $(SRC)/include/ivpack_api.h $(SRC)/include/ivpack_impl.h $(PLUGIN_EXTRA_$(1))
	$(CC) $(if $(PLUGIN_CFLAGS_$(1)),$(PLUGIN_CFLAGS_$(1)),$(PLUGIN_CFLAGS)) -o $$@ $$< $(PLUGIN_EXTRA_$(1)) -ldl $(call PACK_LIBS,$(1))
endef
$(foreach p,$(CPACKS),$(eval $(call PLUGIN_SO_RULE,$(p))))

PLUGIN_SO := $(foreach p,$(CPACKS),$(call PACKDIR,$(p))/lib$(p).so)
# WP615: jxlest doubles as a .so plugin (libjxlest.so) from the same .c,
# the same no-drift shape as the CPACKS rule above (the glue is compiled
# into both builds; main() is dropped under -DIVPACK_SHARED_LIB). It is
# NOT in CPACKS: that list drives bin/<pack> from <pack>.c for packs with a
# manifest `type =` key and container verbs, while jxl is an estimate-only
# codecpack (source jxlest.c, helper bin/jxlest, no `type` key, container
# verbs decline). The filenames differ, so the rule is written out
# explicitly rather than forced through the $(1) pattern; flags and libs
# stay the single sources they are for the others (PLUGIN_CFLAGS above,
# PACK_LIBS jxl from its own manifest -- never hardcoded here). jxlest is
# libc-only, so it needs no own PLUGIN_CFLAGS_jxl.
JXLEST_SO := tools/codecpacks/jxl.codecpack/libjxlest.so
$(JXLEST_SO): tools/codecpacks/jxl.codecpack/jxlest.c tools/codecpacks/jxl.codecpack/manifest $(SRC)/include/ivpack_api.h $(SRC)/include/ivpack_impl.h
	$(CC) $(PLUGIN_CFLAGS) -o $@ $< -ldl $(call PACK_LIBS,jxl)
plugin-so: $(PLUGIN_SO) $(JXLEST_SO)

# WP113: the CLI half of every containerpack -- bin/<name>, the helper the
# pack's own manifest argv names and that each tools/test-<pack>.sh builds
# for itself with a hand-written `cc -std=c11 -O2 -Wall -Wextra -Werror` line.
# Built here too, from the same manifest `libs`, so a pack's link needs are
# declared once and the harnesses can ask for them (`print-libs-%`).
HELPER_CFLAGS := -std=c11 -O2 -Wall -Wextra -Werror
HELPER_CFLAGS_qcow2 := $(HELPER_CFLAGS) -I$(SRC)/codecs -I$(SRC)/zlib -DZ_PREFIX
define HELPER_RULE
$(call PACKDIR,$(1))/bin/$(1): $(call PACKDIR,$(1))/$(1).c $(call PACKDIR,$(1))/manifest $(PLUGIN_EXTRA_$(1))
	@mkdir -p $$(dir $$@)
	$(CC) $(if $(HELPER_CFLAGS_$(1)),$(HELPER_CFLAGS_$(1)),$(HELPER_CFLAGS)) -o $$@ $$< $(PLUGIN_EXTRA_$(1)) $(call PACK_LIBS,$(1))
endef
$(foreach p,$(CPACKS),$(eval $(call HELPER_RULE,$(p))))
$(call PACKDIR,ntfs)/bin/ntfs $(call PACKDIR,ntfs)/libntfs.so: $(SRC)/include/ivpack_lznt1.h

HELPERS := $(foreach p,$(CPACKS),$(call PACKDIR,$(p))/bin/$(p))

# WP114: a codecpack may ship a C helper WITHOUT being a containerpack, in
# which case it is in neither CPACKS nor any *_EXTRA_* list and so got no
# build rule at all. jxlest (the SOF marker-walk estimator the jxl pack's
# manifest names as `estimate = jxlest estimate {in}`) is the case in point:
# plain C11 + libc, built ad-hoc by tools/test-jxl.sh
# and previously by packaging/install.sh's hand-rolled per-pack compile.
# install.sh now SHIPS what the Makefile builds rather than re-deriving the
# recipe, so a helper with no rule here is a helper that silently stops
# being installed. Declared explicitly below; same flags as the other helpers.
# (WP615: the CLI rule below still builds bin/jxlest with NO extra defines --
# the plugin glue in jxlest.c is compiled into this build too, unused, so the
# two can never drift; libjxlest.so has its own rule under plugin-so above.)
STANDALONE_HELPER_FILES := tools/codecpacks/jxl.codecpack/bin/jxlest

tools/codecpacks/jxl.codecpack/bin/jxlest: \
		tools/codecpacks/jxl.codecpack/jxlest.c \
		tools/codecpacks/jxl.codecpack/manifest
	@mkdir -p $(dir $@)
	$(CC) $(HELPER_CFLAGS) -o $@ $< $(call PACK_LIBS,jxl)

helpers: $(HELPERS) $(STANDALONE_HELPER_FILES)


# The e2e harnesses that compile a pack's CLI themselves (tools/test-ivpacks.sh)
# must link the same extras as the .so rule above, or they go stale the moment a
# CORE member or a src/zlib/*.c file is added -- which is exactly how qcow2 broke
# when Q2R3 made it call invfs_deflate_repro_*. `make print-obj-<pack>` emits the
# list (repo-relative), so those harnesses never hand-maintain it again.
# An EMPTY print means the list itself is empty (e.g. $(wildcard src/zlib/*.c)
# matched nothing) -- the harnesses are required to fail loudly on that, not to
# fall through to a silently under-linked binary.
print-obj-%:
	@printf '%s\n' $(PLUGIN_EXTRA_$*)

# WP113: the same service for a pack's `libs`, so a harness compiling bin/<p>
# itself never hand-maintains the link flags either. Prints the accepted
# flags, one line of space-separated tokens (empty for the seven packs that
# link libc only); non-link tokens in the manifest are reported on stderr and
# dropped by the same PACK_LIBS filter the build uses.
print-libs-%:
	@bash tools/pack-libs.sh $(call PACKDIR,$*)

# Same service for the harnesses that compile a small main() against the
# engine: hand-written `-I` lists go stale the moment a header moves into a
# new $(SRCDIRS) entry, and they had already lost src/legacy and src/cli.
# Emits the directories (one per line, like print-obj-%), not the flags:
# the harness turns each into -I$REPO/<dir> once it has anchored the path.
print-incdirs:
	@printf '%s\n' $(SRC) $(SRCDIRS)

# WP110: the hostile-recipe fuzzer for the pack trust boundary.
# tools/fuzz/recipefuzz.c #includes src/core/vol_cpack.c so it calls the
# REAL static cpack_map_parse / cpack_map_validate / cpack_map_serve --
# the functions that consume the MRMP/MRM2 blob a codecpack hands back
# (vol_cpack.c:2668 at sweep time, 2384-2401 again at read time). A mirror
# of the parser (as src/legacy/fuzz_invfs.c "leg 6" is) can agree with the
# code while the code is wrong, and cannot see an overflow at all; this
# links the production code and lets ASan judge it.
#
# vol_cpack.o is dropped from the link because the harness's own
# translation unit already provides those statics -- linking both is a
# duplicate-symbol error, not a stronger test.
#
# Sanitizers go on the harness TU only; the engine objects stay
# uninstrumented, which is enough: ASan replaces the allocator and
# intercepts memcpy process-wide, so an out-of-bounds read of an
# ASan-allocated recipe buffer inside uninstrumented engine code is still
# caught. -fsanitize and `ulimit -v` cannot be combined (ASan reserves
# ~16 TB of shadow), so bound this with ASAN_OPTIONS=hard_rss_limit_mb.
RECIPEFUZZ_CFLAGS := $(CFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -g
RECIPEFUZZ_OBJS  := $(filter-out $(OBJ)/vol_cpack.o,$(CORE_O))
$(OUT)/recipefuzz: tools/fuzz/recipefuzz.c $(CORE_O)
	$(CC) $(RECIPEFUZZ_CFLAGS) -o $@ $< $(RECIPEFUZZ_OBJS) \
	      -fsanitize=address,undefined $(LDLIBS)

recipefuzz: $(OUT)/recipefuzz

# WP129: the gzip header parse, fuzzed against the REAL engine function.
# Same shape as recipefuzz above, and for the same reason: the harness
# #includes src/core/vol_cpack.c, so it runs the shipped gz_header_len()
# static. A mirror of the parser cannot find an overflow -- it is compiled
# with whatever bounds its author gave it, which is the bug.
#
# vol_cpack.o is dropped for the same reason as recipefuzz: the harness TU
# already provides those statics.
#
# Two forms from one source:
#   gzhdrfuzz-libfuzzer  libFuzzer, for the long soak (needs clang+libFuzzer,
#                        so it is NOT wired into `make test`)
#   gzhdrfuzz            the standalone driver: the seed corpus plus a PRNG
#                        sweep, ordinary CFLAGS, and IS in `make test`. The
#                        gate has to run wherever the tree is built.
GZHDRFUZZ_OBJS := $(filter-out $(OBJ)/vol_cpack.o,$(CORE_O))
GZHDR_SEEDS    := $(sort $(wildcard tools/fuzz/seeds/gzhdr/*))

# Sanitizers go on the harness TU only; the engine objects stay
# uninstrumented, which is enough: ASan replaces the allocator and
# intercepts memcpy process-wide, so an out-of-bounds read of an
# ASan-allocated buffer inside uninstrumented engine code is still caught.
# -fsanitize and `ulimit -v` cannot be combined (ASan reserves ~16 TB of
# shadow), so bound the soak with ASAN_OPTIONS=hard_rss_limit_mb.
GZHDR_SAN_CFLAGS := -std=gnu11 -O1 -g -fsanitize=address,undefined \
                    -fno-omit-frame-pointer $(addprefix -I,$(SRC) $(SRCDIRS)) \
                    -DINVFS_EMBED_FLACX -DMINIZ_NO_ZLIB_APIS

# WP129: the regression test. Sanitizers are not optional here -- on main
# the malformed cases are a memory error, not a wrong return value, so an
# uninstrumented build of this test would go GREEN on the bug.
# detect_leaks=0: vol_open allocates v->meta_type_bitmap (1 MiB at this
# geometry, src/core/volume.c:4594) and vol_close does not free it. That is a
# PRE-EXISTING volume-lifecycle leak, nothing to do with the header walk --
# and it is invisible to every other unit binary because none of them are
# built with a sanitizer. Fixing it belongs to whoever owns volume.c's
# lifecycle, not here: LeakSanitizer is not what this gate is for, and
# silencing it here is not a claim that the leak does not exist.
GZHDR_TEST_ASAN := hard_rss_limit_mb=4096:detect_leaks=0
# WP-arc-concurrent-safe: the RED CONTROL for the ARC concurrency defect, and
# the one gate in this file that a broken arc.c cannot pass by luck.
#
# It is standalone on purpose: src/core/arc.c has no dependency outside libc,
# so these link arc.c ALONE. No volume, no image, no codecpack -- which is
# what makes a sanitizer build of it cost about a second instead of
# rebuilding the engine twice.
#
#   arc-conc-tsan  -> arc.c's hash chains, lists and byte accounting are
#                     plain racy writes. TSAN does not need two accesses to
#                     overlap in TIME, only to be unordered, and with no lock
#                     at all in the file unorderedness is guaranteed: this
#                     reports on the first run, every run.
#   arc-conc-asan  -> the borrow. arc_get handed out a pointer "valid until
#                     the next arc_put"; the read path memcpy'd out of it; a
#                     concurrent arc_replace does free(victim->data). The
#                     test PLANS that free with a barrier instead of racing
#                     for it, and checks the bytes -- a use-after-free that
#                     returned success is a bit-exactness failure, not a
#                     crash, so the byte check is the point.
#
# The source declares arc_get_copy WEAK, so the same binary compiles and runs
# against a tree that predates the fix (the symbol resolves to NULL and the
# test falls back to the pre-fix borrow). That is what lets one command be
# both the red control and the green gate.
# -fsanitize and `ulimit -v` cannot be combined (ASan reserves ~16 TB of
# shadow), so bound these with ASAN_OPTIONS=hard_rss_limit_mb.
ARC_SAN_CFLAGS := -std=gnu11 -O1 -g -fno-omit-frame-pointer -I$(SRC)/core
ARC_SAN_TSAN    := -fsanitize=thread
ARC_SAN_ASAN    := -fsanitize=address

$(OUT)/invf-arc-conc-tsan: src/cli/arc_san_test.c src/core/arc.c src/core/arc.h | $(OUT)
	$(CC) $(ARC_SAN_CFLAGS) $(ARC_SAN_TSAN) -o $@ $< src/core/arc.c -lpthread

$(OUT)/invf-arc-conc-asan: src/cli/arc_san_test.c src/core/arc.c src/core/arc.h | $(OUT)
	$(CC) $(ARC_SAN_CFLAGS) $(ARC_SAN_ASAN) -o $@ $< src/core/arc.c -lpthread

# WP-heat-table-concurrent-safe: the RED CONTROL for the read-heat table, the
# sibling defect the ARC control found on the same call site.
#
# It is standalone for the same reason arc.c's is: src/core/vol_heat.c needs no
# object outside libc + libzstd. It does need the real volume_internal.h for
# the struct, and it calls 25 project symbols (vol_find, vol_get_xattr,
# vol_inode_get, meta_locate_ext, ...), so src/cli/heat_san_test.c defines
# all 25 as stubs at the bottom of itself. No volume, no image, no codecpack,
# so a sanitizer build still costs about a second.
#
#   heat-conc-tsan -> the structure. heat_tab_touch() had no lock and no
#                     atomic anywhere, and the read path reaches it with
#                     g_io_lock RELEASED (src/cli/fuse_fs.c:1407 then :1414,
#                     under fuse_loop_mt at :3353). TSAN needs the accesses to
#                     be UNORDERED, not to overlap, and with no edge anywhere
#                     unorderedness is guaranteed: reports first run, every run.
#   heat-conc-asan -> the lifetime, and the leg that is PLANNED rather than
#                     raced. heat_tab_touch() grows by free()-ing the old
#                     array (src/core/vol_heat.c:68); -Wl,--wrap=free performs
#                     that free and then parks before :69 republishes it, and
#                     the test starts a reader only after observing the park.
#                     INVFS_HEAT_SAN_LEG=planned selects that leg alone.
#   heat_table_concurrency_test -> the same source with no sanitizer: the
#                     glibc heap checker aborts on the unfixed table's
#                     free()-and-republish storm, and on the fixed one it
#                     asserts the table's own invariants.
#
# The source declares heat_locks_init WEAK, so all three compile and run
# against a tree that predates the fix (the symbol resolves to NULL and the
# table is then touched with no lock at all -- the defect). Same source, same
# commands, red before and green after. -Wl,--wrap=free goes on all three so
# the interposer's __real_free resolves even when the planned leg is not run.
# As with the ARC binaries, ASan is bounded with ASAN_OPTIONS=hard_rss_limit_mb.
HEAT_SAN_CFLAGS := -std=gnu11 -O1 -g -fno-omit-frame-pointer $(addprefix -I,$(SRC) $(SRCDIRS)) \
                   -pthread -DINVFS_EMBED_FLACX -DMINIZ_NO_ZLIB_APIS \
                   -DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512 \
                   -Wl,--wrap=free
HEAT_SAN_LIBS   := -lpthread -Wl,-l:libzstd.so.1 -lz
HEAT_SAN_SRC    := src/cli/heat_san_test.c src/core/vol_heat.c

$(OUT)/invf-heat-conc-tsan: $(HEAT_SAN_SRC) src/core/volume_internal.h | $(OUT)
	$(CC) $(HEAT_SAN_CFLAGS) -fsanitize=thread -o $@ $(HEAT_SAN_SRC) $(HEAT_SAN_LIBS)

$(OUT)/invf-heat-conc-asan: $(HEAT_SAN_SRC) src/core/volume_internal.h | $(OUT)
	$(CC) $(HEAT_SAN_CFLAGS) -fsanitize=address -o $@ $(HEAT_SAN_SRC) $(HEAT_SAN_LIBS)

$(OUT)/invf-heat_table_concurrency_test: $(HEAT_SAN_SRC) src/core/volume_internal.h | $(OUT)
	$(CC) $(HEAT_SAN_CFLAGS) -O2 -o $@ $(HEAT_SAN_SRC) $(HEAT_SAN_LIBS)

# WP-cpack-map-copy-out: the RED CONTROL for the parsed !mbrmap cache, the
# THIRD instance of the ARC shape on the same lock-free read call site.
#
# One source, three binaries, linked against src/core/vol_cpack.c ALONE.
# vol_cpack.c needs the real volume_internal.h for the struct and calls ~45
# project symbols, so src/cli/cpack_map_san_test.c defines the ones off the
# path under test as stubs at the bottom of itself. The stubs that ARE on the
# path (vol_find, vol_read_file, vol_read_range, seg_read_checked,
# vol_ast_recipe_parse) serve synthetic containers, so the code under test
# runs its REAL load, validate and serve paths -- the test observes the cache
# only through the shipped accessors, never through a mirror of them. No
# volume, no image, no codecpack, so a sanitizer build costs about a second.
#
#   cpack_map_conc_tsan  -> the STRUCTURE. vol_cpack.c had no lock and no
#                           atomic anywhere, and the read path reaches it
#                           with g_io_lock RELEASED (src/cli/fuse_fs.c:1407
#                           then :1423, under fuse_loop_mt at :3362).
#                           TSAN needs the accesses to be UNORDERED, not
#                           overlapping, and with no edge anywhere the
#                           unorderedness is guaranteed: reports first run.
#   cpack_map_conc_asan  -> the LIFETIME, and both legs are PLANNED rather
#                           than raced. planned_realloc: -Wl,--wrap=realloc
#                           performs the grow's real realloc -- which frees
#                           the old array -- and parks before
#                           `v->maps = nm`, so a reader is guaranteed to
#                           resolve against a freed, still-published array.
#                           planned_free: -Wl,--wrap=free performs a retire's
#                           real free of an entry's `ents` and parks with the
#                           slot still naming a live container. Neither needs
#                           a production hook.
#   cpack_map_conc_test  -> the same source, no sanitizer. The glibc heap
#                           checker aborts on the unfixed cache and the fixed
#                           one asserts every read returned its OWN
#                           container's bytes.
#
# The source declares cpack_locks_init WEAK, so all three compile and run
# against a tree that predates the fix (the symbol resolves to NULL and the
# cache is then used with no lock at all -- the defect). Same source, same
# commands, red before and green after. -Wl,--wrap=free and
# -Wl,--wrap=realloc go on all three so the interposers' __real_* resolve
# even when the planned legs are not selected.
#
# Unlike the ARC and heat ASAN binaries this one keeps LeakSanitizer ON: the
# entries are individually malloc'd, and a free that drops the payloads but
# not the descriptor leaks a struct per cached container for the life of the
# mount -- which is exactly the kind of thing that only shows up here.
CPACK_SAN_CFLAGS := -std=gnu11 -O1 -g -fno-omit-frame-pointer $(addprefix -I,$(SRC) $(SRCDIRS)) \
                    -pthread -DINVFS_EMBED_FLACX -DMINIZ_NO_ZLIB_APIS \
                    -DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512 \
                    -Wl,--wrap=free -Wl,--wrap=realloc
CPACK_SAN_LIBS   := -lpthread -Wl,-l:libzstd.so.1 -lz
CPACK_SAN_SRC    := src/cli/cpack_map_san_test.c src/core/vol_cpack.c
CPACK_SAN_ASAN   := hard_rss_limit_mb=4096

$(OUT)/invf-cpack_map_conc_tsan: $(CPACK_SAN_SRC) src/core/volume_internal.h | $(OUT)
	$(CC) $(CPACK_SAN_CFLAGS) -fsanitize=thread -o $@ $(CPACK_SAN_SRC) $(CPACK_SAN_LIBS)

$(OUT)/invf-cpack_map_conc_asan: $(CPACK_SAN_SRC) src/core/volume_internal.h | $(OUT)
	$(CC) $(CPACK_SAN_CFLAGS) -fsanitize=address -o $@ $(CPACK_SAN_SRC) $(CPACK_SAN_LIBS)

$(OUT)/invf-cpack_map_conc_test: $(CPACK_SAN_SRC) src/core/volume_internal.h | $(OUT)
	$(CC) $(CPACK_SAN_CFLAGS) -O2 -o $@ $(CPACK_SAN_SRC) $(CPACK_SAN_LIBS)

$(OUT)/invf-gz_header_test: src/cli/gz_header_test.c $(CORE_O)
	$(CC) $(GZHDR_SAN_CFLAGS) -o $@ $< $(CORE_O) \
	      -fsanitize=address,undefined $(LDLIBS)

# WP201: the seal footer/parity-header parse, fuzzed against the REAL engine
# functions (non-static in vol_seal.o, so no #include hack is needed).
# Same shape as gzhdrfuzz: the standalone driver is the make-test gate
# (tools/run-sealfuzz-gate.sh); no libFuzzer soak is wired here.
$(OUT)/sealfuzz: tools/fuzz/sealfuzz.c $(CORE_O)
	$(CC) $(GZHDR_SAN_CFLAGS) -o $@ $< $(CORE_O) \
	      -fsanitize=address,undefined -Wl,-l:libzstd.so.1 -lz -lpthread

$(OUT)/gzhdrfuzz: tools/fuzz/gzhdrfuzz.c $(CORE_O)
	$(CC) $(GZHDR_SAN_CFLAGS) -o $@ $< $(GZHDRFUZZ_OBJS) \
	      -fsanitize=address,undefined -Wl,-l:libzstd.so.1 -lz -lpthread

# The soak build. libFuzzer needs clang, so it is a separate target and is
# NOT in `make test` -- a tree that builds with gcc must still be gated.
#   make FUZZ_CC=/usr/lib/llvm-19/bin/clang gzhdrfuzz-soak
FUZZ_CC ?= clang
$(OUT)/gzhdrfuzz-libfuzzer: tools/fuzz/gzhdrfuzz.c $(CORE_O)
	$(FUZZ_CC) $(GZHDR_SAN_CFLAGS) -DGZHDR_LIBFUZZER -fsanitize=fuzzer -o $@ $< \
	      $(GZHDRFUZZ_OBJS) -Wl,-l:libzstd.so.1 -lz -lpthread

# The seed corpus is GENERATED, not checked in: every file in it is either
# 18 bytes of hand-written header or a member zlib can rebuild, and a
# binary blob in git is a blob nobody can review. `make gzhdr-seeds`
# regenerates it; the test rule depends on it.
gzhdr-seeds:
	@python3 tools/mk-gzhdr-seeds.py tools/fuzz/seeds/gzhdr >/dev/null

# The gate itself: corpus + 200k PRNG cases under ASan+UBSan. Fails on any
# over-read, on any P2 disagreement (a well-formed member the old walk
# accepted and the new one refuses), and on any P3 disagreement.
test-gzhdr: $(OUT)/gzhdrfuzz gzhdr-seeds
	$(TESTENV) $(TESTISO) $(OUT)/gzhdrfuzz 200000 0x9E3779B97F4A7C15 \
	    $(GZHDR_SEEDS)

# The long soak. Run in the background; report the run count AND the wall
# clock, because "no crash" without a count is not evidence.
#   make FUZZ_CC=/usr/lib/llvm-19/bin/clang gzhdrfuzz-soak SECS=240
gzhdrfuzz-soak: $(OUT)/gzhdrfuzz-libfuzzer gzhdr-seeds
# libFuzzer takes ONE corpus directory, not a directory plus a file
# list -- "Not a directory: <file>; exiting". So the seeds are seeded
# INTO the corpus dir rather than appended to the argument list.
	@mkdir -p $(OBJ)/gzhdrfuzz-corpus
	@cp -n $(GZHDR_SEEDS) $(OBJ)/gzhdrfuzz-corpus/ 2>/dev/null || true
	ASAN_OPTIONS=hard_rss_limit_mb=4096 \
	$(OUT)/gzhdrfuzz-libfuzzer -max_total_time=$(or $(SECS),240) \
	    -rss_limit_mb=4096 -max_len=1024 -print_final_stats=1 \
	    $(OBJ)/gzhdrfuzz-corpus

# .ivpack bundles (ADR-007 §3: uncompressed ZIP-0, manifest + sha256 +
# lib/<name>.so + bin/<name> CLI fallback). Artifacts land in dist/ivpack/.
IVPACKS := $(foreach p,$(CPACKS),dist/ivpack/$(p).ivpack)
ivpacks: plugin-so $(IVPACKS)
dist/ivpack/%.ivpack: $(PLUGIN_SO) | dist/ivpack
	$(TESTENV) bash tools/pack-ivpack.sh tools/codecpacks/$*.codecpack $@
dist/ivpack:
	mkdir -p $@

$(OUT)/meta_probe: $(OBJ)/meta_probe.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $< $(CORE_O) $(LDLIBS)
$(OBJ)/meta_probe.o: tools/meta_probe.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<
# Phony alias: the rule above is `$(OUT)/meta_probe`, so `make meta_probe` was
# "No rule to make target" -- and a suite telling you to build the probe that way
# is worse than no message. Suites derive their tool list from themselves and name
# this target in the failure, so it has to exist.
meta_probe: $(OUT)/meta_probe

clean:
	rm -rf $(OBJ) $(CORE_OBJS_FILE) $(TOOLS:%=$(OUT)/%) $(OUT)/invf-codec_test \
	       $(OUT)/invf-helper_exec_test $(OUT)/invf-metabuf_test \
	       $(OUT)/invf-btree_test $(OUT)/invf-delta_test \
	       $(OUT)/invf-plugin_host_test $(OUT)/invf-plugin_mt_test \
	       $(OUT)/invf-ivpack_packs_test $(PLUGIN_SO) $(JXLEST_SO) $(IVPACKS) \
	       tools/invf-plugin-host \
	       $(OUT)/invf-fuzz $(OUT)/gzhdrfuzz $(OUT)/gzhdrfuzz-libfuzzer \
	       $(OUT)/invf-gz_header_test \
	       $(OBJ)/gzhdrfuzz-corpus tools/fuzz/seeds/gzhdr

# ---- tests ---------------------------------------------------------------
# unit tier: fast, no I/O images
# codec.o reaches tool_tmpdir (the scratch decision), so every link that
# pulls codec.o in without CORE_O has to pull tool_scratch.o in too.
# WP625: codec.o also reaches invfs_inproc_unload_all (registry reset drops
# in-process mappings), so the same links pull vol_plugin_inproc.o plus its
# own deps (pack_sig.o + blake3 + ed25519; -ldl is global in LDLIBS).
INPROC_MIN_O := $(OBJ)/vol_plugin_inproc.o $(OBJ)/pack_sig.o $(OBJ)/blake3.o $(OBJ)/blake3_dispatch.o $(OBJ)/blake3_portable.o $(OBJ)/ed25519.o
$(OUT)/invf-codec_test: $(OBJ)/codec_test.o $(OBJ)/codec.o $(OBJ)/ivpack_loader.o $(OBJ)/ppmd8.o $(OBJ)/ppmd8enc.o $(OBJ)/ppmd8dec.o $(OBJ)/ppmd_codec.o $(OBJ)/lz4.o $(OBJ)/bcj_x86.o $(OBJ)/tool_scratch.o $(INPROC_MIN_O)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# WP61: unit coverage for the shared helper containment launcher.
$(OUT)/invf-helper_exec_test: $(OBJ)/helper_exec_test.o $(OBJ)/helper_exec.o $(OBJ)/ivpack_loader.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

# WP-M10: delta-log unit harness + offline e2e driver (tools/, not src/cli).
$(OUT)/invf-delta_test: $(OBJ)/delta_test.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $< $(CORE_O) $(LDLIBS)
$(OBJ)/delta_test.o: tools/delta_test.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

# Group-commit durability + flush-count regression. This one DEFINES fsync()
# so it can count physical flushes in-process: blkio.o's reference to fsync
# is an undefined symbol in this same executable, and a definition in the
# executable wins over libc.so. That is what lets T1 assert an EXACT count
# rather than inferring one from wall time. -ldl is for RTLD_NEXT.
$(OUT)/invf-groupcommit_test: $(OBJ)/groupcommit_test.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $< $(CORE_O) $(LDLIBS) -ldl
$(OBJ)/groupcommit_test.o: tools/groupcommit_test.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<

# fuzz tier: on-demand property/fuzz harness for the pure/parsing layers.
# NOT part of `make test` -- `make fuzz` only builds it, run it by hand:
#   bin/invf-fuzz [iterations] [seed]
FUZZ_O := $(OBJ)/codec.o $(OBJ)/tool_scratch.o $(OBJ)/ivpack_loader.o $(OBJ)/ppmd8.o $(OBJ)/ppmd8enc.o $(OBJ)/ppmd8dec.o \
          $(OBJ)/ppmd_codec.o $(OBJ)/lz4.o $(OBJ)/bcj_x86.o $(INPROC_MIN_O)
$(OUT)/invf-fuzz: $(OBJ)/fuzz_invfs.o $(FUZZ_O)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

fuzz: $(OUT)/invf-fuzz

# tools/fuzz/fuzz_manifest.c links exactly this set; hand-maintaining it in
# tools/test-fuzz.sh made a second source of truth for the fuzz link.
print-fuzz-objs:
	@printf '%s\n' $(FUZZ_O)

# CI target: 10k iterations (faster than fuzz's default 100k)
fuzz-ci: $(OUT)/invf-fuzz
	$(TESTENV) $(OUT)/invf-fuzz 10000 0x1CF51EE5

# Every *_test in CLI_MAINS must be a prerequisite of test: too. The list was
# EXPLICIT, which meant a WP that added a test binary to CLI_MAINS alone left
# make test running whatever stale binary was on disk -- observed twice today,
# once reporting the buggy behaviour AFTER the fix was already committed. The
# explicit list is generated from the test binaries below it instead, so the
# two cannot drift.
TEST_BINS := $(foreach t,$(filter %_test,$(CLI_MAINS)),$(OUT)/invf-$(t))

# Build-only gate for CI jobs that run e2e suites without running unit
# tests: every harness the e2e tier reaches for, plus the tools `all`
# does not ship (invf-why). `make e2e` assumes them present.
test-bins: $(TEST_BINS) $(OUT)/invf-why $(OUT)/invf-helper_exec_test $(OUT)/meta_probe
# `helpers` is a prerequisite and not an optional extra: several suites build
# the binary they exercise themselves (test-p7z-batch.sh compiles the p7z pack)
# rather than taking it from TEST_BINS, so without this the suite runs against
# whatever `bin/p7z` happened to be. A stale helper reads as a regression in the
# code under test, which is worse than no test at all -- and that misreading has
# been made more than once in this repo. $(HELPERS) is also the pack binaries
# the lanes exec, so they are current for the same reason.
# readdir_error_test is listed explicitly below because it is NOT in
# $(TEST_BINS): it is not in CLI_MAINS, since it needs FUSE cflags/libs and
# gets those from <name>_FUSE instead (see FUSE_LINKED). That removed it from
# TEST_BINS too, so `make test` stopped building it and CI failed with
#     arg bin/invf-readdir_error_test exists=NO
# -- the binary was never linked. Do not "helpfully" move it back to
# CLI_MAINS: that is what took it out of the build in the first place.
TEST_SHARD_DEPS = helpers $(TEST_BINS) $(OUT)/invf-arctest $(OUT)/invf-blkio_test $(OUT)/invf-codec_test \
        $(OUT)/invf-readdir_error_test \
      $(OUT)/invf-helper_exec_test $(OUT)/invf-metabuf_test $(OUT)/invf-btree_test \
      $(OUT)/invf-delta_test $(OUT)/invf-groupcommit_test $(OUT)/invf-concurrency_test $(OUT)/invf-sweep_test $(OUT)/invf-sweep_orig_len_test \
      $(OUT)/invf-sweep_collect_test $(OUT)/invf-verify \
      $(OUT)/invf-fold_delta_read_test \
      $(OUT)/invf-btree_repair_test \
      $(OUT)/invf-symlink_test $(OUT)/invf-large_file_test $(OUT)/invf-dedupe_test \
      $(OUT)/invf-read_parallel_bitexact_test \
      $(OUT)/invf-arc-conc-tsan $(OUT)/invf-arc-conc-asan \
      $(OUT)/invf-arc_concurrency_test \
      $(OUT)/invf-heat-conc-tsan $(OUT)/invf-heat-conc-asan \
      $(OUT)/invf-heat_table_concurrency_test \
      $(OUT)/invf-cpack_map_conc_tsan $(OUT)/invf-cpack_map_conc_asan \
      $(OUT)/invf-cpack_map_conc_test \
      $(OUT)/invf-deflate_repro_test $(OUT)/invf-plugin_host_test $(OUT)/invf-plugin_mt_test \
      $(OUT)/invf-window_test $(OUT)/invf-nlink_test $(OUT)/invf-recipe_tree_test $(OUT)/invf-chld_producer_test \
      $(OUT)/invf-recipe_fsck_test $(OUT)/invf-doubleown_test $(OUT)/invf-contentcut_test $(OUT)/invf-fsck_liveness_test \
      $(OUT)/invf-cpack_guard_test $(OUT)/invf-orphan_test \
      $(OUT)/invf-scratch_policy_test $(OUT)/invf-v2rb_rollback_test \
      $(OUT)/invf-keycmp_test $(OUT)/invf-tar_cap_test \
      $(OUT)/invf-entry_v3_test \
      $(OUT)/invf-lane_release_test \
      $(OUT)/invf-pbaref_test \
      $(OUT)/invf-sweep_publish_rollback_test \
      $(OUT)/invf-rollback_symlink_test \
      $(OUT)/invf-sibling_retire_test \
      $(OUT)/invf-rt_slot_test $(OUT)/invf-anchor_test $(OUT)/gzhdrfuzz \
      $(OUT)/invf-fsck_rootslot_test \
      $(OUT)/invf-batch_owner_test \
      $(OUT)/invf-rs_stability_test \
      $(OUT)/invf-seal_test \
      $(OUT)/sealfuzz \
      $(OUT)/invf-pack_sign_test \
      $(OUT)/invf-dlopen_trust_test \
      $(OUT)/invf-arc_concurrency_test \
      $(OUT)/invf-arc-conc-tsan $(OUT)/invf-arc-conc-asan \
      $(OUT)/invf-gz_header_test \
      $(OUT)/invf-ivpack_packs_test $(OUT)/invf-mkfs $(OUT)/invf-cp \
      $(OUT)/invf-concat $(OUT)/invf-concat_reflink_test \
      $(OUT)/invf-fold $(OUT)/invf-fold_mt_test \
      $(OUT)/invf-sweep $(OUT)/invf-fsck $(OUT)/invf-plugin-host \
      plugin-so helpers $(CORE_OBJS_FILE) all


# The explicit tool list above was the only set of prerequisites, and it
# is incomplete: the suites also invoke invf-ls, invf-cat, invf-verify,
# invf-stat, invf-import, invf-stats, invf-resize and invf-rollback,
# none of which were in it. So those binaries were whatever was last
# built, and adding a new source to CORE left them stale -- observed
# directly: after the ANC0 merge, invf-fsck had the anchor code and
# invf-ls did not, so a suite asserted on an old binary and failed for a
# reason that had nothing to do with the tree. A test that runs against a
# stale binary is worse than no test, because it reports a result. `all`
# is the one prerequisite that cannot drift from the source list.
# WP101: run the unit suite with the system codecpack directory off.
# invf-codec_test's registry-shape assertions count the STATIC
# codecs, but pack_scan_all() also scans /usr/lib/invfs/codecpacks,
# so on a host that has codecpacks installed `make test` went red for
# a reason that has nothing to do with the tree. Unset is what a
# deployed binary gets, so this is not a behaviour change.
# (Note: `export` in a recipe does not survive to the next line here,
# so the variable is applied per command as $(TESTENV).)
#
# WP104: every command below runs through $(TESTISO), which gives it
# a private /tmp and /dev/shm (mount namespace, no root). Two
# exceptions, both deliberate:
#   invf-helper_exec_test -- it branches on getuid(): unprivileged it
#     SKIPs the privilege-drop checks, and inside a user namespace
#     (fake root) those checks run and FAIL. Changing what a test
#     asserts is not isolation, it is sabotage; it already uses a
#     per-pid scratch dir, so it has no residue to collide with.
#   check-repo-hygiene.sh -- it reads git, which must see the real
#     worktree; nothing in it writes outside it.
test: $(TEST_SHARD_DEPS) test-shard-check test-shard-1 test-shard-2 test-shard-3 test-shard-4

# Coverage guard: every binary the build prerequisites provide must be
# invoked by at least one shard. A test with no entry runs nowhere,
# which reads green and proves nothing. Fails loud, runs everywhere.
test-shard-check:
	python3 tools/check-test-shards.py

test-shard-1: $(TEST_SHARD_DEPS) test-shard-check
	$(TESTENV) $(TESTISO) $(OUT)/invf-arctest
	$(TESTENV) $(TESTISO) $(OUT)/invf-blkio_test
	$(TESTENV) $(TESTISO) $(OUT)/invf-codec_test
# P0-1 guard: hostile-pack fixtures prove no pack binary executes under
# noautopack, with guard-off controls so no leg passes vacuously.
	$(TESTENV) $(TESTISO) $(OUT)/invf-noautopack_test
	$(TESTENV) $(OUT)/invf-helper_exec_test
	$(TESTENV) $(TESTISO) $(OUT)/invf-metabuf_test
	$(TESTENV) $(TESTISO) $(OUT)/invf-btree_test
	$(TESTENV) $(TESTISO) $(OUT)/invf-delta_test
	$(TESTENV) $(TESTISO) $(OUT)/invf-tz_reg_collapse_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-spn_walk_tear_test /tmp
# WP632: the same reclaim, the other direction -- a segment the walk cannot
# VERIFY (torn frame header, so seg_extent derives no extent) marks only its
# head block, and `broken` never reached the reclaim decision. On a volume
# that already had damage at capture the pass then freed the rest of every
# such extent under live recipes. Damage contained, not amplified.
	$(TESTENV) $(TESTISO) $(OUT)/invf-spn_broken_extent_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-groupcommit_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-concurrency_test /tmp
# WP-inode-get-fold-race: the fold frees the retired delta chain, and a
# reader that had already resolved a ref was reading those blocks
# afterwards. The interleave is PLANNED (a weak seam inside the value
# read), not raced for: pre-fix the fold completes and the reader comes
# back with ANOTHER inode's row; post-fix the fold cannot get past the
# reader. It fails if the red control does not arm, so it cannot go
# green by the allocator quietly changing.
	$(TESTENV) $(TESTISO) $(OUT)/invf-fold_delta_read_test /tmp
# The base-tree half of the same question (wp/reclaim-blocking-drain):
# the fold's reachability diff frees a retired generation, and a reader
# that had already captured its root walked pages that were gone --
# measured at ~1e-6 of reads and reported by mbuf_read_ptr's
# allocation check as a plain -1, with no error having happened.
# vol_reclaim_drain waited on g_readers_in_flight and nothing in the
# tree ever incremented it. The interleave is PLANNED (a weak seam in
# v3_base_root, fired once the root is captured and before one page of
# it is read), and the assertion is the read-path outcome -- the row,
# field for field -- not a counter. Pre-fix the folds complete and the
# read fails; post-fix the fold cannot get past the reader. It also
# fails if the interleave is not decided at all, so it cannot go green
# by the setup quietly changing. It is in CLI_MAINS, so $(TEST_BINS)
# above already has it as a prerequisite.
	$(TESTENV) $(TESTISO) $(OUT)/invf-reclaim_reader_epoch_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-sweep_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-sweep_orig_len_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-sweep_collect_test /tmp
# WP135: the walk-receipt controls. invf-verify and invf-sweep are
# invoked as SUBPROCESSES by walk_status_test (they are separate mains,
# and a fresh process is also a fresh fault countdown), so they have to
# be built before it runs. Neither was in the prerequisite list above,
# which is the same staleness trap the comment on `all` describes.
	$(TESTENV) $(TESTISO) $(OUT)/invf-walk_status_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-walk_status_fuse_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-sweep_refuse_fuse_test /tmp
# WP145: the sweep's HEAT stage, which is the same class one stage
# away from the collect -- on the in-FUSE path the decay runs BEFORE
# the collect (src/cli/fuse_fs.c:2008 then :2037), so the collect's
# receipt cannot cover a walk that already stopped. Needs invf-mkfs on
# disk (the `all` prerequisite), and greps /proc/self/exe for its own
# refusal diagnostic so a `make -j4` that did not relink this binary
# fails loudly instead of proving nothing.
	$(TESTENV) $(TESTISO) $(OUT)/invf-heat_walk_test /tmp
# WP/delete-siblings-short-walk-leaves-orphans: the SIBLING PURGE is the
# same walk-receipt class with a permanent consequence -- a short walk
# leaves 'name!partN' orphans that no pass can ever collect. Its failure
# is INVFS_FAULT on two seams in src/core/vol_dirs.c, armed through
# invfs_vol_dirs_fault_reload(), and it fails loudly (exit 3) rather than
# proving nothing if this binary is older than the sources it measures --
# the test binaries are prerequisites of `make test`, not of `all`.
	$(TESTENV) $(TESTISO) $(OUT)/invf-sib_walk_test /tmp
# WP135: 'a!b' is a legal user name and `rm a` destroyed it --
# vol_delete_siblings' "is this my sibling" test was a prefix match on
# "name!" with no shape check, so any user name starting with "name!"
# was collected and unlinked, and the unlink reported success. The test
# asserts `a!b` still reads back BYTE-EXACT after unlink('a'), AND --
# the arm that makes it a fix -- that a real vol_create_tar_file
# decomposition still has all its '!partN' siblings purged, which a fix
# that simply disabled sibling purging would fail.
	$(TESTENV) $(TESTISO) $(OUT)/invf-bang_name_test /tmp

test-shard-2: $(TEST_SHARD_DEPS) test-shard-check
# WP141: vol_read_named answered with another FILE's bytes and status 0.
# When an inode named 'a!b' exists AND 'a' is a ZIP with a member 'b', the
# exact name resolved (vol_find returned it) and was then discarded in
# favour of the member -- same shape as the vol_find one: bytes plus a
# success status carry no in-band error. invf-cat only avoided it by doing
# the exact-name lookup itself (cat.c:83-97).
# The CONTROL ARM is the point of this recipe line: with the exact inode
# removed, 'a!b' must STILL answer with the member's bytes byte-exact and
# status 0. A fix that made vol_read_named refuse every '!' name passes
# the defect leg and fails that one.
	$(TESTENV) $(TESTISO) $(OUT)/invf-read_named_test /tmp
# WP136: a '!'-bearing USER name is skipped by every transform lane in
# the sweep, so it silently loses batching while the byte-identical file
# beside it gets the shared PPMd segment. The observable is the ZONE the
# two names end up in, not an exit code: the sweep reports "300 swept"
# either way and never mentions the skip. RED on main.
	$(TESTENV) $(TESTISO) $(OUT)/invf-sweep_bang_test /tmp
# WP146: the companion to the line above, and it asserts a different
# thing. WP136 made the LANES run on '!'-named user files; what it left
# behind is the REPORT mis-attributing them -- N independent user files
# named doc!000.txt.. are summarised by invf-sweep as `doc!*: N parts`,
# i.e. one container's parts, with no container on the volume and exit 0.
# A zone assertion cannot see this (those files really are batched), so
# this test runs the real bin/invf-sweep as a subprocess and matches the
# REPORT TEXT, with the exit code asserted separately. It also stages a
# genuine tar decomposition and requires it STILL to report as one
# aggregate line, so "drop the aggregation" cannot pass.
# No scratch argument: the test resolves /srv/bench/scratch itself
# (/tmp is RAM here -- AGENTS.md 2.8b).
	$(TESTENV) $(TESTISO) $(OUT)/invf-sweep_report_bang_test
# WP147: the last two '!'-bytes-remaining sites, and the INVERSE of the
# line above in one respect: both live behind invfs_sweep_ui_active(),
# which is isatty(STDERR_FILENO) with no --log. WP146 had to force the UI
# OFF and so could not reach them; this test allocates a real pty and puts
# the sweep's fd 1 and 2 on the slave end, so the tree panel is live. On
# the TTY a user file `notes!final.txt` was DRAWN as container `notes` with
# member `final.txt` (depth 2), and the --dashboard indented a user-named
# transcoded file as a member of a container that does not exist.
# Asserts the RENDERED TEXT plus the exit code separately, and carries a
# control arm in each leg (rows really were drawn / the container really
# was recorded) so an absent row can never pass as an absent phantom: the
# vacuity the last two fixes here had to work around.
# The middle leg is the one a too-eager fix fails: a genuine tar
# decomposition must STILL nest -- container row, then its member row.
	$(TESTENV) $(TESTISO) $(OUT)/invf-sweep_tree_bang_test
# WP-crc32c-slice8-wrong: the CRC32C fallback taken on every CPU
# without SSE4.2 (QEMU's default `qemu64` is one) returned a different
# value from the SSE4.2 path for every n >= 8 -- its T[0] was never
# stored, so every eighth byte was checksummed as 0x00 -- and nothing
# in the tree compared the two. crc32c_slice8 and crc32c_hw are static
# and the public entry points dispatch on CPUID, so on an SSE4.2 host
# NEITHER was reachable from a test and on a non-SSE4.2 host the other
# had nothing to be compared against. This one forces the software path
# (invfs_crc32c_force_fallback, plus INVFS_CRC32C_FORCE_FALLBACK=1 so
# the invf-mkfs SUBPROCESS checksums the same way), ASSERTS that it
# actually ran, checks known-answer vectors over the length classes the
# defect was measured at, and then writes, closes, REOPENS and reads a
# volume back byte-exact -- both through the fallback and, with the pin
# released, through the CPU's own path, which is the cross-machine case.
# Needs invf-mkfs on disk (the `all` prerequisite).
	$(TESTENV) $(TESTISO) $(OUT)/invf-crc32c_test /tmp
# WP140: the name table must not evict a LIVE name because a lookup could
# not be completed. Runs under $(TESTISO): fuse_get_context() is stubbed
# to NULL, so every permission check takes the documented uid-0 bypass and
# no leg here depends on a denial the one-entry fake-root uid map would
# swallow. Its failure is INVFS_FAULT, armed through
# invfs_vol_btree_fault_reload() (the site is in vol_btree.c and the
# countdown is per-translation-unit), and it is DISARMED after every
# probe, so the unset path stays inert here too.
	$(TESTENV) $(TESTISO) $(OUT)/invf-table_sync_evict_test /tmp
# WP142: a bulk write whose name lookup did not COMPLETE must not take
# the create branch -- on v3 that empties the name's inode and frees its
# blocks before a byte is written. Three legs: `create` and `replace` are
# the green controls (a refuse-on-failure fix is indistinguishable from a
# refuse-always fix without them), `red` is the control, and it asserts
# BYTES: the file's content read back before and after. Its failure is
# INVFS_FAULT armed through invfs_vol_btree_fault_reload() (the site is in
# vol_btree.c and the countdown is per-translation-unit), DISARMED after
# every probe, so the unset path stays inert here too.
	$(TESTENV) $(TESTISO) $(OUT)/invf-write_create_path_test create /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-write_create_path_test replace /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-write_create_path_test red /tmp
# WP143: a batch-registry lookup that did not COMPLETE is not "the
# registry is empty". Reading it that way makes the flush publish a blob
# holding THIS RUN'S entries only, and those rows are the only record
# that a batch segment exists -- irreversible, and the segments become
# orphans no GC can reclaim. Two legs: `ctl` is the green control (a flush
# with a READABLE registry preserves the earlier run's entries AND adds
# its own -- a fix that froze the registry would pass the first half), `red`
# is the control. It parses the registry blob off the volume with
# vol_find + vol_read_file rather than asking the engine, so it does not
# only build when the fix is present, and it compares the WHOLE row rather
# than its seq -- the overwriting flush mints a new row that REUSES the
# lost row's seq, which is exactly how the loss stays hidden. Fault
# injection is INVFS_FAULT through invfs_vol_btree_fault_reload(), DISARMED
# after every probe.
	$(TESTENV) $(TESTISO) $(OUT)/invf-tz_registry_test ctl /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-tz_registry_test red /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-btree_repair_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-symlink_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-large_file_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-read_parallel_bitexact_test /tmp
# A failed listing must not look like an empty directory (readdir, and
# the same shape in listxattr). It runs under $(TESTISO) normally: it
# stubs fuse_get_context() to NULL, so every permission check takes the
# documented uid-0 bypass and no case here depends on a denial that a
# fake-root uid map would swallow. Its errno injection is INVFS_FAULT,
# which is unset here -- the unset path is the one that has to stay
# inert in production, so this also asserts it stays inert.
	$(TESTENV) $(TESTISO) $(OUT)/invf-readdir_error_test /tmp

test-shard-3: $(TEST_SHARD_DEPS) test-shard-check
# WP stat-counts: invf-stat's file counts against invf-ls's, on one
# image. Two oracles on purpose -- the defect is that one of them read an
# empty v2 inode area on a v3 volume and printed a confident zero, so an
# expectation pinned to a literal would only encode today's count. Needs
# invf-mkfs, invf-ls and invf-stat on disk (the `all` prerequisite).
	$(TESTENV) $(TESTISO) $(OUT)/invf-stat_counts_test /tmp
# WP-touched-domain: the ENOSPC precheck asks touched[] in the child domain
# it lives in. Asserted on the COUNT, not on a refusal: a wrong count only
# changes a decision when the volume's headroom sits inside a 17*N-block
# window, and a test built around that window would pass for the wrong
# reason (measured 2026-11-28 while trying to build exactly that volume).
	$(TESTENV) $(TESTISO) $(OUT)/invf-touched_domain_test
# WP xattr-enodata-vs-eio: vol_get_xattr returned -1 for BOTH "no such
# xattr" and "the row could not be read", and perm_check_cred used that
# to decide "this inode has no ACL" -- so a read error on the inode row
# degraded ACL enforcement to the plain mode triad and the mount started
# ALLOWING what the ACL denied. Runs under $(TESTISO) because it never
# asks the kernel for a permission: it builds struct acreds by hand and
# calls the evaluator directly, so there is no real uid denial in it for
# the one-entry fake-root uid map to swallow. The row-read failure is
# INVFS_FAULT, unset here, so this leg also asserts the unset path stays
# inert.
	$(TESTENV) $(TESTISO) $(OUT)/invf-acl_eio_test /tmp
# WP acl-inherit-on-failed-lookup: the CREATE side of the same class. The
# mkdir and create paths read the parent's POSIX ACL fail-closed, fold it
# against the create mode, and then had to resolve the object's OWN name a
# second time to stamp the result on -- with vol_find, whose uint64_t makes
# "no such name" and "the lookup could not be completed" both 0. One
# unreadable dirent row therefore produced an object that EXISTS, carries
# the ACL-masked mode triad, and carries NO ACL: on a mount that does not
# negotiate default_permissions (AGENTS.md 2.9) that is the widening, and
# the mode triad cannot express the per-identity decision the named ACL
# entries carried. Asserts the permission DECISION (perm_check_cred by
# hand, uid 2000/gid 0: denied by the ACL, allowed by the bare triad), and
# SEARCHES the seam ordinals because the site is consulted once per path
# component and the ordinal is not a constant -- requiring at-least-one AND
# not-all, so a table in which every position behaves alike cannot pass.
# Runs under $(TESTISO): no real uid denial anywhere in it.
	$(TESTENV) $(TESTISO) $(OUT)/invf-acl_inherit_test /tmp
# WP chmod-acl-write-widens: invf_chmod folded the new mode into the
# stored access ACL and then applied the mode, and the ACL WRITE's return
# was discarded on both branches. A failed write therefore left the mode
# changed and the ACL standing, the chmod returned 0, and -- on a mount
# that does not negotiate default_permissions (AGENTS.md 2.9), where
# perm_check_cred is the sole object-level permission authority -- the
# file's EFFECTIVE permissions stayed at the pre-chmod values. Its own
# comment refuses the chmod when the ACL READ fails, for exactly that
# reason; the write is the same condition and was unchecked.
# Asserts the permission DECISION (uid 1000 by hand, both directions)
# and not the errno, plus the control arm a "refuse every chmod on an
# ACL-bearing file" fix would fail. CALIBRATES the seam first, so a spent
# countdown cannot make the red legs measure the healthy path.
# Runs under $(TESTISO): no real uid denial anywhere in it.
	$(TESTENV) $(TESTISO) $(OUT)/invf-chmod_acl_write_test /tmp
# WP meta-clobber-on-unreadable-row: vol_get_meta returned -1 for BOTH
# "this inode has no meta row" and "the row could not be read", and
# meta_for_path answered the merged value with meta_defaults() -- 0644,
# owner root -- and meta_apply_patch then WROTE that back. So a chmod /
# utimens / chown on an inode whose row would not read silently reset its
# mode and owner and returned success: the volume was changed by a call
# that said it worked. The test reads mode and owner back OFF THE VOLUME,
# because an errno-only control would pass against a fix that renamed the
# return value and left the write-back in place.
# Runs under $(TESTISO): it calls the entry points directly with
# fuse_get_context() stubbed to NULL, so every permission check takes the
# documented uid-0 bypass and the only failure injected is the row read
# under test. No real uid denial, so nothing for the one-entry fake-root
# uid map to swallow. INVFS_FAULT is unset on the healthy legs, so those
# also assert the unset path stays inert.
	$(TESTENV) $(TESTISO) $(OUT)/invf-meta_clobber_test /tmp
# WP otrunc-keeps-the-old-identity: the TRUNCATE twin of the row above.
# invf_open's O_TRUNC branch saved the file's identity, replaced the
# file, and wrote the identity back -- but it saved it with vol_find,
# whose uint64_t makes "no such name" and "the lookup could not be
# completed" both 0, and it IGNORED vol_replace_file's return. So a
# lost save left the file's mode at the 0644 that
# vol_v3_create_node writes for every regular file, and open() said
# 0. Asserts the volume's own answer -- mode, owner AND content --
# after a flush, never the errno, and requires a healthy truncate to
# still work and still clear the content. The composed failure needs
# TWO sites (the dirent row read and the inode row read are both in
# vol_btree.c and one INVFS_FAULT spec names one site), delivered by
# an interposed getenv() that changes the spec's ADDRESS, which is
# what re-arms the one-shot -- unsetenv+setenv does not, and a leg
# that thinks it re-armed measures the healthy path. The test also
# refuses to run against a binary older than its own sources:
# `make -j4` does not link these binaries at all.
# Runs under $(TESTISO): it calls invf_open directly with
# fuse_get_context() stubbed to NULL, so every permission check takes
# the documented uid-0 bypass. No real uid denial, so nothing for the
# one-entry fake-root uid map to swallow. INVFS_FAULT is unset on the
# healthy legs, so those also assert the unset path stays inert.
	$(TESTENV) $(TESTISO) $(OUT)/invf-otrunc_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-spn_skip_recipe_test $(UNIT_SCRATCH) skipped
	$(TESTENV) $(TESTISO) $(OUT)/invf-spn_skip_recipe_test $(UNIT_SCRATCH) skippedctl
# WP-arc-concurrent-safe: the content cache, under concurrency. TSAN is
# the structure (arc.c had no lock at all), ASan is the borrow (an
# arc_get pointer freed underneath the reader's memcpy). Both must be
# silent: either one reporting is this gate going red.
	$(TESTENV) $(TESTISO) $(OUT)/invf-arc-conc-tsan
	ASAN_OPTIONS=$(GZHDR_TEST_ASAN) $(TESTENV) $(TESTISO) $(OUT)/invf-arc-conc-asan
	$(TESTENV) $(TESTISO) $(OUT)/invf-arc_concurrency_test /tmp
# WP-heat-table-concurrent-safe: the read-heat table, under concurrency.
# TSAN is the structure (vol_heat.c had no lock and the read path reaches
# it with g_io_lock released); ASan is the lifetime, and its planned leg
# schedules the grow's free() with -Wl,--wrap=free instead of racing for
# it; the plain build asserts the table's own invariants. Any one of the
# three reporting is this gate going red.
	$(TESTENV) $(TESTISO) $(OUT)/invf-heat-conc-tsan
	ASAN_OPTIONS=$(GZHDR_TEST_ASAN) INVFS_HEAT_SAN_LEG=all \
	    $(TESTENV) $(TESTISO) $(OUT)/invf-heat-conc-asan
	$(TESTENV) $(TESTISO) $(OUT)/invf-heat_table_concurrency_test
# WP-cpack-map-copy-out: the parsed !mbrmap cache, under concurrency. It
# is the THIRD instance of the ARC shape on the same lock-free call site:
# no lock at all, a realloc that invalidates every pointer into the
# array, a borrowed pointer handed to a reader that copies bytes out of
# it, and a serve that reports success. TSAN is the structure; ASan's two
# planned legs schedule the grow's realloc and a retire's free with
# -Wl,--wrap=realloc / -Wl,--wrap=free instead of racing for them; the
# plain build asserts every read got its own container's bytes. Any one
# of the three reporting is this gate going red.
	$(TESTENV) $(TESTISO) $(OUT)/invf-cpack_map_conc_tsan
	ASAN_OPTIONS=$(CPACK_SAN_ASAN) INVFS_CPACK_SAN_LEG=all \
	    $(TESTENV) $(TESTISO) $(OUT)/invf-cpack_map_conc_asan
	INVFS_CPACK_SAN_LEG=all $(TESTENV) $(TESTISO) $(OUT)/invf-cpack_map_conc_test
	$(TESTENV) $(TESTISO) $(OUT)/invf-dedupe_test /tmp
	$(TESTENV) $(OUT)/invf-dedupe_symlink_test $(UNIT_SCRATCH)
	$(TESTENV) $(TESTISO) $(OUT)/invf-window_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-recipe_tree_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-chld_producer_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-nlink_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-recipe_fsck_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-doubleown_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-contentcut_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-fsck_liveness_test /tmp
	$(TESTENV) $(OUT)/invf-cpack_guard_test
	$(TESTENV) $(OUT)/invf-scratch_policy_test
	$(TESTENV) $(TESTISO) $(OUT)/invf-tar_cap_test /tmp
	$(TESTENV) $(OUT)/invf-entry_v3_test

test-shard-4: $(TEST_SHARD_DEPS) test-shard-check plugin-so
# WP201: the two v2-era paths that kept running on Meta. The
# containerpack MAP branch's rollback reached v3, where the commit it
# rolls back superseded the row IN PLACE -- so it cannot undo anything,
# and its v2 retire writes a TOMBSTONE into the shared metadata extent,
# which on v3 is the base-page/data pool. Measured: that block was
# ALLOCATED, so this is a v2-shaped record written OVER A LIVE v3 BLOCK.
# It does NOT destroy the fresh blob -- the v2 records are invisible to
# v3 resolution and the row still reads back bit-exact. And vol_v3_free_recipe_blocks
# reported success on a recipe it could not parse, so vol_v3_unlink
# reported success over blocks that were orphaned forever. Both legs
# assert on the DISK EFFECT, not on a return code alone.
	$(TESTENV) $(TESTISO) $(OUT)/invf-v2rb_rollback_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-no_v2_surface_test /tmp
# The CKP0 sweep checkpoint is gone (WP drop-ckp0-surface). Its slot
# is block 0 [0x220,0x258) -- a DIFFERENT region from the 32 MiB gap
# no_v2_surface_test scans, so it needs its own disk scan. The control
# cell plants a descriptor in the span and requires the scan to report
# it: a detector that has never gone red is not a detector.
	$(TESTENV) $(TESTISO) $(OUT)/invf-no_ckp0_surface_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-v2_open_test /tmp
# WP202: a builtin container lane that supersedes a file on v3 gave the
# superseded recipe's data blocks to nobody, while the containerpack
# lane released them. One implementation now, and this pins the premise
# (the row really moved in place) beside the effect (the blocks are free
# AND the file is still bit-exact).
	$(TESTENV) $(TESTISO) $(OUT)/invf-lane_release_test /tmp
# WP sweep-rollback-test-conflict: the in-process, BY-ADDRESS form of
# tools/test-sweep-publish-rollback.sh's assertion. That suite measures
# a net over a whole sweep, which cannot say WHICH blocks went missing;
# this one resolves the stranded set to pbas (allocated in the data
# region, named by no live recipe), asserts it did not grow at all, and
# keeps the original defect's fingerprint as blocks == 17 * segments --
# the number handed BACK. Leg 1 requires the sweep to have printed the
# rollback at all, so it cannot go green by never entering the state.
	$(TESTENV) $(TESTISO) $(OUT)/invf-sweep_publish_rollback_test /tmp
	# WP: rollback on a volume that holds a symlink. UNIT_SCRATCH, not a
	# compiled-in /srv path (WP204); the legs create their own dir under it.
	# No permission denial is depended on, so TESTISO's fake root is
	# harmless here.
	$(TESTENV) $(OUT)/invf-rollback_symlink_test $(UNIT_SCRATCH)
# The v3 KEY ORDERING. The base B+-tree, the delta log and the
# fold used to carry three byte-identical private comparators and the
# fold's delta/base merge is correct only while they agree. They are
# one function now (vol_key_cmp, volume_internal.h); this asserts it
# still orders exactly as before, that the merge property is real
# (with a control that breaks it on purpose), and that no second
# definition has crept back into src/core. No volume, no I/O, so it
# cannot be flaky.
	$(TESTENV) $(TESTISO) $(OUT)/invf-keycmp_test
# WP pba-ref-incremental: the pba reference map is the sole gate on
# every v3 block free, and v3 had no birth/death hook for it. The red
# leg (`wrongfree`) is the sequence that freed a live sharer's segment;
# `red`/`rednosweep` are the audit's (i)(ii)(iii) with and without the
# map-rebuild leg; `hookctl` publishes a second sharer through the
# recipe-publish path and unlinks the first.
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp wrongfree
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp hookctl
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp red
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp rednosweep
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp all
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp allnosweep
# WP-IO-LOCK: a PBA-FORM drain must free from the retire entry's own -1s,
# without a map rebuild. The phase arms the rebuild to fail, syncs, and
# requires the retired block to be free; the control proves the arming
# bites when a rebuild IS required.
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp replay
# WP wp/pbaref-skipped-row-is-not-exact: pba_ref_ensure SKIPPED an inode
# row it could not read, discarded the walk's status, and set
# pba_ref_stale = 0 -- the "this map is exact" flag -- on a map built
# from a partial view of the namespace. One unreadable row is a live
# reference the map does not hold, and a count that is missing one frees
# a block a live recipe still names. `skiprow` fails ONE inode-row read
# during the build (src/core/vol_btree.c, via the cross-TU
# invfs_vol_btree_fault_reload door) and shows the shared block freed
# under the surviving file; `skiprowctl` is the identical sequence with
# the fault off, so the damage is measured against the fault and not
# against the scenario. The countdown is SEARCHED, not fixed: how many
# row reads a build performs is the volume's business, and a hard-coded
# n goes stale silently and leaves the leg green on the healthy path.
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp skiprow
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp skiprowctl
# WP wp/unlink-takes-map-after-dirent-drop: vol_v3_unlink took the
# pba-ref map AFTER it had already dropped the dirent, and the map's
# build reaches an inode THROUGH ITS DIRENT (v3_walk_dir ->
# vol_v3_path_list_dir + vol_v3_path_lookup), so a rebuild taken after
# the delete cannot see the row whose blocks the -1 is about to
# subtract: count(P) comes back 1 where a correct map says 2, the -1
# reaches 0, and P is freed while the other sharer still names it.
# NO FAULT IS INJECTED -- that is the point of this leg. The rebuild
# is routine, because pba_ref_stale is set by any recipe publish
# (vol_btree.c:3881/3884), so publishing one more file arms it and an
# ordinary import is the whole trigger. `unlinkmapctl` is the
# identical sequence with nothing published in between, so the map is
# still exact, the ensure is a no-op, and the leg measures the
# ORDER rather than the scenario.
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp unlinkmap
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp unlinkmapctl
# WP wp/unlink-takes-map-after-dirent-drop, second site: the overwrite
# victim in vol_v3_rename took the map after ITS OWN dirent was dropped,
# with the same wrong comment ("while the row still names
# t_in.recipe_addr") and the same wrong free. C renamed onto B's name
# retires B, and the rebuild cannot reach B, so the shared segment is
# freed while A still names it. The control cannot be "no publish" --
# a rename needs its source inode, and creating it is what stales the
# map -- so it publishes the same file and then brings the map up to
# date by hand: same corpus, same rename, the only variable being
# whether the map is fresh or stale at retire time.
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp rename
	$(TESTENV) $(TESTISO) $(OUT)/invf-pbaref_test /tmp renamectl
# WP wp/dirs-free-before-publish: vol_v3_create_node freed the existing
# inode's blocks BEFORE it republished the row, so each of the four
# failure returns between the free and the publish left a LIVE row naming
# freed, re-allocatable blocks -- reachable from an ordinary O_TRUNC on
# a volume that cannot append a delta record.
#
# The legs are SEPARATE PROCESSES and `setup` writes the volume each time,
# so the arming (setenv at process start, before vol_open) is read on the
# FIRST vol_v3_inode_delta_put call in the process -- which is the
# truncate's, because nothing else publishes a row in that process. That
# is what lets the injector stay `static inline` with no reload helper.
# `red` must follow its `setup` and precede any leg that mkfs's afresh;
# `hookctl` mkfs's its own volume, so it goes last. `ok` asserts the
# pre-existing safe path still SUCCEEDS and still reclaims, which is the
# leg a fix that refuses every truncate would fail.
#
# The scratch dir is $(FRB_T), NOT /tmp, and that is load-bearing:
	# $(TESTISO) mounts a FRESH private tmpfs on /tmp for every single
	# command, so a phase's state cannot survive into the next one. build/ is
	# gitignored, inside the repo (which the wrapper keeps visible), and
	# per-worktree, so two concurrent `make test` runs cannot collide.
	$(TESTENV) $(TESTISO) $(OUT)/invf-dirs_free_before_publish_test $(FRB_T) setup
	$(TESTENV) $(TESTISO) $(OUT)/invf-dirs_free_before_publish_test $(FRB_T) red
	$(TESTENV) $(TESTISO) $(OUT)/invf-dirs_free_before_publish_test $(FRB_T) setup
	$(TESTENV) $(TESTISO) $(OUT)/invf-dirs_free_before_publish_test $(FRB_T) ok
	$(TESTENV) $(TESTISO) $(OUT)/invf-dirs_free_before_publish_test $(FRB_T) hookctl
	$(TESTENV) $(TESTISO) $(OUT)/invf-sibling_retire_test
# The container MEMBER BOUND is one number in the engine and eight
# mirrored copies in the container packs. Nothing noticed when they
# drifted -- a pack left at the old cap just declines every container
# over it, for that one container type, silently. Cross-checked here
# because a C unit test cannot see the eight sources the packs are
# compiled from.
	$(TESTENV) $(TESTISO) bash tools/test-cpack-max-members.sh
# WP140: the containerpack lane's COST SHAPE. p7z re-parses the whole
# 7z header on every extract, so a lane that exec'd it once per member
# was O(n^2) in the header size -- 13+ days at 84k members. The gate is
# a COUNT of header parses (the pack's own counter, plus the lane's own
# batch-vs-extract call count), never a wall clock: this box is shared
# and a timing threshold would flake with no code change. Carries its
# own red control -- the per-member extract arm -- and cmp's every
# member back against its source, because a parse-once path that
# spliced the wrong extents would pass a count assertion.
	$(TESTENV) $(TESTISO) bash tools/test-p7z-batch.sh

# The RS parity MATH, standalone: no volume, no v2, no filesystem.
# tools/test-seal.sh cannot do this -- the seal is v2-only and v2 is
# retired in 0.5.0, so that test SKIPs on every volume that can exist.
# Asserts determinism, bit-exact recovery from m erasures, refusal at
# m+1, and states the erasure-vs-error-correction boundary.
	$(TESTENV) $(OUT)/invf-rs_stability_test
# WP201: the native seal's unit gate (menu + group math at the menu shapes
# + strict footer/parity-header parser). No volume, no filesystem; the
# volume behaviour on top is tools/test-seal.sh's job.
	$(TESTENV) $(TESTISO) $(OUT)/invf-seal_test
# WP201: the seal footer/parity-header parse, fuzzed against the shipped
# functions under ASan+UBSan (deterministic PRNG sweep; same args, same run).
	$(TESTENV) $(TESTISO) bash tools/run-sealfuzz-gate.sh
# WP129: the GZR gzip header parse, under ASan+UBSan, against the real
# engine function and the generated seed corpus. This gate is what keeps
# the 18-byte over-read out; the libFuzzer soak (make gzhdrfuzz-soak) is
# the depth behind it, but it needs clang and so cannot be a build-
# anywhere requirement.
	$(TESTENV) $(TESTISO) bash tools/run-gzhdr-gate.sh
# The same parser again, through the PUBLIC engine entry point, with
# the malformed cases AND the well-formed ones. Built with sanitizers
# because on main the malformed cases are only a memory error, not a
# wrong return value -- an uninstrumented build would pass them. The
# accept leg is the one that matters commercially: a bounds check
# that started refusing valid gzip would cost compression silently.
	ASAN_OPTIONS=$(GZHDR_TEST_ASAN) $(TESTENV) $(TESTISO) $(OUT)/invf-gz_header_test
# WP121: the orphan collector is DEFAULT OFF, so the unit run proves the
# gate (subprocess with a clean env) and the on-disk geometry of a
# volume that was built, reclaimed and then damaged -- the damage leg
# is what a wrong liveness predicate cannot survive.
	$(TESTENV) $(TESTISO) bash tools/test-orphan-reclaim.sh
	$(OUT)/invf-fold --version >/dev/null
	$(TESTENV) $(TESTISO) $(OUT)/invf-fold_mt_test /tmp
# WP138: invf-import must never DROP a path without naming it. This is
# the silent-absence shape -- run as an ordinary user, /etc/shadow and
# every other root-only path were skipped, the tool exited 0, and
# invf-fsck reported OK on the volume because nothing in it references
# what is missing. The suite builds the fixture as the ordinary user
# and mode-denies it to itself, so it needs no root and no privileges:
# the kernel returns the same EACCES, at the same line, for the same
# reason. It asserts BOTH that each unreadable path is absent AND that
# it is named, because either half alone passes on the old code.
#
# NOT $(TESTISO), for the invf-helper_exec_test reason: unshare -r maps
# the caller to uid 0 in a namespace whose uid map holds exactly one
# uid, so the suite would see a fake root, its fixture's mode-000 files
# would be readable, and every leg would pass VACUOUSLY. A suite that
# needs to BE the ordinary user whose /etc/shadow is unreadable cannot
# be run as an isolation wrapper's fake root. It needs no isolation
# either -- a private mktemp -d under /dev/shm and a trap, no fixed
# path, nothing in /tmp. If it does land on a real uid 0 it re-execs
# itself as nobody via setpriv, and declines loudly if it cannot.
	$(TESTENV) bash tools/test-import-skip-report.sh
# The v3 batch REGISTRY is a block owner in its own right, not just the
# recipes that point into a batch. When the savepoint reclaim freed a
# block the registry still owned, the block went straight back to the
# shared free pool and this same sweep's stage-6 tz_v3_gc freed it again
# through the row it never dropped -- by then as a live base B+-tree page,
# which cost a file its recipe (fuzz seed 0x5e9, image 1, 81 ops). The
# window is intra-sweep, so the suite drives the sweep's own prepare and
# reads the bitmap; leg 3 is what keeps a veto from passing as a fix.
	$(TESTENV) $(TESTISO) bash tools/test-batch-owner.sh
# WP123: the RT30 reader must refuse a root slot whose block the
# allocation bitmap reports as free. The suite carries its own red
# control so a no-op fix cannot pass it.
	$(TESTENV) $(TESTISO) bash tools/test-rt-slot-alloc.sh
# Two RT30 slots at the same gen are TWO different things: both slots
# naming ONE root is what an ordinary rollback produces (clean, and it
# used to be reported DAMAGED with exit 3), while two DISTINCT pages
# at one gen is a real ambiguous publish and must still be caught. The
# negative leg is the one that stops a fix which silences the tiebreak
# outright; the red control proves the false positive was real.
	$(TESTENV) $(TESTISO) bash tools/test-rt-same-root.sh
# The ANC0 tail anchor: a second LOCATION for the block-0 descriptors.
# The suite carries its own red control (a volume with no anchor must
# never have its tail block written), so a no-op cannot pass it.
	$(TESTENV) $(TESTISO) bash tools/test-meta-anchor.sh
# A v3 sweep transform that cannot publish its new recipe must ROLL BACK
# the segments it wrote, not leave them allocated and unreferenced. The
# suite drives the volume to the exact state (a file whose per-segment
# remap runs but whose recipe publish has nowhere to go) and asserts
# the free-block count does not drop across the sweep; pre-fix it drops
# by 17 per orphaned segment and nothing ever gives them back.
	$(TESTENV) $(TESTISO) bash tools/test-sweep-publish-rollback.sh
# WP612: sweep-lane superseded frees ride retire-on-fence (the WP607 shape
# for the offline lanes). A TAR-heavy corpus is swept twice: sweep #1 pins
# (savepoint window, AGENTS.md 2.5 -- no rise expected), sweep #2 must
# discharge the window (free rises substantially); every file must invf-cat
# byte-identical (no dangling live recipe), fsck must stay clean, and
# unclaimed must not grow across the pair.
	$(TESTENV) $(TESTISO) bash tools/test-sweep-lane-retire.sh
# WP613: torn-segment salvage is explicit and loud. Multi-segment big1 +
# single-segment single are torn (payload byte vs framed CRC): both read
# EIO, verify names them, fsck ledger names 2x segment-torn; --cut
# --dry-run plans without mutating; --cut salvages big1 to its exact
# 128 KiB prefix, refuses to empty single, control stays bit-exact.
	$(TESTENV) $(TESTISO) bash tools/test-contentcut.sh
# WP630: fence-failure doom leaves a delete-retire live across recreate, so the
# next fence collects it twice (double -1 on a shared pba, EIO on live data).
# This is the deterministic, rootless, seconds-long repro of the leg5 defect
# class, and it is RED on main: leg 2 fails with "shared pba refcount 0 under
# live sharer". It was registered in no tier at all, so the defect was neither
# fixed nor seen.
#
# FIXED (WP630-OWN-REFS): leg 2 used to fail with 'shared pba refcount 0 under
# live sharer' -- the retire drain rebuilt the reference map from the LIVE rows,
# and a retire entry's row is already gone by then, so the entry's own -1 landed
# on a survivor's reference and freed blocks under a live file. The drain now
# charges what the collected entries still own before their -1s (vol_delta.c,
# charge_recipe_refs). The suite ran under WP630_EXPECT_RED=1 while the defect
# was open; the flag is gone, so this leg is a hard gate again.
	$(TESTENV) bash tools/test-fence-doom-doubleretire.sh
# WP604: a vol_unlink that fails must not mutate (rc==0 iff the namespace
# changed). Sealed volume, one post-seal write, then a fault-armed unlink:
# pre-fix the recipe-free failure returned -1 with the dirent already gone.
# The suite asserts the rollback (rc!=0, name present, bit-exact, fsck OK)
# on both the last-link and the hardlink path, plus untouched success paths.
	$(TESTENV) $(TESTISO) bash tools/test-unlink-rollback.sh
# WP610: the six namespace mutators WP606/607 did not wrap (mkdir, mknod,
# symlink, link, rmdir, truncate) fail clean. Verdict, proven per handler
# in src/cli/handler_doom_test.c: every delta failure inside
# vol_delta_append dooms inline (WP606), none of the six engines reads
# after staging (the rename GHOST shape), the commit stages delta only at
# commit time, and the sole net-growth path (hardlink compensation)
# stages a byte-identical null record — so all six are left unwrapped
# (a FUSE doom would endanger ensure_path parents + innocent pending)
# and these legs are the proof: each faults its op mid-way and asserts
# vol_delta_pending() back at baseline, the namespace unchanged, and
# byte-exact survivors. `verify` reopens clean after the whole sequence;
# tools/test-handler-doom.sh adds the fsck-OK half under run-e2e.sh.
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) hookctl
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) setup
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) mkdir_put
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) mkdir_eexist
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) mknod_put
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) symlink_put
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) symlink_store
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) link_put
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) link_ok
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) rmdir_full
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) rmdir_missing
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) rmdir_ok
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) truncate_put
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) truncate_store
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) truncate_ok
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) resize_put
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) resize_ok
	$(TESTENV) $(TESTISO) $(OUT)/invf-handler_doom_test $(HD_T) verify
	$(TESTENV) $(TESTISO) $(OUT)/invf-deflate_repro_test
# WP203: pack signatures v1 — RFC 8032 vectors, round trip, malformed
# sidecars, gate matrix. Pure unit (fixture dirs under argv /tmp), so
# TESTISO isolation is harmless.
	$(TESTENV) $(TESTISO) $(OUT)/invf-pack_sign_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-plugin_host_test
	$(TESTENV) $(TESTISO) $(OUT)/invf-plugin_mt_test
# Built-but-never-run until now: invf-plugin-host only ran via this
# smoke script, which no gate invoked. check-test-shards caught it.
	$(TESTENV) $(TESTISO) bash tools/plugin-daemon-smoke.sh
	$(TESTENV) $(TESTISO) $(OUT)/invf-ivpack_packs_test
# WP625: in-process loader trust matrix (opt-in/origin/signature gates +
# hostile-.so probe legs + estimate routing). Fixture dirs under argv /tmp.
	$(TESTENV) $(TESTISO) $(OUT)/invf-dlopen_trust_test /tmp
	$(TESTENV) $(TESTISO) $(OUT)/invf-concat_reflink_test /tmp
	$(TESTENV) $(TESTISO) bash tools/test-reflink-concat.sh
	$(TESTENV) $(TESTISO) bash tools/test-sweep-ui.sh
	$(TESTENV) $(TESTISO) bash tools/lint-test-heredocs.sh
	$(TESTENV) bash tools/check-repo-hygiene.sh
# WP112: the vendored codecpacks (tools/codecpacks/) and the registry
# repo's codecpacks/<name>/<version>/ are two copies of the same packs
# with nothing cross-checking them; a manifest bug in the registry
# (qcow2 `map {in}`, no `decomp_gen`) shipped unnoticed for exactly
# that reason. This line is what makes the next one loud. A host with
# no registry checkout gets a loud SKIP on stderr, not a silent pass;
# `make check-codecpacks` is the strict form.
	$(TESTENV) bash tools/check-codecpack-sync.sh


# repo hygiene is also a standalone gate, for when you do not want a rebuild
# The vol_spt0 defect class (2026-11-27): a comparison against a string literal
# that is SHORTER than the length compared, so the answer comes from whatever
# .rodata follows and depends on the link layout. It was invisible in review and
# flipped between builds; the checker carries its own red control and exits 3 if
# that control ever stops firing.
check-literals:
	python3 tools/check-literal-lengths.py $(SRC)

check-hygiene: check-literals
	$(TESTENV) bash tools/check-repo-hygiene.sh

# WP112: vendored-codecpack / registry drift, strict (no registry = fail).
# Point it at a checkout with INVFS_CODECPACK_REGISTRY=<path>.
check-codecpacks:
	INVFS_CODECPACK_STRICT=1 bash tools/check-codecpack-sync.sh

# test-packs: the pack-subject suites in one place (owner decision: packs
# get their own tier as codecpack work grows). Membership rule: the suite's
# SUBJECT is packs -- pack lanes, pack archives, the plugin runtime, the
# self-hosting loop -- not merely suites that touch a pack helper.
# test-pngflac qualifies on the boundary (jxlest resolution + PNGR/JXL
# interplay); test-exercarve does not (its subject is carving).
# Invocation mirrors each suite's existing gate (run-e2e.sh isolation
# where the e2e tier uses it, direct TESTENV where the shards do), so this
# target introduces no new execution context. The e2e list below stays the
# list of record; this is a focused alias for pack work.
test-packs: all
	$(TESTENV) bash tools/run-e2e.sh tools/test-pack-sign.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-containerpack.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-cpack-mcost-bitexact.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-cpack-map-consolidation.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-ivpacks.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-jxl.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-pngflac.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-fatpacks.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-sweepboot.sh
	$(TESTENV) $(TESTISO) bash tools/test-cpack-max-members.sh
	$(TESTENV) $(TESTISO) bash tools/plugin-daemon-smoke.sh

# e2e tier: tmpfs images under /dev/shm; test-jxl needs cjxl/djxl installed
# meta_probe is a mutating debug probe for e2e suites, not a user tool:
# it ships in no package (off the TOOLS list) but e2e builds it.
e2e: all $(OUT)/meta_probe
	$(TESTENV) bash tools/run-e2e.sh tools/test-textzone.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-dedupe.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-recshare.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-rename-siblings.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-heat.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-seal.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-jxl.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-pngflac.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-rawimg.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-binbatch.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-conbatch.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-exercarve.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-containerpack.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-cpack-mcost-bitexact.sh
# WP-CPACK-MAP-CONSOLIDATION: the container member map's ONE source of truth.
# Leg 1 is a grep-shaped gate over src/core/vol_cpack.c (every member-payload
# read goes through cpack_member_read), the rest are real volumes: kind-4
# round trips (leaf / blob / nested / map-less), the legacy leaf-list volume,
# the env-independence legs, and ext4fs in leaf mode over three sweeps. The
# old-reader leg is opt-in (INVFS_OLD_BIN) because it needs a pre-change build.
	$(TESTENV) bash tools/run-e2e.sh tools/test-cpack-map-consolidation.sh
# WP-CPACK-HOSTIO-V3 / ADR-015: the ABI v3 host-I/O lane. Its acceptance is a
# 1 MiB scratch root -- the pin cannot fit, the members can -- so it proves
# that a v3 pack decomposes a container the sweep never materializes, and its
# control leg (INVFS_CPACK_HOSTIO=0) proves the same run refuses without it.
# Also covers the v2 gate, the solid verdict and a member larger than the
# sweep's peak RSS. Needs an unprivileged mount namespace (the 1 MiB tmpfs),
# which the runner's ISOLATED mode is.
	$(TESTENV) bash tools/run-e2e.sh tools/test-cpack-hostio.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-sandbox.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-helper-isolation.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-rawdisk.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-why.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-sbin-shims.sh
# WP629: the Debian boot harness assembles its kernel cmdline (six
# systemd.mask= units + the opt-in systemd-shutdown debug trio) before any
# preflight, so INVFS_DEB_PRINT_CMDLINE can print it. This gate asserts the
# assembly byte for byte without a QEMU guest, a kernel, an initramfs or a
# volume -- about a second, and it is the only coverage of that string short
# of paying ~850 s for an import. Hermetic: no root, no /dev/shm, no loop.
	$(TESTENV) bash tools/run-e2e.sh tools/test-debian-cmdline.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-pack-volume.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-block0-layout.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-pack-sign.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-readdirplus.sh
# WP114: the packaging gate. INVFS_PKG_DEB=0 keeps it off the full
# compile inside dpkg-buildpackage (that is `make test`'s job, not this
# one's); INVFS_PKG_DEB=1 builds the real .deb and inspects it, and is
# what a release should be cut with.
	$(TESTENV) INVFS_PKG_DEB=0 bash tools/run-e2e.sh tools/test-packaging.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-ext4fs.sh
# WP-JOURNAL: the ext4fs pack's `classify` map has to call the JOURNAL (inode 8)
# and the resize inode (7) meta_structure, or `invf-mkfs --absorb` publishes an
# image whose journal was left zero and it does not open at all
# (e2fsck: "Superblock has an invalid journal (inode 8)", "Cannot proceed").
# Offline image suite (mkfs --reserve + absorb publish + invf-cat + e2fsck -n),
# no FUSE, no root, no loop device; its red legs prove both the map assertion
# and the e2fsck acceptance can fail.
	$(TESTENV) bash tools/run-e2e.sh tools/test-absorb-ext4.sh
# WP-ABSORB commit stage: the in-place adoption, end to end. 128 MiB ext4 becomes an
# InvFS volume holding it as old.ext4, which must be BYTE-IDENTICAL and open under
# e2fsck -fn; a source with no free space must be refused by name. Needs root (loop)
# and skips LOUDLY without it, so the suite names its own absence instead of passing.
	$(TESTENV) $(TESTISO) bash tools/test-absorb-commit.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-fatfs.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-xfs.sh
# WP-XFS-CLASSIFY: the xfs pack's CLI-only `classify` command (GCFG table).
# Fixtures are real, populated XFS images (loop-mounted to write the tree, then
# classified as files) under the geometries the pack's walk has distinct code
# for, and every table is checked against `xfs_db -r` rather than against
# itself: garbage must lie in the by-block btree's free space and must cover it
# exactly, member must be allocated, and zero_verified is re-read here and then
# poked (one byte written into a garbage block must flip the flag and split the
# run). LOCKED by pattern: it mounts, and it uses sudo.
	$(TESTENV) bash tools/run-e2e.sh tools/test-xfs-classify.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-ntfs.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-ntfs-big.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-vdi.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-resize.sh
# WP-CONVERT-EXT4: `invf-convert` — an ext4 image -> a fresh InvFS volume, and
# the comparison that has to come with it (every path: type, size, mode, uid,
# gid, mtime to the nanosecond, BLAKE3 of the content, symlink targets,
# hardlink partition, xattrs). LOCKED (sudo + losetup + a fuse mount). Its
# real-world leg is opt-in (INVFS_CONVERT_REAL=1): ~700 s to convert and
# ~180 s to verify a 2.5 GiB rootfs is a measurement, not a per-push gate.
	$(TESTENV) bash tools/run-e2e.sh tools/test-convert-ext4.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-rollback.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-watermark.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-usr1-savepoint.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-dynzone.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-imagelock.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-put-failure.sh
# WP610: mkdir/mknod/symlink/link/rmdir/truncate fail clean (no retained
# delta records, namespaces unchanged, survivors byte-exact, fsck OK).
# Offline image suite (phase binary + fsck), no FUSE/dm/root needed.
	$(TESTENV) bash tools/run-e2e.sh tools/test-handler-doom.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-verify-size.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-p7z.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-qcow2.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-qcow2-zlib.sh
# WP637: the wim container pack. Offline image suite (pack CLI + mkfs/import/
# sweep/fsck), no FUSE, no root, no loop device; its corpus leg grades a REAL
# Microsoft boot.wim out of an ISO when the host has one and skips loudly when
# it does not -- which is how it found that the lane declined every real WIM.
	$(TESTENV) bash tools/run-e2e.sh tools/test-wim.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-ivpacks.sh
# tools/test-sweepboot.sh was written in the WP23 era and never put in
# a target or a workflow, so it counted as coverage and ran nowhere.
# It is the only gate on `invf-sweep --extract-packs` and on the
# self-hosting loop it exists for (the volume carrying the codecpacks
# that decompose it), and it needs nothing this tier lacks: no FUSE,
# no sudo, no loop device, no network -- it is an offline image suite,
# so it belongs in the plain `e2e` list rather than beside `flakey`.
# Verified green on its first run under run-e2e.sh (2026-09-30); the
# "remains RED on main" note in INCIDENTS.md predates the WP101
# `--seal` migration and is stale.
	$(TESTENV) bash tools/run-e2e.sh tools/test-sweepboot.sh
# tools/test-gate-c.sh: the ENOSPC tier. Floor breach -> READONLY flip ->
# invf-sweep -> space-latch auto-release makes the volume writable again,
# two writers racing the reserve, and writes landing while the daemon
# sweeps. No external tooling (python3 + fusermount3), so it belongs in
# the plain list. It was in no target and no workflow; read end to end
# and run under run-e2e.sh before wiring (green on the first run,
# 2026-09-30 -- but two of its legs only became assertions in the same
# commit; see that commit's message).
	$(TESTENV) bash tools/run-e2e.sh tools/test-gate-c.sh
# tools/test-gate-d2.sh: the concurrency tier. Two writers on one file,
# ten writers on ten files, and a daemon sweep pass running against a
# live appender. Also in no target and no workflow before this; it is a
# LOCKED suite (generic /tmp/opencode mountpoint), which run-e2e.sh
# serialises on the global lock. Read end to end and run under
# run-e2e.sh before wiring -- green, but only after its D2c leg was
# given the assertion it claimed to have (see that commit).
	$(TESTENV) bash tools/run-e2e.sh tools/test-gate-d2.sh
# tools/test-fuse-sweep-thread.sh: the daemon must HAVE its background
# sweep thread. It was created before fuse_daemonize, so fork kept it in
# the parent and the daemon had no consumer for g_sweep_now at all --
# `kill -USR1`, the user.invfs.sweep xattr, the raw_watermark ladder and
# the on-demand pending drain were all silent no-ops, and no in-FUSE pass
# could arm a rollback window (AGENTS.md 2.5/2.6 promised all of it).
# LOCKED (its `id -u` preflight refuses root, which is a real requirement
# -- the daemon is its own object-level permission authority), so it
# serialises on the global lock. Asserts EFFECTS (thread table, save
# point, a rollback that restores) not log lines: a daemonized daemon
# sends its own stderr to /dev/null, so a log assertion could not tell
# "broken" from "not logged".
	$(TESTENV) bash tools/run-e2e.sh tools/test-fuse-sweep-thread.sh green
	$(TESTENV) bash tools/run-e2e.sh tools/test-fuzz.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-writepath.sh
# tools/test-writeback-stall.sh (WP626): the 1 Hz on-demand drain must YIELD to
# a live foreground write path instead of holding g_io_lock across the whole
# pending set. Every FUSE_WRITE/.flush/.fsync needs that lock, so the drain's
# unbounded hold is the shutdown writeback wedge (INCIDENTS.md, "CI debian
# shutdown saga", layer 3). ISOLATED: foreground mounts under /dev/shm, no
# sudo, no loop, no /tmp paths. Asserts the shipped default (env unset), the
# deferral actually firing (its own log line), a foreground commit under
# WP626_LAT_LIMIT_MS while the storm runs, and LIVENESS -- the drain resumes
# on its own once the write path goes quiet, because a deferral that never
# ends would be a leak rather than a yield. Its second leg runs the pre-WP626
# shape (INVFS_SWEEP_DRAIN_DEFER=0) as an A/B control and reports it, so the
# numbers have something to be read against on the machine at hand.
	$(TESTENV) bash tools/run-e2e.sh tools/test-writeback-stall.sh
# tools/test-sigterm-exit.sh (WP623): SIGTERM disposition. A plain mount
# must exit within seconds on SIGTERM (idle and mid-sweep) with the volume
# CLEAN; a survive_term boot-root mount must ignore SIGTERM (unchanged)
# while carrying systemd's '@' root-storage-daemon mark so a systemd guest
# shutdown skips it in both kill broadcasts instead of waiting ~90s and
# then SIGKILLing its own root (CI debian serial: TERM 187s, "Waiting for
# process: 98 (invf-fuse)" 200s, SIGKILL 280s, silence, no Power down).
# ISOLATED (foreground mounts under /dev/shm, pid-tracked, no /tmp/ paths).
	$(TESTENV) bash tools/run-e2e.sh tools/test-sigterm-exit.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-acl.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-flushfail.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-sweep-flushfail.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-multidev.sh
	$(TESTENV) bash tools/run-e2e.sh tools/test-mkstemp.sh

# WP22b flakey tier: power-loss / unstable-device soak on dm-flakey over a
# loop device. Standalone on purpose (needs passwordless sudo + dm-flakey,
# takes minutes) — NOT part of `make e2e`. It is a LOCKED suite (sudo +
# losetup + shared /tmp), so it goes through the same runner as `make e2e`
# and serialises on the global lock instead of clobbering shared /dev/shm and
# /tmp. No `sudo -v` warm-up here on purpose: the suite uses `sudo -n`
# throughout and preflights with `sudo -n true` (exit 2 if unavailable),
# whereas `sudo -v` would demand a password and fail without a tty.
#   knobs: FLAKEY_SEED=20260831 FLAKEY_SOAK_S=210 FLAKEY_ONLY=<leg>
flakey:
	$(TESTENV) bash tools/run-e2e.sh tools/test-flakey.sh

# ---- release --------------------------------------------------------------
# Build the host-installer release artifact consumed by packaging/bootstrap.sh
# and by the Arch/Gentoo/Void recipes:
#   dist/invfs-<ver>-<arch>.tar.zst   (bin + packaging tree; codecpacks come
#                                      separately via invf-pack / registry)
#   dist/SHA256SUMS
#   dist/SHA256SUMS.sig   (detached ed25519, when SIGNING_KEY is given)
# bootstrap.sh downloads all of it and verifies SHA256 before unpack/exec.
#
# Signing is opt-in and never silently skipped: without SIGNING_KEY the
# artifact is unsigned and the build says so on stdout, because an unsigned
# release is exactly the thing the author must not publish by accident.
#   make release SIGNING_KEY=/path/to/invfs-signing.ed25519
ARCH ?= $(shell uname -m)
RELEASE_VERSION ?= $(VERSION)
RELEASE_NAME := invfs-$(RELEASE_VERSION)-$(ARCH)
DIST ?= dist
RELEASE_DIR := $(DIST)/$(RELEASE_NAME)
SIGNING_KEY ?=

# A release ships the shipping binary, never a debug one: `all` reuses
# whatever objects are already in build/, so a tree previously built
# with CORRUPT_DEBUG=1 or PERF=1 would otherwise ship tracing/counters
# (observed: guest serial full of [CD ...] lines from a flagged CORE).
# This prerequisite runs before `all` (left to right) and removes the
# flag stamps, forcing every flag-dependent object to rebuild unflagged;
# the stamp rules cover all such call sites.
.PHONY: unflag
unflag:
	rm -f $(OBJ)/.cd-1 $(OBJ)/.perf-1

release: unflag all
	rm -rf $(RELEASE_DIR) $(DIST)/$(RELEASE_NAME).tar.zst $(DIST)/SHA256SUMS \
	       $(DIST)/SHA256SUMS.sig
	mkdir -p $(RELEASE_DIR)/tools $(RELEASE_DIR)/bin
# Ship EXACTLY $(TOOLS), not the whole bin/. `all` also builds ~23 unit
# harnesses (invf-anchor_test, invf-delta_test, invf-ivpack_packs_test,
# gzhdrfuzz, ...) into bin/, and packaging/install.sh installs
# `bin/invf-*` -- so a `cp -a bin` shipped every one of those test
# binaries into the user-facing package on all four targets. $(TOOLS) is
# this repo's own definition of what ships; use it as the single filter
# rather than maintaining an exclusion list (which is how
# invf-codec_test/invf-fuzz came to be special-cased before).
	@for t in $(TOOLS); do \
	    install -m755 $(OUT)/$$t $(RELEASE_DIR)/bin/ || exit 1; \
	done
	cp -a packaging $(RELEASE_DIR)/packaging
# The target-native RECIPES are not payload -- they are inputs to build a
# package, and packaging/install.sh never reads them. Leaving them in
# would also make the release a fixed-point problem: each recipe pins
# the artifact's digest, and the artifact contains the recipe, so
# pasting a digest in would change the digest. What install.sh actually
# needs (install.sh, man/, systemd/, dracut/, mkinitcpio/, and the two
# debian/invfs.initramfs-* payload files) all stays.
	rm -f $(RELEASE_DIR)/packaging/PKGBUILD \
	      $(RELEASE_DIR)/packaging/invfs.spec
	rm -rf $(RELEASE_DIR)/packaging/gentoo $(RELEASE_DIR)/packaging/void $(RELEASE_DIR)/packaging/alpine
	rm -f $(RELEASE_DIR)/packaging/debian/rules \
	      $(RELEASE_DIR)/packaging/debian/control \
	      $(RELEASE_DIR)/packaging/debian/changelog \
	      $(RELEASE_DIR)/packaging/debian/copyright \
	      $(RELEASE_DIR)/packaging/debian/install
	cp -a tools/sbin $(RELEASE_DIR)/tools/sbin
	install -m755 tools/mkinitramfs.sh tools/initramfs-init.sh tools/verify-initramfs.sh $(RELEASE_DIR)/tools/
	install -m644 tools/ntfs-normalize.py $(RELEASE_DIR)/tools/
	install -m755 bin/busybox-static $(RELEASE_DIR)/bin/
	cd $(RELEASE_DIR)/tools && sed -i 's/\r$$//' mkinitramfs.sh initramfs-init.sh verify-initramfs.sh
	find $(RELEASE_DIR)/tools/sbin $(RELEASE_DIR)/packaging -type f -exec sed -i 's/\r$$//' {} + 2>/dev/null || true
	printf '%s\n' '$(RELEASE_VERSION)' > $(RELEASE_DIR)/VERSION
# owner/mtime pinned so a rebuild of the same tree is byte-identical.
# zstd runs single-threaded on purpose: multi-threaded output depends on
# the worker count, so -T0 would make the same tree hash differently on
# different machines. The tarball is small; -T1 costs seconds.
	tar --sort=name --owner=0 --group=0 --numeric-owner \
	    --mtime='@$(if $(strip $(SOURCE_DATE_EPOCH)),$(SOURCE_DATE_EPOCH),0)' -C $(DIST) -cf - $(RELEASE_NAME) \
		| zstd -q --threads=1 -19 -f -o $(DIST)/$(RELEASE_NAME).tar.zst
	( cd $(DIST) && sha256sum $(RELEASE_NAME).tar.zst > SHA256SUMS )
# detach-sign SHA256SUMS (which pins the artifact) -- never the tarball
# directly, so one signature covers every file published under the tag.
#
# WP114: this block used to print "signed" after an `sq` invocation that
# had silently failed (wrong flag names, and `sq sign --signer-file`
# wants a SECRET key file, not an armored public one), so a release
# could be announced as signed with no .sig on disk at all. The rule now
# is: SIGNING_KEY means a signature is produced AND verifies, or the
# build fails. Verify-after-sign is the whole point.
	@if [ -z "$(SIGNING_KEY)" ]; then \
	    echo "release: NOTE: UNSIGNED (no SIGNING_KEY= given); do not publish this"; \
	elif command -v gpg >/dev/null 2>&1; then \
	    rm -f $(DIST)/SHA256SUMS.sig; \
	    gpg --batch --yes --local-user "$(SIGNING_KEY)" \
	        --output $(DIST)/SHA256SUMS.sig \
	        --detach-sign $(DIST)/SHA256SUMS || \
	        { echo "release: gpg failed to sign; aborting" >&2; exit 1; }; \
	    gpg --batch --verify $(DIST)/SHA256SUMS.sig $(DIST)/SHA256SUMS >/dev/null 2>&1 || \
	        { echo "release: signature does not verify; aborting (not publishing an unverified sig)" >&2; exit 1; }; \
	    echo "release: signed + verified SHA256SUMS -> $(DIST)/SHA256SUMS.sig"; \
	else \
	    echo "release: SIGNING_KEY set but gpg(1) not found; cannot sign" >&2; \
	    exit 1; \
	fi
	@echo "release: $(DIST)/$(RELEASE_NAME).tar.zst"
	@cat $(DIST)/SHA256SUMS

# The target-native recipes pin the artifact's digest, and pinning it by
# hand is how a release ships with a stale hash that nobody notices until a
# user gets a checksum error. This prints the exact lines to paste after
# each release:
#   make release && make release-sums
# into packaging/PKGBUILD (sha256sums), packaging/gentoo/invfs-<v>.ebuild
# (BLAKE2B_256 and SIZE) and packaging/void/files/ (the
# .sha256 xbps-src checks).
release-sums: release
# The Gentoo ebuild pins BLAKE2b-256 (32-byte digest) independently of
# SHA256SUMS, using `b2sum -l 256`, plus the archive byte size.
	@s=$$(cut -d' ' -f1 $(DIST)/SHA256SUMS); n=$(RELEASE_NAME); \
	gv='$(RELEASE_VERSION)'; gv=$${gv#v}; gv=$$(printf '%s' "$$gv" | sed 's/-rc/_rc/'); \
	f=$(DIST)/$$n.tar.zst; \
	echo "artifact: $$n"; \
	echo; echo "# packaging/PKGBUILD"; \
	printf "sha256sums=('%s'\n            '  %s')\n" "$$s" "$$n"; \
	echo; echo "# packaging/gentoo/invfs-$$gv.ebuild (BLAKE2b-256)"; \
	if command -v b2sum >/dev/null 2>&1; then \
	    sz=$$(wc -c < "$$f" | tr -d ' '); \
	    printf "BLAKE2B_256=\"%s\" SIZE=\"%s\"\n" "$$(b2sum -l 256 "$$f" | cut -d' ' -f1)" "$$sz"; \
	else \
	    echo "(install coreutils 'b2sum' to print the portage BLAKE2b-256 line)"; \
	fi; \
	echo; echo "# packaging/void/files/$$n.tar.zst.sha256"; \
	echo "$$s  $$n.tar.zst"; \
	echo; echo "(printed, not written: a digest of the tarball cannot live inside"; \
	echo " the tree the tarball is built from -- writing it there would change the"; \
	echo " tarball on the next run and make every release un-reproducible)"

# Reproducibility proof: build the release twice into separate staging
# dirs and require byte-identical tarballs. Green means the same commit
# always yields the same bytes, whatever the wall clock or core count.
# (The shared ./build objects are inputs to both runs; same flags and
# same epoch, so sharing them weakens nothing.)
release-verify:
	rm -rf /tmp/invfs-repro-a /tmp/invfs-repro-b
	@$(MAKE) release DIST=/tmp/invfs-repro-a RELEASE_VERSION='$(RELEASE_VERSION)' >/tmp/invfs-repro-a.log 2>&1 || { tail -n 20 /tmp/invfs-repro-a.log; exit 1; }
	@$(MAKE) release DIST=/tmp/invfs-repro-b RELEASE_VERSION='$(RELEASE_VERSION)' >/tmp/invfs-repro-b.log 2>&1 || { tail -n 20 /tmp/invfs-repro-b.log; exit 1; }
	@cmp /tmp/invfs-repro-a/$(RELEASE_NAME).tar.zst /tmp/invfs-repro-b/$(RELEASE_NAME).tar.zst && \
	    test "$$(cut -d' ' -f1 /tmp/invfs-repro-a/SHA256SUMS)" = "$$(cut -d' ' -f1 /tmp/invfs-repro-b/SHA256SUMS)" && \
	    echo "release-verify: PASS ($(RELEASE_NAME).tar.zst identical)"

# ---- docs -----------------------------------------------------------------
# ctags index (impl_docs/FUNCTIONS.md, TYPES.md, functions/, types/) plus the
# doxygen HTML browser (impl_docs/doxygen/html, gitignored). Requires doxygen
# (and graphviz for the call graphs) and ctags for the index. Everything this
# target produces is gitignored: the index is a view of the tree, not a document.
docs:
	$(TESTENV) bash tools/gen_impl_docs.sh
	doxygen Doxyfile

docs-clean:
	rm -rf impl_docs/doxygen

.PHONY: all clean test e2e fuzz flakey recipefuzz docs docs-clean release
-include $(wildcard $(OBJ)/*.d)

$(OUT)/invf-verbatim: $(OBJ)/invf-verbatim.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $< $(CORE_O) $(LDLIBS)
$(OBJ)/invf-verbatim.o: tools/invf-verbatim.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<
$(OUT)/invf-reconsolidate: $(OBJ)/invf-reconsolidate.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $< $(CORE_O) $(LDLIBS)
$(OBJ)/invf-reconsolidate.o: tools/invf-reconsolidate.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<
$(OUT)/invf-stats: $(OBJ)/invf-stats.o $(CORE_O)
	$(CC) $(CFLAGS) -Itools -o $@ $< $(CORE_O) $(LDLIBS)
$(OBJ)/invf-stats.o: tools/invf-stats.c | $(OBJ)
	$(CC) $(CFLAGS) -c -o $@ $<
$(OUT)/invf-stat: $(OUT)/invf-stats
	ln -sf invf-stats $@
