#!/bin/sh
# check-vol-find.sh — the ledger for the one collapsed value that has produced
# four separate defects.
#
# WHY THIS EXISTS. `vol_find` returns a uint64_t inode id. An inode id has no
# in-band error value, so a function returning one CANNOT report failure — and
# nothing in the language stops `if (!id)`. One collapsed meaning, "no such
# name" AND "the lookup could not be completed", produced four defects in four
# unrelated subsystems:
#
#   bd220cb  perm_check_cred read a failed lookup as "no ACL"   (fail-open)
#   3b6e171  RENAME_NOREPLACE overwrote the destination it was told to protect
#   7791a87  vol_write_begin lost have_old, so the commit never retired the
#            old recipe (space leak)
#   42ea0a6  table_sync_one_locked evicted a live name, so open/stat/read
#            returned ENOENT while readdir still listed it
#
# The shape is not a property of uint64_t and not a property of the callers.
# It is a property of the situation, and it will recur at the next call site
# nobody thought about.
#
# WHAT THIS DOES. It refuses a NEW `vol_find(` call site that does not say what
# it does with a failed lookup. Every existing site is on the ledger below with
# a verdict, so the population is visible and can only shrink:
#
#   ACTS   the caller DECIDES something from the result — evicts, frees,
#          overwrites, refuses, or reports. These are where a defect lives and
#          they want vol_find_rc.
#   SKIP   the caller merely skips work. Correct only because skipping is
#          harmless, which is an accident of the caller, not a guarantee.
#
# It is deliberately NOT a migration. Converting a site is a behavioural change
# and needs its own red control; that is the unit of work that has worked four
# times. This only makes sure no more are added silently.

set -u
cd "$(dirname "$0")/.." || exit 1

# ACTS = the result decides something. SKIP = merely skips work.
# Keep this sorted; it is the ledger.
#
# The entries are keyed by LINE NUMBER, so any edit that shifts a file turns
# correct entries STALE and the same sites UNMARKED -- four red builds in one day,
# none of them a semantic change. After moving code, re-point the entries with
# tools/check-vol-find-repoint.py --from <commit-whose-ledger-matched> instead of
# editing them by hand: it applies the diff's line delta, which cannot attach an
# entry to the wrong call site the way a nearest-neighbour search can.
LEDGER="
src/cli/acl_inherit_test.c:266:SKIP   # child_has_acl: measurement, fault spent
src/cli/acl_inherit_test.c:291:SKIP   # setup: aborts the test if the /p anchor is not found
src/cli/bang_name_test.c:146:SKIP   # live(): whether a name resolves IS the measurement -- the defect was a name that resolved when it should not have, so the oracle must be the lookup itself
src/cli/bang_name_test.c:168:SKIP   # reads_exact(): an unresolvable name is a FAILED byte-exact read, not a soft miss -- and WP141 made the exact-name lookup the FIRST thing vol_read_named does (src/core/vol_read.c), so a present file is never shadowed by a container member. An earlier version of this comment justified itself with the opposite claim (that vol_read_named reported a miss for a file present and intact); that was measured and REFUTED -- the defect was real but a different one, and it is fixed.
src/cli/bang_name_test.c:289:SKIP   # LEG A setup: the two inode ids are printed to show both names were distinct inodes before the unlink
src/cli/bang_name_test.c:290:SKIP   # LEG A setup: as above, for the bang name
src/cli/batch_owner_test.c:92:SKIP
src/cli/cat.c:95:SKIP
src/cli/cat.c:121:SKIP
src/cli/cpack_map_san_test.c:733:SKIP   # LEG: whether the LEGACY leaf list is present IS the measurement -- c032 exists to prove the legacy layout really is one, so a lookup that resolved nothing would fail the leg's precondition
src/cli/cpack_map_san_test.c:749:SKIP   # LEG: likewise, c033 must have NO leaf list; that absence is the claim the kind-4 leg makes (the map alone located every byte)
src/cli/cp.c:106:SKIP
src/cli/crc32c_test.c:364:ACTS  # LEG 4: a miss FAILS the test. Whether the name resolves IS the measurement -- a CRC bug that loses a written file on reopen shows up exactly here, so the result has to decide the assertion.
src/cli/crc32c_test.c:368:ACTS  # LEG 4: the diagnostic that names the name whose lookup missed. Reached only after :364 has already failed, so it reports rather than decides.
src/cli/crc32c_test.c:413:ACTS  # LEG 5: as :364, on the cross-machine reopen, where a miss is the reported symptom.
src/cli/crc32c_test.c:417:ACTS  # LEG 5: as :368, on the cross-machine reopen.
src/cli/fuse_fs.c:1904:SKIP   # readdirplus: snapshot/row miss degrades to NULL (kernel re-stats); the lookup decides nothing
src/cli/fuse_fs.c:2216:SKIP
src/cli/fuse_fs.c:3364:SKIP   # close stamp: re-read the row so a chmod during the open survives it
src/cli/fuse_fs.c:3379:SKIP
src/cli/fuse_fs.c:3619:SKIP
src/cli/fuse_fs.c:3691:SKIP
src/cli/fuse_fs.c:4028:SKIP
src/cli/fuse_fs.c:4264:SKIP
src/cli/fuse_fs.c:4352:SKIP
src/cli/fuse_fs.c:4387:SKIP
src/cli/fuse_fs.c:4418:SKIP
src/cli/fuse_fs.c:4644:SKIP   # invf_fallocate: vol_mark_pending ignores 0 on a concurrent unlink
src/cli/heat_walk_test.c:365:SKIP
src/cli/lane_release_test.c:243:SKIP
src/cli/ls.c:121:SKIP
src/cli/ls.c:135:SKIP
src/cli/otrunc_test.c:568:SKIP   # calibration: the armed lookup IS the assertion
src/cli/otrunc_test.c:572:SKIP   # calibration: the armed lookup IS the assertion
src/cli/pack.c:2919:SKIP   # list --volume: unreadable manifest skips the pack row
src/cli/pack.c:2952:SKIP   # list --volume: absent source marker just shows no [ivpack]/[raw]/[local] tag
src/cli/pack.c:3535:ACTS   # install --volume: present manifest refuses the duplicate (needs -y)
src/cli/read_named_test.c:254:SKIP   # setup: whether a name resolves IS the measurement -- same shape as bang_name_test.c:146
src/cli/read_named_test.c:258:SKIP   # setup: THE precondition of LEG A. The exact name must resolve, or the leg is not testing shadowing but absence
src/cli/read_named_test.c:305:SKIP   # LEG B setup: the exact name must be GONE, or the control is not a control
src/cli/read_named_test.c:378:SKIP   # LEG E setup: whether a name resolves IS the measurement -- the whole leg is that the bang name does not perturb the plain ones
src/cli/read_parallel_bitexact_test.c:427:SKIP
src/cli/rollback_symlink_test.c:207:SKIP
src/cli/rollback_symlink_test.c:223:SKIP
src/cli/rollback_symlink_test.c:256:ACTS
src/cli/rollback_symlink_test.c:283:ACTS
src/cli/rollback_symlink_test.c:314:SKIP
src/cli/rt_slot_test.c:623:ACTS
src/cli/sib_walk_test.c:199:SKIP   # rescan: whether a name resolves IS the measurement
src/cli/sib_walk_test.c:214:SKIP   # setup: create the bracketing directory only if absent
src/cli/sibling_retire_test.c:117:ACTS
src/cli/sibling_retire_test.c:158:ACTS
src/cli/sibling_retire_test.c:185:ACTS
src/cli/sibling_retire_test.c:196:ACTS
src/cli/sibling_retire_test.c:211:ACTS
src/cli/spn_broken_extent_test.c:148:SKIP   # setup: whether victim.bin resolves IS the fixture check -- the torn extent's blocks are what the capture is measured on
src/cli/spn_walk_tear_test.c:176:SKIP   # oracle: whether the victim resolves IS the setup check -- the walk is measured against this id
src/cli/sweep_bang_test.c:82:ACTS   # reads_exact(): same shape as bang_name_test.c:168, but a miss here decides an assertion -- it FAILS the test, which is the only thing that makes this oracle safe
src/cli/sweep_bang_test.c:115:ACTS  # the RAW precondition: a miss yields inode 0, whose zone is not RAW, so the precondition fails loudly rather than passing on an absent file
src/cli/sweep_bang_test.c:117:ACTS  # as :115, on the '!'-bearing name -- and this is the half that must not be able to pass vacuously
src/cli/sweep_bang_test.c:122:SKIP  # setup: marks whatever id the name resolves to; a miss marks 0, which is inert, and the sweep assertions downstream still fail
src/cli/sweep_bang_test.c:123:SKIP  # as :122
src/cli/sweep_bang_test.c:132:ACTS  # the control's own zone read: a miss is not TEXT, so all_text_a clears and the harness-live control FAILS -- the control cannot be satisfied by a name that is not there
src/cli/sweep_bang_test.c:133:ACTS  # as :132, on the '!'-bearing name: the red control's input
src/cli/sweep_collect_test.c:314:ACTS   # the measurement IS the lookup: a name that resolves to the wrong id fails the agreement count (same grading as crc32c_test LEG 4)
src/cli/table_sync_evict_test.c:342:SKIP
src/cli/tar_cap_test.c:182:SKIP
src/cli/tz_reg_collapse_test.c:158:SKIP   # oracle: whether the owner row resolves IS the fixture check -- the load is measured against this blob
src/cli/tz_registry_test.c:178:SKIP
src/cli/why.c:116:SKIP   # inspector: a miss aborts; the layout measurement needs the row, or there is nothing to report
src/cli/window_test.c:176:SKIP
src/cli/write_create_path_test.c:248:SKIP
src/core/vol_cpack.c:406:ACTS   # mat_copy_one: a missing pack member declines the whole staging (fail closed, no partial exec dir)
src/core/vol_cpack.c:2877:SKIP   # leaf list: absent means the historical per-inode layout, not a failure (cpack_leaf_parse returns 0)
src/core/vol_cpack.c:3589:SKIP   # member read: a miss aborts the slice
src/core/vol_cpack.c:3836:SKIP   # guard layout probe: '<name>!mbrblob' absent means the per-inode form, so the guard reads members as inodes
src/core/vol_cpack.c:4115:SKIP   # map load: miss declines the load
src/core/vol_cpack.c:4116:SKIP   # map load: miss declines the load
src/core/vol_cpack.c:4177:SKIP   # map load: the payload-sibling probe moved ABOVE the validate (a kind-4 entry bounds itself against the sibling's length), and an absent blob still means per-member inodes, moff stays NULL
src/core/vol_cpack.c:4299:SKIP   # map-gen probe: miss means no map (gen 0)
src/core/vol_cpack.c:4300:SKIP   # map-gen probe: unreadable map degrades to gen 0
src/core/vol_cpack.c:4907:SKIP   # leftover-sibling check: absent means nothing to purge (moved below the pin copy: the streamed read must not race the purge it precedes)
src/core/vol_cpack.c:5561:SKIP   # member commit (streamed): the member inode is looked up after vol_write_commit(), which does not hand its id back, so a miss means the commit failed and the container is abandoned
src/core/vol_cpack.c:5813:SKIP   # member sniff: miss skips the member
src/core/vol_cpack.c:5923:SKIP   # re-decompose identity guard: mismatch declines
src/core/vol_cpack.c:5938:SKIP   # nested purge probe: absent/unreadable skips the purge
src/core/vol_cpack.c:5939:SKIP   # nested purge probe: same lookup for the read
src/core/vol_cpack.c:5943:SKIP   # nested purge per member: absent means nothing to purge
src/core/vol_cpack.c:5964:SKIP   # size pre-scan: miss fails the read, skips the total
src/core/vol_cpack.c:6028:ACTS   # member table: miss aborts with error
src/core/vol_cpack.c:6056:SKIP   # rebuild layout probe: absent blob means per-member inodes
src/core/vol_cpack.c:6099:ACTS   # member rebuild: miss aborts with error
src/core/vol_exer.c:267:ACTS
src/core/vol_heat.c:687:SKIP
src/core/vol_png.c:1247:SKIP
src/core/vol_read.c:503:SKIP   # WP620 pngr_lane_pixels (NBLI half): a missing "name!nbli" reads EIO upstream, same shape as the :513 jxl twin -- the sibling a lane minted must exist
src/core/vol_read.c:518:SKIP
src/core/vol_read.c:1002:SKIP
src/core/vol_read.c:1019:SKIP
src/core/vol_read.c:1079:SKIP
src/core/vol_read.c:1154:SKIP
src/core/vol_read.c:1353:SKIP
src/core/vol_read.c:1391:ACTS
src/core/vol_read.c:1604:ACTS   # vol_read_named: the EXACT name decides. Found -> those are the bytes returned with status 0; absent -> the name is walked as a container path instead
src/core/vol_read.c:1611:SKIP
src/core/vol_read.c:1804:ACTS
src/core/vol_sweep.c:280:SKIP
src/core/vol_sweep.c:613:ACTS
src/core/vol_sweep.c:633:ACTS
src/core/vol_sweep.c:685:ACTS   # WP620 two-way PNG branch: either lane sibling present keeps its codec (a miss runs the lane for the knob's codec)
src/core/vol_sweep.c:2042:SKIP
src/core/vol_sweep.c:2121:ACTS   # name-snapshot hint: the result decides whether the hint is accepted as this inode's name, so a failed lookup must not be mistaken for a match
src/core/vol_textzone.c:808:SKIP
src/core/vol_tier.c:304:SKIP
src/core/volume.c:1283:SKIP   # reserve scan: direct .ivpack file lookup
src/core/volume.c:1304:SKIP   # reserve scan: manifest miss skips the pack; registration is the measurement
src/core/volume.c:1769:SKIP   # tier_owner / rawm_owner anchors (vol_open_inner)
src/core/volume.c:1770:SKIP   # shifted by the PERF_PROFILING counters in volume.c
src/recipes/zip.c:141:SKIP
src/recipes/zip.c:145:SKIP
"

fail=0
found_list=$(mktemp)
trap 'rm -f "$found_list"' EXIT

# Every non-definition call site, tests included: a test can hide the same
# mistake, and sibling_retire_test and rollback_symlink_test both do.
#
# The comment filter must match the CONTENT, not the start of the output line.
# grep -rn prints "file:line:content", so an anchored ^\s*\* can never match
# anything -- which is how eight ledger entries ended up being citations of
# call sites rather than call sites. A comment describing a retired API is a
# 1.7 doc bug, not a call, and counting it makes the ledger churn every time a
# comment is edited.
grep -rn 'vol_find[[:space:]]*(' src --include='*.c' --include='*.h' 2>/dev/null \
  | grep -vE 'vol_find_rc|vol_find_ex|vol_find_strict' \
  | grep -vE 'uint64_t vol_find\(' \
  | awk -F: '
      # a call site is code: the line is not a comment.
      { content = $0; sub(/^[^:]*:[0-9]+:/, "", content) }
      content ~ /^[[:space:]]*\*/      { next }   # block-comment continuation
      content ~ /^[[:space:]]*\/\//    { next }   # line comment
      content ~ /\/\*.*vol_find/        { next }   # block comment on this line
      # Deliberately NOT /*.*vol_find/: that also matches a POINTER
      # DEREFERENCE standing before the call -- "invfs_volume *v) { return
      # vol_find(...)" -- and it silently swallowed a real call site. The
      # detector has to have been SEEN failing, or it is not known to detect.
      { print $1 ":" $2 }
    ' \
  | sort -u > "$found_list"

if [ ! -s "$found_list" ]; then
  echo "check-vol-find: no vol_find call sites found — the grep is wrong, not the tree"
  exit 1
fi

# 1. Every site on the ledger must still exist. A ledger entry for a line that
#    moved is worse than no ledger: it looks current and is not.
while IFS=: read -r f n verdict; do
  [ -z "${f:-}" ] && continue
  if ! grep -qx "$f:$n" "$found_list"; then
    echo "check-vol-find: LEDGER STALE — $f:$n is marked $verdict but no call site is there."
    echo "                Re-point it or drop it; a ledger entry for a line that"
    echo "                moved looks current and is not."
    fail=1
  fi
done <<EOF
$LEDGER
EOF

# 2. Every real site must be on the ledger. This is the half that stops growth.
while read -r site; do
  [ -z "$site" ] && continue
  if ! printf '%s\n' "$LEDGER" | grep -q "^$site:"; then
    echo "check-vol-find: UNMARKED CALL SITE — $site calls vol_find and says nothing"
    echo "                about what it does when the lookup FAILS."
    echo "                Add a line to the ledger in this script:"
    echo "                    $site:ACTS   # the result decides something"
    echo "                    $site:SKIP   # it merely skips work"
    echo "                ACTS sites are where the four defects so far lived; if"
    echo "                yours is one, it wants vol_find_rc, not a ledger entry."
    fail=1
  fi
done < "$found_list"

acts=$(printf '%s\n' "$LEDGER" | grep -c ':ACTS' || true)
skips=$(printf '%s\n' "$LEDGER" | grep -c ':SKIP' || true)
if [ "$fail" -ne 0 ]; then
  echo "check-vol-find: FAILED (ledger: $acts ACTS, $skips SKIP)"
  exit 1
fi
echo "check-vol-find: ok ($acts ACTS, $skips SKIP, $(wc -l < "$found_list" | tr -d ' ') call sites on the ledger)"
