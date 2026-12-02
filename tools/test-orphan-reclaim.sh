#!/bin/bash
# test-orphan-reclaim.sh — WP121: safety proof for the  orphan collector.
#
# The collector (btree_collect_orphans) frees base pages that no live root
# can reach. A wrong answer to that question is SILENT DATA LOSS, not a
# crash, so this suite is built around a RED CONTROL: leg 3 reproduces the
# wrong liveness predicate ("named by the newest RT30 slot") on purpose and
# asserts that the damage leg then BREAKS. A test that only ever exercises
# the correct code path cannot tell a correct predicate from a no-op.
#
#   leg 0  build: 40 files written through the public write path, folded
#          into the base, then 60 forced base generations. Asserts the leak
#          is actually there (PAGES_ORPHAN > 0) -- otherwise legs 1-3 would
#          pass because nothing happened, which is the failure mode this
#          suite exists to rule out.
#   leg 1  default-off: with INVFS_RECLAIM_ORPHANS unset the collector frees
#          exactly nothing.
#   leg 2  collect + verify: with the gate on, the orphan pages go, and then
#          every file is still readable BYTE-IDENTICAL through vol_read_named
#          across a close/reopen, and invf-fsck still reports OK.
#   leg 3  damage, correct predicate: corrupt the newest RT30 root so the
#          reader falls back to the other slot (WP86), then assert every page
#          the fallback tree reaches is STILL ALLOCATED, and that the files
#          are still byte-identical.
#   leg 4  damage, WRONG predicate (red control): rebuild an identical
#          volume, collect with the live set narrowed to the newest root,
#          corrupt the newest root, and assert the fallback tree is now
#          standing on UNALLOCATED pages -- i.e. the check in leg 3 fails
#          when the predicate is wrong. If this leg ever passes, leg 3 has
#          no teeth and the suite says so loudly.
#   leg 5  a save point (SPT0) is a liveness root: with a pinned root the
#          collector must not free its pages.
#   leg 6  collection is idempotent and the volume stays clean.
#   leg 7  the PRODUCTION fold path, not a direct collector call.
#   leg 8  (WP126) the per-fold COST BOUND: one bounded call is a small
#          fraction of a full-pool pass over the same volume, and the
#          offline drain still reaches settlement. This is the leg that
#          decides whether the flag can be the default.
#   leg 9  the PRODUCTION SWEEP with the save point the sweep armed itself:
#          the collector must not abort, must free on that run, and every
#          file must still read back byte-identical.
#
# WP126 note: `collect` and `naive-collect`/`pinned-collect` drain the
# collector to settlement rather than making one pass, because they are
# asked in a FRESH process about orphans a previous process allocated, and
# finding those is the seed scan's job. Same collector, same predicate;
# leg 8 is what pins down that bounding it did not cost anything.
#
# Run:  bash tools/run-e2e.sh tools/test-orphan-reclaim.sh
#   or:  bash tools/test-orphan-reclaim.sh     (from make test)
set -u
set -o pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
# INVFS_BIN lets a sanitizer build (bin-tsan) be exercised without
# replacing the binaries the normal runs use.
B=${INVFS_BIN:-$REPO/bin}
T=$B/invf-orphan_test
WORK=${INVFS_ORPHAN_WORK:-/dev/shm/v3orphan}
NFILES=40
NGENS=60

rm -rf "$WORK" && mkdir -p "$WORK" || exit 1
cd "$WORK" || exit 1

fail() { echo "FAIL: $*" >&2; exit 1; }

# The driver is a normal `make` target but be tolerant of a bare checkout.
# ALWAYS ask make for the driver, not just when it is absent. A stale
# driver paired with fresh tools produced a red here on a healthy volume
# (measured: bin/invf-orphan_test five days old, invf-fsck from the same hour as the
# tree, "fsck exited nonzero after collect" on a volume that was clean).
# make is incremental: a current target costs one stat call.
make -C "$REPO" bin/invf-orphan_test >/dev/null 2>&1 \
    || fail "cannot build bin/invf-orphan_test"
[ -x "$B/invf-fsck" ] || fail "bin/invf-fsck missing (run make)"

mkvol() {  # mkvol <img>
    rm -f "$1"
    "$B/invf-mkfs" "$1" 0.3 >"$1.mkfs" 2>&1 \
        || { cat "$1.mkfs"; fail "mkfs failed for $1"; }
}

field() {  # field <line> <KEY>
    printf '%s\n' "$1" | tr ' ' '\n' | sed -n "s/^$2=//p" | head -1
}

echo "== leg 0: build the leak (files + forced generations) =="
mkvol good.img
OUT=$("$T" build good.img "$NFILES" "$NGENS") || { echo "$OUT"; fail "build failed"; }
echo "$OUT"
ORPHAN=$(field "$OUT" PAGES_ORPHAN)
[ -n "$ORPHAN" ] || fail "build did not report PAGES_ORPHAN"
[ "$ORPHAN" -gt 0 ] || fail "no orphan pages to reclaim -- the suite would pass vacuously"
ALLOC=$(field "$OUT" PAGES_ALLOC)
LIVE=$(field "$OUT" PAGES_LIVE)
NEWEST=$(field "$OUT" NEWEST)
OLDER=$(field "$OUT" OLDER)
[ "$NEWEST" != "$OLDER" ] || fail "RT30 does not name two distinct roots; the damage leg would be vacuous"
echo "  leak: $ORPHAN of $ALLOC allocated base pages are orphans (live tree = $LIVE)"

echo "== leg 0b: pre-collect bit-exactness =="
"$T" verify good.img "$NFILES" || fail "readback failed BEFORE any collect"

echo "== leg 1: default-off gate =="
# A clean environment: INVFS_RECLAIM_ORPHANS must not be inherited.
env -u INVFS_RECLAIM_ORPHANS "$T" gate-off good.img || fail "the collector is not default-off"

echo "== leg 2: collect, then read every file back byte-identical =="
OUT=$(INVFS_RECLAIM_ORPHANS=1 "$T" collect good.img) || { echo "$OUT"; fail "collect failed"; }
echo "$OUT"
F1=$(field "$OUT" COLLECTED)
[ -n "$F1" ] || fail "collect printed no COLLECTED count"
[ "$F1" -gt 0 ] || fail "the collector freed nothing with the gate on -- legs 3/4 would be vacuous"
echo "  collected $F1 pages (leak was $ORPHAN)"

# Same process, then a fresh open: the frees have to be durable, not just
# in-RAM bitmap edits.
"$T" verify good.img "$NFILES" || fail "readback failed after collect (same session)"
FSCK=$("$B/invf-fsck" good.img 2>&1) || { echo "$FSCK"; fail "fsck exited nonzero after collect"; }
echo "$FSCK" | grep -q "^OK$" || { echo "$FSCK"; fail "fsck not OK after collect"; }
echo "  fsck OK after collect"


echo "== leg 3: damage the newest root, correct predicate =="
# A copy, so the collector's own volume is left readable.
cp good.img dmg.img
SL=$("$T" slots dmg.img) || fail "slots failed"
echo "$SL"
DNEWEST=$(field "$SL" NEWEST)
DOLDER=$(field "$SL" OLDER)
[ "$DNEWEST" != "$DOLDER" ] || fail "two distinct slots expected"
cp dmg.img dmg-before-damage.img
"$T" damage-newest dmg.img || fail "damage failed"
# The reader must now adopt the OLDER slot.
SL2=$("$T" slots dmg.img) || fail "slots after damage failed"
echo "$SL2"
ADOPTED=$(field "$SL2" NEWEST)
[ "$ADOPTED" = "$DOLDER" ] \
    || fail "after damaging root $DNEWEST the reader adopted $ADOPTED, not the older slot $DOLDER"
W=$("$T" walk dmg.img "$ADOPTED") || fail "walk of the fallback root failed"
echo "$W"
UN=$(field "$W" UNALLOCATED)
[ -n "$UN" ] || fail "walk printed no UNALLOCATED count"
[ "$UN" -eq 0 ] \
    || fail "THE HAZARD: the fallback root $ADOPTED stands on $UN unallocated page(s). The collector freed a page the RT30 two-slot fallback still needs."
echo "  fallback root $ADOPTED: every page still allocated (UNALLOCATED=0)"
"$T" verify dmg.img "$NFILES" || fail "readback failed after the fallback"
# fsck MUST exit nonzero here -- we damaged a root on purpose and saying OK
# would mean it cannot see the damage. What it must NOT report is a bad
# page or a short walk: "pages walked" has to cover the whole fallback
# tree, which is the property a wrong liveness predicate breaks.
FSCK=$("$B/invf-fsck" dmg.img 2>&1) || true
echo "$FSCK" | sed -n '/state:/p;/root seq:/p;/pages walked:/p;/base keys:/p;/torn slots:/p;/bad pages:/p;/cycles/p'
WALKED=$(printf '%s\n' "$FSCK" | sed -n 's/.*pages walked: *\([0-9]*\).*/\1/p' | head -1)
BADP=$(printf '%s\n' "$FSCK" | sed -n 's/.*bad pages: *\([0-9]*\).*/\1/p' | head -1)
TORN=$(printf '%s\n' "$FSCK" | sed -n 's/.*torn slots: *\([0-9]*\).*/\1/p' | head -1)
[ -n "$WALKED" ] && [ -n "$BADP" ] && [ -n "$TORN" ] \
    || fail "could not parse the fsck report"
[ "$TORN" = "1" ] || fail "fsck reports $TORN torn slots, expected exactly the 1 we created"
[ "$BADP" = "0" ] || fail "fsck reports $BADP bad page(s) after the fallback -- the tree is damaged"
[ "$WALKED" -gt 0 ] || fail "fsck walked 0 pages after the fallback"
# The walk the driver did and the walk fsck did must agree, or one of the
# two is reading a different tree than the reader adopts.
PAGES=$(field "$W" PAGES)
[ "$WALKED" = "$PAGES" ] \
    || fail "fsck walked $WALKED pages, the driver's walk of the adopted root saw $PAGES"
echo "  fsck sees exactly the one torn slot we made; fallback tree intact ($WALKED pages, 0 bad)"

echo "== leg 4: RED CONTROL -- the wrong predicate must break leg 3 =="
mkvol naive.img
OUT=$("$T" build naive.img "$NFILES" "$NGENS") || { echo "$OUT"; fail "red-control build failed"; }
N_ORPHAN=$(field "$OUT" PAGES_ORPHAN)
[ "$N_ORPHAN" -gt 0 ] || fail "red control: nothing to collect"
# Emulate "live == reachable from the newest root" by pointing both RT30
# slots at the newest root before the collector runs. The shipped collector
# is unchanged; only its input is. The on-disk RT30 is left alone.
OUT=$(INVFS_RECLAIM_ORPHANS=1 "$T" naive-collect naive.img) || { echo "$OUT"; fail "naive collect failed"; }
echo "$OUT"
NF=$(field "$OUT" NAIVE-COLLECTED)
[ "$NF" -gt 0 ] || fail "red control: the wrong predicate freed nothing, so it proves nothing"
SL=$("$T" slots naive.img) || fail "red-control slots failed"
N_OLDER=$(field "$SL" OLDER)
"$T" damage-newest naive.img || fail "red-control damage failed"
W=$("$T" walk naive.img "$N_OLDER") || fail "red-control walk failed"
echo "$W"
RUN=$(field "$W" UNALLOCATED)
[ -n "$RUN" ] || fail "red control: walk printed no UNALLOCATED count"
if [ "$RUN" -eq 0 ]; then
    cat >&2 <<'EOF'
FAIL: RED CONTROL DID NOT FIRE. The volume reclaimed with the WRONG liveness
predicate (newest slot only) still had a fully allocated fallback root, so
leg 3's assertion cannot distinguish the correct predicate from the wrong
one. Leg 3 is vacuous and must not be trusted.
EOF
    exit 1
fi
echo "  red control fired: the wrong predicate left $RUN fallback page(s) unallocated"
echo "  -> leg 3's check has teeth"

cp naive.img naive-reuse.img
cp dmg.img good-reuse.img

echo "== leg 4b: what the unallocated pages actually become =="
# UNALLOCATED > 0 is latent. This realises it: churn the allocator so it
# consumes the free pool, and check whether any block of the reader's
# FALLBACK tree comes back out as somebody else's page. That is the silent
# data loss -- not a failed read, wrong bytes with no error at all.
N_OLDERGEN=$(field "$SL" OLDERGEN)
R=$(INVFS_RECLAIM_ORPHANS=1 "$T" reuse naive-reuse.img "$N_OLDER" "$N_OLDERGEN" 20000) \
    || fail "reuse probe failed"
echo "  wrong predicate : $R"
RUSED=$(field "$R" REUSED)
[ "$RUSED" -gt 0 ] \
    || fail "RED CONTROL DID NOT FIRE at the reuse stage: the wrong predicate's freed fallback pages were never handed back out, so the corruption stayed latent. Either prove it here or the hazard argument is incomplete."
echo "  -> the allocator handed $RUSED of the fallback tree's own page(s) back out"

# The identical probe on the correctly-collected, damaged volume must find
# none. Same image geometry, same churn, same damaged root: the ONLY
# difference is the liveness predicate.
DGEN=$(field "$SL2" NEWESTGEN)
R=$(INVFS_RECLAIM_ORPHANS=1 "$T" reuse good-reuse.img "$ADOPTED" "$DGEN" 20000) \
    || fail "reuse probe failed on the correctly-collected volume"
echo "  correct predicate: $R"
RUSED2=$(field "$R" REUSED)
[ "$RUSED2" -eq 0 ] \
    || fail "the shipped predicate let $RUSED2 page(s) of the fallback tree be reallocated -- the liveness predicate is wrong"
echo "  -> zero: no page of the fallback tree was reallocated"

echo "== leg 5: a live save point (v->pinned_root) is a liveness source =="
# Same emulation as leg 4 -- both RT30 slots narrowed to the newest root --
# but with the older root pinned as the save point's base. If pinned_root
# were not a liveness source, the older root's pages would be freed exactly
# as they were in leg 4. Leg 4 freed them; leg 5 must not. That is the
# differential, and it is the one place a save point is load-bearing.
mkvol pinned.img
OUT=$("$T" build pinned.img "$NFILES" "$NGENS") || { echo "$OUT"; fail "leg-5 build failed"; }
P_ORPHAN=$(field "$OUT" PAGES_ORPHAN)
[ "$P_ORPHAN" -gt 0 ] || fail "leg 5: nothing to collect"
OUT=$(INVFS_RECLAIM_ORPHANS=1 "$T" pinned-collect pinned.img) || { echo "$OUT"; fail "pinned collect failed"; }
echo "$OUT"
SL=$("$T" slots pinned.img) || fail "leg-5 slots failed"
P_OLDER=$(field "$SL" OLDER)
W=$("$T" walk pinned.img "$P_OLDER") || fail "leg-5 walk failed"
echo "$W"
PUN=$(field "$W" UNALLOCATED)
[ -n "$PUN" ] || fail "leg 5: walk printed no UNALLOCATED count"
[ "$PUN" -eq 0 ] \
    || fail "leg 5: the save point's pinned root stands on $PUN unallocated page(s) -- pinned_root is not being treated as live"
echo "  pinned root survives the same narrowing that destroyed it in leg 4"

echo "== leg 6: collection is idempotent and the volume stays clean =="
OUT=$(INVFS_RECLAIM_ORPHANS=1 "$T" collect good.img) || { echo "$OUT"; fail "second collect failed"; }
echo "$OUT"
F2=$(field "$OUT" COLLECTED)
[ "$F2" -eq 0 ] || fail "second collect freed $F2 more pages -- collection is not idempotent"
"$T" verify good.img "$NFILES" || fail "readback failed after the second collect"
FSCK=$("$B/invf-fsck" good.img 2>&1) || { echo "$FSCK"; fail "fsck nonzero after the second collect"; }
echo "$FSCK" | grep -q "^OK$" || { echo "$FSCK"; fail "fsck not OK after the second collect"; }

echo "== leg 7: the production fold path, not a direct collector call =="
# Legs 1-5 call vol_reclaim_orphans directly. This leg goes through
# vol_fold -> fold_reclaim_hook, which is what the FUSE drain
# (vol_sweep.c:2361-2364) actually reaches, including the RT30-slot guard
# that stops fold_reclaim_hook's one-generation diff from freeing the root
# the other slot still names.
mkvol fold.img
OUT=$(INVFS_RECLAIM_ORPHANS=1 "$T" fold fold.img "$NFILES" "$NGENS" 2>"$WORK/fold.err") \
    || { echo "$OUT"; cat "$WORK/fold.err"; fail "fold leg failed"; }
echo "$OUT"
grep -q "collected .* orphaned  base page" "$WORK/fold.err" \
    || { cat "$WORK/fold.err"; fail "the fold path never reached the collector -- the production chain is not wired"; }
sed 's/^/  | /' "$WORK/fold.err" | grep collected
F_ORPHAN=$(field "$OUT" PAGES_ORPHAN)
[ -n "$F_ORPHAN" ] || fail "fold leg printed no PAGES_ORPHAN"
echo "  orphans left after the fold path: $F_ORPHAN (was $NGENS before it ran)"
"$T" verify fold.img "$NFILES" || fail "readback failed after the fold path"
FSCK=$("$B/invf-fsck" fold.img 2>&1) || { echo "$FSCK"; fail "fsck nonzero after the fold path"; }
echo "$FSCK" | grep -q "^OK$" || { echo "$FSCK"; fail "fsck not OK after the fold path"; }
# And the same leg with the gate OFF must collect nothing, on the fold path
# too -- the guard is not the collector, and must not be mistaken for one.
# The gate is default-ON since 2026-09-28, so "off" is now the EXPLICIT 0.
# This leg used to say `env -u INVFS_RECLAIM_ORPHANS` and read "no variable" as
# "disabled", which was true when the default was off and became a false test
# the moment the default flipped -- it would have kept asserting a policy the
# code no longer had. A bisect switch has to be named, not inferred.
mkvol fold-off.img
OUT=$(env INVFS_RECLAIM_ORPHANS=0 "$T" fold fold-off.img "$NFILES" "$NGENS" 2>"$WORK/foldoff.err") \
    || { echo "$OUT"; fail "gate-off fold leg failed"; }
if grep -q "collected .* orphaned" "$WORK/foldoff.err"; then
    cat "$WORK/foldoff.err"
    fail "the fold path collected orphans with INVFS_RECLAIM_ORPHANS=0"
fi
GO=$(field "$OUT" PAGES_ORPHAN)
[ "$GO" -gt 0 ] || fail "gate-off fold leg left no orphans, so the assertion above proved nothing"
echo "  gate off on the fold path: $GO orphans retained, nothing collected (explicit =0)"
"$T" verify fold-off.img "$NFILES" || fail "readback failed on the gate-off fold volume"

# ---------------------------------------------------------------------------
# leg 8 (WP126): THE COST BOUND. Every leg above asks whether the collector
# frees the right pages. This one asks the question that keeps
# INVFS_RECLAIM_ORPHANS default-off: what does ONE CALL cost, on the path
# fold_reclaim_hook takes on every fold?
#
# It drives the production fold path (vol_fold -> fold_reclaim_hook ->
# vol_reclaim_orphans, the same bounded single pass) and asserts:
#   1. no single call exceeds the hard seed-pass cap;
#   2. the LAST fold's cost is a small fraction of one full-pool pass over
#      the same volume -- i.e. the per-fold cost is no longer O(allocated);
#   3. the offline drain still reaches SETTLED, so the sweep path is not
#      starved by the bounding.
# If this leg ever goes vacuous (no folds, no reads) it says so and fails.
# ---------------------------------------------------------------------------
echo "== leg 8: the per-fold cost is bounded, not O(allocated) =="
SEEDCAP=${INVFS_RECLAIM_SCAN_BUDGET:-1024}
NFOLD=12
mkvol cost.img
OUT=$(INVFS_RECLAIM_ORPHANS=1 "$T" cost cost.img "$NFILES" "$NGENS" "$NFOLD" 2>"$WORK/cost.err") \
    || { echo "$OUT"; cat "$WORK/cost.err"; fail "cost leg failed"; }
echo "$OUT" | sed 's/^/  | /'
ALLOCB=$(field "$OUT" alloc_blocks)
[ -n "$ALLOCB" ] || fail "leg 8: the driver printed no alloc_blocks"
[ "$ALLOCB" -gt 0 ] || fail "leg 8: an empty volume would pass vacuously"
NF=$(printf '%s\n' "$OUT" | grep -c '^COSTFOLD')
[ "$NF" -eq "$NFOLD" ] || fail "leg 8: got $NF fold measurements, expected $NFOLD"
[ "$NFOLD" -ge 2 ] || fail "leg 8: NFOLD must be at least 2 to have a 'last' fold"

MAXSEED=0; MAXTOT=0; LASTM=0
printf '%s\n' "$OUT" | grep '^COSTFOLD' | while read -r L; do
    SR=$(field "$L" seed_reads); CR=$(field "$L" cand_reads); MR=$(field "$L" mark_reads)
    [ -n "$SR" ] && [ -n "$CR" ] && [ -n "$MR" ] \
        || fail "leg 8: could not parse the counters out of: $L"
    [ "$SR" -le "$SEEDCAP" ] \
        || fail "leg 8: a fold spent $SR block reads on the seed pass, over the $SEEDCAP cap -- the cost is not bounded"
    printf '%s %s %s\n' "$((SR + CR + MR))" "$SR" "$CR" > "$WORK/cost.last"
done
[ -s "$WORK/cost.last" ] || fail "leg 8: no fold counters were parsed"
read -r LASTM LASTSEED LASTCAND < "$WORK/cost.last"
[ "$LASTM" -gt 0 ] || fail "leg 8: the last fold cost 0 collector reads -- the leg would pass vacuously"
# The first fold is the one that pays the seed pass; the LAST fold is the
# steady state a live root actually lives in.
FIRSTFOLD=$(printf '%s\n' "$OUT" | grep '^COSTFOLD' | head -1)
FSEED=$(field "$FIRSTFOLD" seed_reads)
FCR=$(field "$FIRSTFOLD" cand_reads)
FMR=$(field "$FIRSTFOLD" mark_reads)
echo "  first fold: $((FSEED + FCR + FMR)) collector block reads (of which $FSEED on the seed pass)"
echo "  LAST  fold: $LASTM collector block reads (cand=$LASTCAND seed=$LASTSEED)"

echo "  LAST fold total reads=$LASTM vs $ALLOCB allocated blocks (WP121 read all of them, every fold)"
# A quarter, not a hair's breadth: the claim is that the per-fold cost is a
# function of the metadata, and on a volume with a few hundred orphan pages
# and tens of thousands of allocated blocks that is a very large gap.
[ $((LASTM * 4)) -lt "$ALLOCB" ] \
    || fail "leg 8: the last fold still cost $LASTM reads against $ALLOCB allocated blocks -- the per-fold cost is not bounded below a full-pool pass"
DR=$(field "$OUT" settled)
[ "$DR" = "1" ] || fail "leg 8: the offline drain did not reach settlement -- bounding the fold path starved the sweep path"
"$T" verify cost.img "$NFILES" || fail "leg 8: readback failed after the bounded fold path + drain"
FSCK=$("$B/invf-fsck" cost.img 2>&1) || { echo "$FSCK"; fail "leg 8: fsck nonzero"; }
echo "$FSCK" | grep -q "^OK$" || { echo "$FSCK"; fail "leg 8: fsck not OK"; }
echo "  the fold path collected what it could and the volume is still byte-exact"

# ---------------------------------------------------------------------------
# leg 9: THE PRODUCTION SWEEP, WITH THE SAVE POINT THE SWEEP ITSELF ARMED.
#
# Every leg above calls the collector with v->pinned_root either unset (legs
# 1-4) or set to a blkptr the DRIVER built with mbuf_ptr_set (leg 5). This
# leg runs neither. It runs `invf-sweep`, which is the only caller whose
# pinned_root comes from the production producer -- spt0_capture -- and it
# runs it on a corpus that makes the transform stage publish new base roots,
# which is the condition that distinguishes the two cases.
#
# Why that condition matters: the collector skips a mark walk whose pba is
# already in the mark set (vol_btree.c:2122). A save point captured at
# prepare is, on a sweep that does nothing, still named by one of the two
# RT30 slots, so its walk is skipped before the pointer is ever dereferenced
# and a malformed pinned_root is invisible. A sweep that TRANSFORMS publishes
# past both slots, so the pinned root is no longer in the mark set and the
# walk has to read the page. That is the whole reason this leg exists and
# the reason the previous legs did not catch the defect.
#
# Asserted: the sweep exits 0, does NOT print "warning:  orphan reclaim
# failed", DOES report a non-zero [reclaim] count on that same run, and every
# file still reads back byte-identical afterwards.
# ---------------------------------------------------------------------------
echo "== leg 9: a real sweep, a real save point, a real collect =="
[ -x "$B/invf-sweep" ] || fail "bin/invf-sweep missing (run make)"
[ -x "$B/invf-import" ] || fail "bin/invf-import missing (run make)"
[ -x "$B/invf-cat" ] || fail "bin/invf-cat missing (run make)"

mkdir -p swcorp
i=0
while [ "$i" -lt 8 ]; do
    i=$((i + 1))
    yes "the quick brown fox jumps over the lazy dog $i" \
        | head -n 900 > "swcorp/sw$i.txt"
done
mkvol sw.img
"$B/invf-import" sw.img swcorp > sw.import 2>&1 \
    || { cat sw.import; fail "leg 9: import failed"; }
sed -n 's/^imported:.*/  &/p' sw.import

freeblocks() {  # freeblocks <img> -> the fsck free-block count
    "$B/invf-fsck" "$1" 2>&1 \
        | sed -n 's/^ *free blocks: *\([0-9]*\).*/\1/p' | head -1
}
FREE0=$(freeblocks sw.img)
[ -n "$FREE0" ] || fail "leg 9: could not parse the fsck free-block count"

INVFS_RECLAIM_ORPHANS=1 "$B/invf-sweep" sw.img > sw.out 2> sw.err
SWEEP_RC=$?
[ "$SWEEP_RC" -eq 0 ] || { tail -20 sw.err; fail "leg 9: the sweep exited $SWEEP_RC"; }
sed -n 's/^/  | /p' sw.err | grep -E "save point captured|reclaim|warning" || true

if grep -q "warning:  orphan reclaim failed" sw.err; then
    cat >&2 <<'EOF'
FAIL: THE COLLECTOR ABORTED ON THE SWEEP THAT DID TRANSFORM WORK.
"warning:  orphan reclaim failed" means btree_collect_orphans returned -1
and the sweep freed nothing. The sweep still exits 0, so nothing treats it
as a failure. This is the defect leg 9 exists for.
EOF
    exit 1
fi
grep -q "^\[[0-9]/[0-9]*\] transform *100" sw.err \
    || fail "leg 9: the sweep did no transform work, so the leg would pass vacuously"
RECLAIMED=$(sed -n 's/^\[reclaim\] \([0-9]*\) orphaned.*/\1/p' sw.out | head -1)
[ -n "$RECLAIMED" ] || fail "leg 9: the sweep printed no [reclaim] count"
[ "$RECLAIMED" -gt 0 ] \
    || fail "leg 9: the sweep reported 0 collected pages -- the collector ran but freed nothing"
FREE1=$(freeblocks sw.img)
[ -n "$FREE1" ] || fail "leg 9: could not parse the fsck free-block count after the sweep"
echo "  transform sweep with the gate on collected $RECLAIMED base page(s)"
echo "  free blocks: $FREE0 -> $FREE1 (net, measured by fsck -- not by the sweep's log)"

# The independent witness. FREE0/FREE1 are measured by a separate fsck
# precisely so this leg does not have to believe the sweep's own "[reclaim] N"
# line -- but they are a NET figure, and a sweep allocates as well as frees,
# so the net is NOT a measurement of the collector. Measured on a clean tree
# at this leg's own geometry (0.3 GB): the gated sweep frees 14 orphan pages
# and the volume's free count goes 69170 -> 69170 (the sweep allocated 14 of
# its own), while the same sweep with the collector disabled goes
# 69170 -> 69156. A `[ "$FREE1" -gt "$FREE0" ]` gate therefore fails on a
# perfectly healthy collector, and passes or fails with the volume size --
# it is not the assertion this leg wants.
#
# The sound witness is a differential: the same corpus, the same sweep, the
# collector off, compared against the collector on. The collector runs AFTER
# the sweep's stages (the "[reclaim]" line lands past "finalize" --
# seven stages pre-WP601, eight with the migrate stage),
# so everything before it is identical between the two runs and the gap
# between them is the collector's work and nothing else.
mkvol sw-nogate.img
"$B/invf-import" sw-nogate.img swcorp > sw-nogate.import 2>&1 \
    || { cat sw-nogate.import; fail "leg 9: control import failed"; }
NG0=$(freeblocks sw-nogate.img)
[ -n "$NG0" ] || fail "leg 9: could not parse the control image's free-block count"
INVFS_RECLAIM_ORPHANS=0 "$B/invf-sweep" sw-nogate.img > sw-nogate.out 2> sw-nogate.err \
    || { tail -20 sw-nogate.err; fail "leg 9: the control sweep failed"; }
grep -q "^\[reclaim\] " sw-nogate.out \
    && fail "leg 9: the control run collected pages with INVFS_RECLAIM_ORPHANS=0 -- the control is not a control"
NG1=$(freeblocks sw-nogate.img)
[ -n "$NG1" ] || fail "leg 9: could not parse the control image's free count after the sweep"
[ "$FREE1" -gt "$NG1" ] \
    || fail "leg 9: the collector reported $RECLAIMED page(s) but disabling it changed nothing: free $FREE0->$FREE1 with the gate on, $NG0->$NG1 with it off"
echo "  control sweep (collector off) left $NG0 -> $NG1; the collector is worth $((FREE1 - NG1)) block(s)"

# Bit-exactness, byte for byte, against the source corpus.
BADREAD=0
i=0
while [ "$i" -lt 8 ]; do
    i=$((i + 1))
    "$B/invf-cat" sw.img "sw$i.txt" "sw.out.$i" >/dev/null 2>&1 \
        || { echo "  sw$i.txt: invf-cat FAILED"; BADREAD=1; continue; }
    cmp -s "swcorp/sw$i.txt" "sw.out.$i" || { echo "  sw$i.txt: BYTES DIFFER"; BADREAD=1; }
done
[ "$BADREAD" -eq 0 ] || fail "leg 9: a file did not read back byte-identical after the collect"
"$B/invf-verify" sw.img > sw.verify 2>&1 || { cat sw.verify; fail "leg 9: invf-verify failed after the collect"; }
tail -2 sw.verify | sed 's/^/  | /'
FSCK=$("$B/invf-fsck" sw.img 2>&1) || { echo "$FSCK"; fail "leg 9: fsck nonzero after the sweep collect"; }
echo "$FSCK" | grep -q "^OK$" || { echo "$FSCK"; fail "leg 9: fsck not OK after the sweep collect"; }
echo "  8/8 files byte-identical after the collect, volume clean"
rm -f "sw.out".[0-9]

echo "== leg 10: two-device reclaim skips the dev1 reserve =="
(
    export INVFS_DEV1=mirror.img
    "$B/invf-mkfs" primary.img 1 mirror.img 1 || fail "two-device mkfs failed"
    "$T" build primary.img "$NFILES" "$NGENS" || fail "two-device build failed"
    OUT=$(INVFS_RECLAIM_ORPHANS=1 "$T" collect-two-device primary.img) || fail "two-device collect failed"
    echo "$OUT"
    [ "$(field "$(echo "$OUT" | grep '^COLLECTED=')" COLLECTED)" -gt 0 ] ||
        fail "two-device collector freed no orphan pages"
    "$T" verify primary.img "$NFILES" || fail "two-device readback failed"
) || exit 1

echo "ALL  ORPHAN RECLAIM LEGS PASS"
