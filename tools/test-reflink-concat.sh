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

# ---- Live FUSE CHLD concat + fallocate TRIM leg (with INVFS_CHILD_SEGS=4) ----
CHLD_IMG="$WORK/chld.img"
CHLD_MNT="$WORK/mnt_chld"
mkdir -p "$CHLD_MNT"
if "$B/invf-mkfs" "$CHLD_IMG" 1 >/dev/null 2>&1; then
    INVFS_CHILD_SEGS=4 "$B/invf-fuse" -f "$CHLD_IMG" "$CHLD_MNT" >/dev/null 2>&1 &
    CHLD_PID=$!
    mounted=0
    for _ in $(seq 1 50); do
        if mountpoint -q "$CHLD_MNT" 2>/dev/null; then
            mounted=1
            break
        fi
        sleep 0.1
    done
    if [ "$mounted" -eq 1 ]; then
        dd if=/dev/urandom of="$WORK/host/p1.bin" bs=65536 count=6 status=none
        dd if=/dev/urandom of="$WORK/host/p2.bin" bs=32768 count=13 status=none
        cp "$WORK/host/p1.bin" "$CHLD_MNT/p1.bin"
        cp "$WORK/host/p2.bin" "$CHLD_MNT/p2.bin"
        if INVFS_CHILD_SEGS=4 "$B/invf-concat" "$CHLD_MNT/p1.bin" "$CHLD_MNT/p2.bin" "$CHLD_MNT/chld_cat.bin" >/dev/null 2>&1; then
            pass "FUSE invf-concat across CHLD trees"
        else
            fail "FUSE invf-concat across CHLD trees failed"
        fi
        rm -f "$CHLD_MNT/p1.bin" "$CHLD_MNT/p2.bin"
        cat "$WORK/host/p1.bin" "$WORK/host/p2.bin" > "$WORK/host/chld_want.bin"
        cmp -s "$WORK/host/chld_want.bin" "$CHLD_MNT/chld_cat.bin" && pass "FUSE CHLD concat byte-exact" || fail "FUSE CHLD concat mismatch"

        if command -v fallocate >/dev/null 2>&1; then
            avail_before=$(df -Pk "$CHLD_MNT" | awk 'NR==2 {print $4}')
            if fallocate -p -o 65536 -l 327680 "$CHLD_MNT/chld_cat.bin" 2>/dev/null; then
                avail_after=$(df -Pk "$CHLD_MNT" | awk 'NR==2 {print $4}')
                [ "${avail_after:-0}" -gt "${avail_before:-0}" ] && pass "fallocate -p reclaimed blocks live in df ($avail_before -> $avail_after KiB)" || fail "fallocate -p did not increase df free ($avail_before -> $avail_after)"
            else
                fail "fallocate -p failed on FUSE mount"
            fi

            if fallocate -z -n -o 524288 -l 65536 "$CHLD_MNT/chld_cat.bin" 2>/dev/null; then
                pass "fallocate -z -n succeeded"
            else
                fail "fallocate -z -n failed"
            fi

            if fallocate -l 900000 "$CHLD_MNT/chld_cat.bin" 2>/dev/null && [ "$(stat -c%s "$CHLD_MNT/chld_cat.bin")" -eq 900000 ]; then
                pass "fallocate extend mode=0 extended size to 900000"
            else
                fail "fallocate extend mode=0 failed"
            fi

            if fallocate -l 900000 "$CHLD_MNT/empty_ext.bin" 2>/dev/null && [ "$(stat -c%s "$CHLD_MNT/empty_ext.bin")" -eq 900000 ]; then
                pass "fallocate extend mode=0 from 0 bytes across CHLD leaves ok"
            else
                fail "fallocate extend mode=0 from 0 bytes failed"
            fi

            if fallocate -c -o 0 -l 65536 "$CHLD_MNT/chld_cat.bin" 2>/dev/null; then
                fail "fallocate --collapse-range unexpectedly succeeded"
            else
                pass "fallocate --collapse-range cleanly refused (EOPNOTSUPP)"
            fi

            python3 - "$WORK/host/chld_want.bin" <<'PYEOF'
import sys
p = sys.argv[1]
with open(p, "r+b") as f:
    f.seek(65536)
    f.write(b"\x00" * 327680)
    f.seek(524288)
    f.write(b"\x00" * 65536)
    f.seek(0, 2)
    cur = f.tell()
    if cur < 900000:
        f.write(b"\x00" * (900000 - cur))
PYEOF
            cmp -s "$WORK/host/chld_want.bin" "$CHLD_MNT/chld_cat.bin" && pass "FUSE live chld_cat.bin byte-exact after punch/zero/extend" || fail "FUSE live chld_cat.bin mismatch after TRIM"
        fi

        fusermount3 -u "$CHLD_MNT" 2>/dev/null || fusermount -u "$CHLD_MNT" 2>/dev/null || umount "$CHLD_MNT" 2>/dev/null || true
        wait "$CHLD_PID" 2>/dev/null || true

        "$B/invf-cat" "$CHLD_IMG" chld_cat.bin "$WORK/host/off_chld_cat.bin" >/dev/null 2>&1 || fail "offline invf-cat chld_cat failed"
        cmp -s "$WORK/host/chld_want.bin" "$WORK/host/off_chld_cat.bin" && pass "offline chld_cat.bin byte-exact after unmount" || fail "offline chld_cat.bin mismatch"
        "$B/invf-fsck" "$CHLD_IMG" >/dev/null 2>&1 && pass "CHLD+TRIM volume invf-fsck clean" || fail "CHLD+TRIM invf-fsck reported damage"
    else
        kill "$CHLD_PID" 2>/dev/null || true
        wait "$CHLD_PID" 2>/dev/null || true
        fail "FUSE mount failed for CHLD+TRIM leg"
    fi
else
    fail "invf-mkfs failed for CHLD+TRIM leg"
fi

[ "$fails" -eq 0 ] && exit 0 || exit 1
