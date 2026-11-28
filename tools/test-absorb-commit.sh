#!/bin/bash
# test-absorb-commit.sh — WP-ABSORB, the in-place adoption, end to end.
#
# The user's original shape: take an existing ext4 partition, adopt it in place, and
# afterwards `mount -t invfs part.ext4` shows it as `old.ext4` — byte for byte, and
# ext4's own checker still opens it.
#
# What this suite holds to:
#   leg 1  the commit runs and leaves the volume holding old.ext4;
#   leg 2  the extracted image is BYTE-IDENTICAL to the source (sha256), which is the
#          only claim that matters for "nothing was lost";
#   leg 3  `e2fsck -fn` opens it clean — a second, independent opinion;
#   leg 4  the tree inside the extracted image reads back (a mount + sha256 of a file);
#   leg 5  a source whose free space is too small is REFUSED by name, not half-done.
#
# The source is destroyed by design (it becomes the volume), so this suite works on a
# copy and keeps the original sha256 from before the commit.
#
# Needs root (loop mount) and e2fsck. Skips LOUDLY, by name, when either is absent.
set -u
set -o pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
B=${INVFS_BIN:-$REPO/bin}
# NOT /dev/shm: three 128 MiB things exist at once here (source, staging copy, the
# published file inside the volume). On tmpfs that filled the mount and a truncated
# copy looked like a corrupt absorb -- e2fsck said "journal superblock is corrupt",
# which is a true statement about a half-written image and a false one about the code.
# $HOME (an ext4 root here), NOT /tmp, /dev/shm or /var/tmp: the first two are tmpfs
# on this box (5.8 GB each) and /var/tmp is a symlink onto the Windows drive, where a
# 128 MiB sparse staging file is not the same object. Measured: both of those produced
# a truncated/wrong staging copy and e2fsck called it "corrupt journal".
# and this suite holds three 128 MiB things at once -- source, staging copy, published
# file. Filling the mount produced a truncated image that e2fsck called "corrupt
# journal", which is true of a half-written file and false of the code. A refusal to
# start is better than a verdict about the wrong thing.
W=${INVFS_ABSORB_WORK:-${HOME:-/root}/invfs-absorb-commit}
FAILS=0

fail() { echo "FAIL: $*" >&2; FAILS=$((FAILS+1)); }
note() { echo "  $*"; }
pass() { echo "  ok: $*"; }

[ "$(id -u)" = 0 ] || { echo "SKIP (loud): needs root for the loop mount; re-run with sudo"; exit 0; }
command -v e2fsck >/dev/null || { echo "SKIP (loud): e2fsck is not installed"; exit 0; }
[ -x "$B/invf-absorb" ] || { echo "SKIP (loud): $B/invf-absorb is not built"; exit 0; }

# The pack binary this tool execs is a BUILD PRODUCT in the tree, and `all` does not
# build it -- `helpers` does. A stale one produced a wrong reserve list (4 ranges
# instead of 8: no journal) and an absorbed image e2fsck refused, while every suite
# that builds its own pack was green. Ask for it, the way the other suites ask for
# their driver.
make -C "$REPO" helpers >/dev/null 2>&1     || echo "  note: 'make helpers' failed; the pack binary in the tree may be stale"

rm -rf "$W"; mkdir -p "$W/mnt" "$W/chk" || { echo "FAIL: cannot create $W"; exit 1; }
# 128 MiB source + 128 MiB staging + 128 MiB published, with slack.
AVAIL_KB=$(df -Pk "$W" | awk 'NR==2 {print $4}')
[ "${AVAIL_KB:-0}" -ge $((3 * 140 * 1024)) ]     || { echo "SKIP (loud): $W has ${AVAIL_KB} KiB free, this suite needs ~420 MiB (set INVFS_ABSORB_WORK to a disk-backed path)"; rm -rf "$W"; exit 0; }
cd "$W" || exit 1

echo "== fixture: 128 MiB ext4 with a small tree"
truncate -s 128M part.ext4
mkfs.ext4 -q -F part.ext4 || { echo "FAIL: mkfs.ext4"; exit 1; }
mount -o loop part.ext4 "$W/mnt" || { echo "FAIL: mount"; exit 1; }
for i in 1 2 3 4 5; do head -c $((i * 4096)) /dev/urandom > "$W/mnt/r$i.bin"; done
printf 'hello\n' > "$W/mnt/notes.txt"
mkdir "$W/mnt/sub"; printf 'nested\n' > "$W/mnt/sub/n.txt"
sync; umount "$W/mnt"
SRC_SHA=$(sha256sum part.ext4 | cut -d' ' -f1)
SRC_SIZE=$(stat -c %s part.ext4)
note "source: $SRC_SIZE bytes, sha256 $SRC_SHA"

echo "== leg 1: the in-place commit"
"$B/invf-absorb" commit part.ext4 reserve.list > commit.log 2>&1
[ $? = 0 ] || { cat commit.log; fail "commit refused/failed"; }
grep -q "adopting part.ext4 in place" commit.log && pass "commit reported the adoption" \
    || fail "commit printed no adoption line"
[ -f reserve.list ] && pass "reserve list written ($(wc -l < reserve.list) range(s))" \
    || fail "no reserve list"
[ -f part.ext4.absorb-stage ] && fail "the staging file was left behind" \
    || pass "the staging copy was removed"

echo "== leg 1b: the VOLUME fsck accepts what publish wrote"
"$B/invf-fsck" part.ext4 > vfsck.log 2>&1
if grep -qE 'DAMAGED' vfsck.log; then
    grep -E 'recipe|cover|inode ' vfsck.log | head -3
    fail "invf-fsck calls the freshly absorbed volume DAMAGED"
fi
pass "invf-fsck: $(grep -E '^OK|^CLEAN|DAMAGED' vfsck.log | tail -1)"
"$B/invf-verify" --deep part.ext4 > vdeep.log 2>&1
[ $? = 0 ] && pass "invf-verify --deep: $(tail -1 vdeep.log)" \
    || { tail -3 vdeep.log; fail "the absorbed volume fails a deep verify"; }

echo "== leg 1c: a target BIGGER than the filesystem is tiled, not gapped"
# The recipe must TILE [0,size): a gap decodes into malloc'd-but-unwritten bytes, so
# fsck refuses it and a read only looks like zeros because fresh pages happen to be.
# This is the case that shipped broken -- an image grown before adoption, which is
# also how a device that is more than half full gets adopted at all.
truncate -s 64M grow.ext4
mkfs.ext4 -q -F grow.ext4 || fail "mkfs grow.ext4"
mount -o loop grow.ext4 "$W/mnt" || fail "mount grow.ext4"
head -c $((40 * 1024 * 1024)) /dev/urandom > "$W/mnt/inner.bin"
printf 'grown\n' > "$W/mnt/notes.txt"
sync; umount "$W/mnt"
truncate -s 200M grow.ext4            # the extra tail is free device space
GSHA=$(sha256sum grow.ext4 | cut -d' ' -f1)
"$B/invf-absorb" commit grow.ext4 grow.list > grow.log 2>&1 \
    || { tail -3 grow.log; fail "commit on a grown target"; }
"$B/invf-fsck" grow.ext4 > gfsck.log 2>&1
if grep -q DAMAGED gfsck.log; then
    grep -E 'cover|recipe' gfsck.log | head -2
    fail "grown target: fsck DAMAGED (a gap in the recipe)"
fi
pass "grown target: fsck accepts the result"
"$B/invf-cat" grow.ext4 old.ext4 grow-out.ext4 >/dev/null 2>&1 \
    || fail "cannot read old.ext4 back from the grown target"
[ "$(sha256sum grow-out.ext4 | cut -d' ' -f1)" = "$GSHA" ] \
    && pass "grown target: 200 MiB read back byte-identically" \
    || fail "grown target: read-back differs"

echo "== leg 2: byte identity"
"$B/invf-cat" part.ext4 old.ext4 > got.ext4 || fail "cannot read old.ext4 back"
GOT_SIZE=$(stat -c %s got.ext4 2>/dev/null || echo 0)
[ "$GOT_SIZE" = "$SRC_SIZE" ] && pass "size $GOT_SIZE" || fail "size $GOT_SIZE != $SRC_SIZE"
GOT_SHA=$(sha256sum got.ext4 | cut -d' ' -f1)
[ "$GOT_SHA" = "$SRC_SHA" ] && pass "sha256 identical" \
    || fail "sha256 $GOT_SHA != $SRC_SHA"

echo "== leg 3: ext4's own checker"
e2fsck -fn got.ext4 > fsck.log 2>&1
[ $? = 0 ] && pass "e2fsck -fn opens the absorbed image" \
    || { tail -5 fsck.log; fail "e2fsck refused the absorbed image"; }

echo "== leg 4: the tree reads back from the absorbed image"
if mount -o loop,ro got.ext4 "$W/chk" 2>/dev/null; then
    ls "$W/chk" | tr '\n' ' '
    echo
    [ -f "$W/chk/notes.txt" ] && [ "$(cat "$W/chk/notes.txt")" = "hello" ] \
        && pass "notes.txt reads back" || fail "notes.txt is wrong or missing"
    umount "$W/chk"
else
    echo "SKIP (loud): could not mount the extracted image read-only"
fi

echo "== leg 5: a source with no room is refused BEFORE anything is touched"
truncate -s 64M tight.ext4
mkfs.ext4 -q -F tight.ext4
mount -o loop tight.ext4 "$W/mnt" || { echo "FAIL: mount tight"; exit 1; }
head -c 60000000 /dev/zero | tr '\0' 'z' > "$W/mnt/fill.bin"   # ~90% used, no room
sync; umount "$W/mnt"
BEFORE=$(sha256sum tight.ext4 | cut -d' ' -f1)
"$B/invf-absorb" commit tight.ext4 tight.list > tight.log 2>&1
if [ $? = 0 ]; then
    fail "the commit succeeded on a source with no free space (it must refuse)"
else
    # Both numbers in the message: the check that guards this compared two ZEROS
    # until 2026-11-28 (the map that fills them was written after it), so mkfs ran
    # over a live source and the failure arrived as "no room for 257 more blocks".
    # Grepping for the word "free" would have passed on that message too.
    grep -qE '[0-9]+ block\(s\) are used and only [0-9]+ are free' tight.log \
        && pass "refused by name: $(grep -oE '[0-9]+ block\(s\) are used and only [0-9]+ are free' tight.log | head -1)" \
        || { cat tight.log; fail "refused, but the message does not name used and free"; }
    AFTER=$(sha256sum tight.ext4 | cut -d' ' -f1)
    [ "$BEFORE" = "$AFTER" ] \
        && pass "the source was not touched at all (sha256 unchanged)" \
        || fail "the source changed while being REFUSED -- the space check ran too late"
    # Refusing before staging means no 64 MiB staging file is created for nothing.
    [ -f tight.ext4.absorb-stage ] \
        && fail "a staging copy was left behind on a refusal that happens before staging" \
        || pass "no staging copy was created (nothing had been staged yet)"
    e2fsck -fn tight.ext4 > fsck-tight.log 2>&1 \
        && pass "the source is still a readable filesystem" \
        || { tail -3 fsck-tight.log; fail "the refused source no longer passes e2fsck"; }
fi

echo
if [ "$FAILS" = 0 ]; then
    cd / && rm -rf "$W"
    echo "absorb-commit: PASS (in-place adoption is byte-identical, e2fsck-clean, and"
    echo "  refuses a source with no room)"
    exit 0
fi
echo "absorb-commit: FAIL ($FAILS failure(s))"
exit 1
