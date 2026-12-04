#!/bin/bash
# test-reflink-concat.sh — live FUSE `cp --reflink=auto` and `invf-concat`
# across RAW + SHADOW mixed files.
set -u

REPO="$(cd "$(dirname "$0")/.." && pwd)"
B=${INVFS_BIN:-$REPO/bin}
WORK="${TMPDIR:-/tmp}/invfs-reflink-concat-$$"
IMG="$WORK/vol.img"
MNT="$WORK/mnt"

fails=0
pass() { echo "  ok   $*"; }
fail() { echo "  FAIL $*"; fails=$((fails + 1)); }
die()  { echo "FAIL: $*" >&2; exit 1; }

export INVFS_CODECPACK_REGISTRY=none
mkdir -p "$MNT" "$WORK/host" || die "mkdir $WORK failed"

DPID=0
cleanup() {
    fusermount3 -u "$MNT" 2>/dev/null || true
    [ "${DPID:-0}" -gt 0 ] && kill -0 "$DPID" 2>/dev/null && kill -TERM "$DPID" 2>/dev/null || true
    rm -rf "$WORK"
    return 0
}
trap cleanup EXIT

mnt_up() {
    setsid "$B/invf-fuse" -f "$IMG" "$MNT" >"$WORK/fuse.$1.log" 2>&1 < /dev/null &
    DPID=$!
    disown 2>/dev/null || true
    for _ in $(seq 1 80); do
        grep -q " $MNT " /proc/mounts && return 0
        sleep 0.25
    done
    die "mount never appeared (see $WORK/fuse.$1.log)"
}

mnt_down() {
    fusermount3 -u "$MNT" 2>/dev/null || true
    for _ in $(seq 1 80); do
        grep -q " $MNT " /proc/mounts || break
        sleep 0.25
    done
    for _ in $(seq 1 200); do
        kill -0 "$DPID" 2>/dev/null || break
        sleep 0.2
    done
    kill -0 "$DPID" 2>/dev/null && die "invf-fuse did not exit"
    DPID=0
}

echo "=== test-reflink-concat.sh ==="

# 1. Offline CLI checks on invf-concat in tmpfs (runs even without /dev/fuse)
dd if=/dev/urandom of="$WORK/host/h1.bin" bs=1003 count=10 status=none
dd if=/dev/urandom of="$WORK/host/h2.bin" bs=777 count=7 status=none
cat "$WORK/host/h1.bin" "$WORK/host/h2.bin" > "$WORK/host/want12.bin"
if "$B/invf-concat" "$WORK/host/h1.bin" "$WORK/host/h2.bin" "$WORK/host/out12.bin" && \
   cmp -s "$WORK/host/want12.bin" "$WORK/host/out12.bin"; then
    pass "invf-concat baseline tmpfs CLI concat"
else
    fail "invf-concat baseline tmpfs CLI concat"
fi
if [ -r /dev/shm ] && [ -w /dev/shm ]; then
    echo x > "/dev/shm/xdev_probe_$$"
    if "$B/invf-concat" "$WORK/host/h1.bin" "/dev/shm/xdev_probe_$$" "$WORK/host/bad.bin" 2>/dev/null; then
        fail "invf-concat must refuse cross-filesystem inputs"
    else
        pass "invf-concat refuses cross-filesystem inputs"
    fi
    rm -f "/dev/shm/xdev_probe_$$"
fi

# 2. Live FUSE mount test if /dev/fuse is usable
if [ ! -r /dev/fuse ] || [ ! -w /dev/fuse ] || ! command -v fusermount3 >/dev/null 2>&1; then
    echo "  SKIP live FUSE mount leg (/dev/fuse or fusermount3 unavailable)"
    [ "$fails" -eq 0 ] && exit 0 || exit 1
fi

"$B/invf-mkfs" "$IMG" 64 >"$WORK/mkfs.log" 2>&1 || die "invf-mkfs failed"

# Generate compressible text (destined for SHADOW/TEXT zone) and unaligned binary (RAW zone)
python3 - "$WORK/host/shadow.txt" "$WORK/host/raw.bin" "$WORK/host/part3.bin" <<'PY'
import os, sys
open(sys.argv[1], "wb").write((b"InvariantFS shadow-zone text line 0123456789ABCDEF\n" * 1100)[:51111])
open(sys.argv[2], "wb").write(os.urandom(99991))
open(sys.argv[3], "wb").write(os.urandom(17013))
PY
cat "$WORK/host/raw.bin" "$WORK/host/shadow.txt" > "$WORK/host/want_rs.bin"
cat "$WORK/host/shadow.txt" "$WORK/host/raw.bin" > "$WORK/host/want_sr.bin"
cat "$WORK/host/raw.bin" "$WORK/host/shadow.txt" "$WORK/host/part3.bin" > "$WORK/host/want_3.bin"

# Import shadow.txt and sweep it so it sits compressed in SHADOW zone
"$B/invf-cp" "$IMG" "$WORK/host/shadow.txt" shadow.txt >/dev/null || fail "cp shadow.txt"
"$B/invf-sweep" "$IMG" >/dev/null 2>&1 || fail "sweep shadow.txt"

mnt_up live

# Write raw.bin and part3.bin through FUSE so they sit in RAW zone while shadow.txt is in SHADOW
cp "$WORK/host/raw.bin" "$MNT/raw.bin" || fail "copy raw.bin to mount"
cp "$WORK/host/part3.bin" "$MNT/part3.bin" || fail "copy part3.bin to mount"

# POSIX cp --reflink=auto on both RAW and SHADOW files
if cp --reflink=auto "$MNT/raw.bin" "$MNT/raw_clone.bin" && \
   cmp -s "$WORK/host/raw.bin" "$MNT/raw_clone.bin"; then
    pass "cp --reflink=auto raw.bin"
else
    fail "cp --reflink=auto raw.bin"
fi

if cp --reflink=auto "$MNT/shadow.txt" "$MNT/shadow_clone.txt" && \
   cmp -s "$WORK/host/shadow.txt" "$MNT/shadow_clone.txt"; then
    pass "cp --reflink=auto shadow.txt"
else
    fail "cp --reflink=auto shadow.txt"
fi

# invf-concat RAW + SHADOW and SHADOW + RAW and 3-way and overwrite-input
if "$B/invf-concat" "$MNT/raw.bin" "$MNT/shadow.txt" "$MNT/mix_rs.bin" && \
   cmp -s "$WORK/host/want_rs.bin" "$MNT/mix_rs.bin"; then
    pass "invf-concat RAW + SHADOW"
else
    fail "invf-concat RAW + SHADOW"
fi

if "$B/invf-concat" "$MNT/shadow.txt" "$MNT/raw.bin" "$MNT/mix_sr.bin" && \
   cmp -s "$WORK/host/want_sr.bin" "$MNT/mix_sr.bin"; then
    pass "invf-concat SHADOW + RAW"
else
    fail "invf-concat SHADOW + RAW"
fi

if "$B/invf-concat" "$MNT/raw.bin" "$MNT/shadow.txt" "$MNT/part3.bin" "$MNT/mix3.bin" && \
   cmp -s "$WORK/host/want_3.bin" "$MNT/mix3.bin"; then
    pass "invf-concat 3-file mix"
else
    fail "invf-concat 3-file mix"
fi

cp "$MNT/raw.bin" "$MNT/inplace.bin"
if "$B/invf-concat" "$MNT/inplace.bin" "$MNT/shadow.txt" "$MNT/inplace.bin" && \
   cmp -s "$WORK/host/want_rs.bin" "$MNT/inplace.bin"; then
    pass "invf-concat in-place overwrite A B -> A"
else
    fail "invf-concat in-place overwrite A B -> A"
fi

# Delete originals inside mount and verify clones + concats survive offline
rm -f "$MNT/raw.bin" "$MNT/shadow.txt" "$MNT/part3.bin"
sync
mnt_down

# Verify offline reads + fsck + post-concat sweep
"$B/invf-cat" "$IMG" mix_rs.bin "$WORK/host/off_rs.bin" >/dev/null || fail "offline cat mix_rs"
"$B/invf-cat" "$IMG" mix_sr.bin "$WORK/host/off_sr.bin" >/dev/null || fail "offline cat mix_sr"
"$B/invf-cat" "$IMG" mix3.bin "$WORK/host/off_3.bin" >/dev/null || fail "offline cat mix3"
"$B/invf-cat" "$IMG" raw_clone.bin "$WORK/host/off_rc.bin" >/dev/null || fail "offline cat raw_clone"
"$B/invf-cat" "$IMG" shadow_clone.txt "$WORK/host/off_sc.txt" >/dev/null || fail "offline cat shadow_clone"

cmp -s "$WORK/host/want_rs.bin" "$WORK/host/off_rs.bin" && pass "offline mix_rs after unlinks" || fail "offline mix_rs mismatch"
cmp -s "$WORK/host/want_sr.bin" "$WORK/host/off_sr.bin" && pass "offline mix_sr after unlinks" || fail "offline mix_sr mismatch"
cmp -s "$WORK/host/want_3.bin" "$WORK/host/off_3.bin" && pass "offline mix3 after unlinks" || fail "offline mix3 mismatch"
cmp -s "$WORK/host/raw.bin" "$WORK/host/off_rc.bin" && pass "offline raw_clone after unlinks" || fail "offline raw_clone mismatch"
cmp -s "$WORK/host/shadow.txt" "$WORK/host/off_sc.txt" && pass "offline shadow_clone after unlinks" || fail "offline shadow_clone mismatch"

"$B/invf-sweep" "$IMG" >/dev/null 2>&1 || fail "post-concat sweep failed"
"$B/invf-cat" "$IMG" mix_rs.bin "$WORK/host/swept_rs.bin" >/dev/null || fail "cat after sweep"
cmp -s "$WORK/host/want_rs.bin" "$WORK/host/swept_rs.bin" && pass "post-sweep mix_rs byte-exact" || fail "post-sweep mix_rs mismatch"

"$B/invf-fsck" "$IMG" >/dev/null 2>&1 && pass "invf-fsck clean" || fail "invf-fsck reported damage"

[ "$fails" -eq 0 ] && exit 0 || exit 1
