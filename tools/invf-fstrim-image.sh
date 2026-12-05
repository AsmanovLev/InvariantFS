#!/bin/bash
# invf-fstrim-image.sh — Universal zero-copy reflink + loop + fstrim + verify
# workflow for guest filesystem / disk images stored on an invf-fuse mount.
#
# Non-destructive by default: creates <image>.trimmed (or --out <path>),
# verifies live files against a read-only mount of the intact original, and
# replaces the original ONLY when --replace is passed after zero errors.

set -euo pipefail

usage() {
    cat <<'EOF'
Usage:
  invf-fstrim-image.sh [OPTIONS] <image>
  invf-fstrim-image.sh [OPTIONS] --concat <part1> <part2> [... <partN>] <image>

Options:
  -o, --out <path>       Output path for the trimmed clone (default: <image>.trimmed,
                         must be on the same invf-fuse mount for zero-copy reflink)
      --replace          Replace <image> with the trimmed clone after verification succeeds
                         (original blocks become eligible for invf-sweep / lazy reclaim)
      --verify <mode>    Verify live files before finishing: full (default), meta, none
      --concat           First assemble <part1>..<partN> into <image> via invf-concat
      --invf-concat <p>  Path to invf-concat binary (default: auto-detect)
      --allow-partial    Continue if some partitions fail to mount/trim (fail only if none trim)
  -h, --help             Show this help

Notes:
  * Requires root (CAP_SYS_ADMIN) for losetup + mount + fstrim.
  * If invf-fuse was mounted by a non-root user, mount it with `-o allow_other`
    so root's losetup/fstrim can open the backing file on the FUSE mount.
  * Do NOT use this if you need a raw forensic snapshot including deleted sectors;
    discarded free blocks become zeros (INVFS_ALGO_HOLE) on InvariantFS.
EOF
}

die() {
    echo "invf-fstrim-image: ERROR: $*" >&2
    exit 1
}

warn() {
    echo "invf-fstrim-image: WARN: $*" >&2
}

info() {
    echo "invf-fstrim-image: $*"
}

need_cmd() {
    command -v "$1" >/dev/null 2>&1 || die "missing required command: $1"
}

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_PATH=""
REPLACE=0
VERIFY_MODE="full"
DO_CONCAT=0
ALLOW_PARTIAL=0
INVF_CONCAT_BIN=""
ARGS=()

while [ $# -gt 0 ]; do
    case "$1" in
        -o|--out)
            [ $# -ge 2 ] || die "--out requires an argument"
            OUT_PATH="$2"; shift 2 ;;
        --replace)
            REPLACE=1; shift ;;
        --verify)
            [ $# -ge 2 ] || die "--verify requires an argument (full|meta|none)"
            VERIFY_MODE="$2"; shift 2 ;;
        --concat)
            DO_CONCAT=1; shift ;;
        --invf-concat)
            [ $# -ge 2 ] || die "--invf-concat requires an argument"
            INVF_CONCAT_BIN="$2"; shift 2 ;;
        --allow-partial)
            ALLOW_PARTIAL=1; shift ;;
        -h|--help)
            usage; exit 0 ;;
        --)
            shift
            while [ $# -gt 0 ]; do ARGS+=("$1"); shift; done ;;
        -*)
            die "unknown option: $1 (see --help)" ;;
        *)
            ARGS+=("$1"); shift ;;
    esac
done

case "$VERIFY_MODE" in
    full|meta|none) ;;
    *) die "invalid --verify mode '$VERIFY_MODE' (expected full, meta, or none)" ;;
esac

if [ "$REPLACE" -eq 1 ] && [ -n "$OUT_PATH" ]; then
    die "--replace and --out are mutually exclusive"
fi

if [ "$DO_CONCAT" -eq 1 ]; then
    [ "${#ARGS[@]}" -ge 3 ] || die "--concat requires at least 2 parts and 1 output <image>"
    SRC_IMG="${ARGS[${#ARGS[@]}-1]}"
    PARTS=("${ARGS[@]:0:${#ARGS[@]}-1}")
else
    [ "${#ARGS[@]}" -eq 1 ] || { usage >&2; exit 2; }
    SRC_IMG="${ARGS[0]}"
fi

[ "$(id -u)" -eq 0 ] || die "must run as root (needed for losetup, mount, and fstrim)"
need_cmd losetup
need_cmd mount
need_cmd umount
need_cmd fstrim
need_cmd lsblk
need_cmd blkid
need_cmd python3

TMPDIR_ROOT="$(mktemp -d /tmp/invf-fstrim-XXXXXX)"
MNT_TRIM="$TMPDIR_ROOT/trim_mnt"
MNT_ORIG="$TMPDIR_ROOT/orig_ro"
mkdir -p "$MNT_TRIM" "$MNT_ORIG"

LOOP_TRIM=""
LOOP_ORIG=""
STAGE_FILE=""
MOUNTED_TRIM=0
MOUNTED_ORIG=0

cleanup() {
    local rc=$?
    set +e
    if [ "$MOUNTED_ORIG" -eq 1 ]; then
        umount "$MNT_ORIG" 2>/dev/null || true
    fi
    if [ "$MOUNTED_TRIM" -eq 1 ]; then
        umount "$MNT_TRIM" 2>/dev/null || true
    fi
    [ -n "$LOOP_ORIG" ] && losetup -d "$LOOP_ORIG" 2>/dev/null || true
    [ -n "$LOOP_TRIM" ] && losetup -d "$LOOP_TRIM" 2>/dev/null || true
    [ -n "$STAGE_FILE" ] && rm -f "$STAGE_FILE" 2>/dev/null || true
    rm -rf "$TMPDIR_ROOT" 2>/dev/null || true
    exit "$rc"
}
trap cleanup EXIT INT TERM

if [ "$DO_CONCAT" -eq 1 ]; then
    if [ -z "$INVF_CONCAT_BIN" ]; then
        if [ -x "$REPO_ROOT/bin/invf-concat" ]; then
            INVF_CONCAT_BIN="$REPO_ROOT/bin/invf-concat"
        elif command -v invf-concat >/dev/null 2>&1; then
            INVF_CONCAT_BIN="$(command -v invf-concat)"
        else
            die "invf-concat not found; pass --invf-concat <path>"
        fi
    fi
    info "assembling ${#PARTS[@]} parts -> $SRC_IMG via invf-concat"
    "$INVF_CONCAT_BIN" "${PARTS[@]}" "$SRC_IMG"
fi

[ -f "$SRC_IMG" ] || die "source image not found (or not readable by root; check -o allow_other on invf-fuse): $SRC_IMG"

SRC_DIR="$(cd "$(dirname "$SRC_IMG")" && pwd)"
SRC_BASE="$(basename "$SRC_IMG")"
SRC_ABS="$SRC_DIR/$SRC_BASE"

if [ -n "$OUT_PATH" ]; then
    OUT_DIR="$(cd "$(dirname "$OUT_PATH")" && pwd)"
    FINAL_OUT="$OUT_DIR/$(basename "$OUT_PATH")"
else
    FINAL_OUT="$SRC_DIR/${SRC_BASE}.trimmed"
fi

SRC_DEV="$(stat -c '%d' "$SRC_ABS")"
OUT_DEV="$(stat -c '%d' "$(dirname "$FINAL_OUT")")"
[ "$SRC_DEV" = "$OUT_DEV" ] || die "output directory must reside on the same filesystem as '$SRC_ABS' for zero-copy reflink"

# Stage cleanly on the same mount so an interrupted run never leaves a broken target
STAGE_FILE="$(mktemp "$SRC_DIR/.invf-fstrim.XXXXXX")"

reflink_clone() {
    python3 - "$1" "$2" <<'PY'
import errno, os, sys

src, dst = sys.argv[1], sys.argv[2]
sfd = os.open(src, os.O_RDONLY)
dfd = os.open(dst, os.O_WRONLY | os.O_TRUNC)
try:
    st = os.fstat(sfd)
    total = st.st_size
    done = 0
    while done < total:
        n = os.copy_file_range(sfd, dfd, total - done)
        if n == 0:
            raise RuntimeError(f"unexpected EOF during copy_file_range at {done}/{total}")
        done += n
    os.fchmod(dfd, st.st_mode & 0o7777)
    os.fsync(dfd)
finally:
    os.close(sfd)
    os.close(dfd)
PY
}

ro_mount_opts() {
    local fstype="$1"
    case "$fstype" in
        ext2|ext3|ext4) echo "ro,noload" ;;
        xfs)            echo "ro,norecovery" ;;
        btrfs)          echo "ro,rescue=nologreplay" ;;
        *)              echo "ro" ;;
    esac
}

mount_rw_for_trim() {
    local dev="$1" fstype="$2" target="$3"
    case "$fstype" in
        ntfs)
            if ! grep -qw ntfs3 /proc/filesystems; then
                modprobe -q ntfs3 2>/dev/null || true
            fi
            if grep -qw ntfs3 /proc/filesystems; then
                mount -t ntfs3 -o discard "$dev" "$target" && return 0
            fi
            mount "$dev" "$target"
            ;;
        *)
            mount "$dev" "$target"
            ;;
    esac
}

mount_ro_for_verify() {
    local dev="$1" fstype="$2" target="$3"
    local opts
    opts="$(ro_mount_opts "$fstype")"
    if [ "$fstype" = "ntfs" ] && grep -qw ntfs3 /proc/filesystems; then
        mount -t ntfs3 -o "$opts" "$dev" "$target" 2>/dev/null && return 0
    fi
    mount -o "$opts" "$dev" "$target" 2>/dev/null || mount -o ro "$dev" "$target"
}

verify_dirs() {
    python3 - "$1" "$2" "$3" <<'PY'
import hashlib, os, stat, sys

orig_root, trim_root, mode = sys.argv[1], sys.argv[2], sys.argv[3]
CHUNK = 1 << 20

def walk_tree(root):
    entries = {}
    for dp, dns, fns in os.walk(root, followlinks=False):
        rel_dir = os.path.relpath(dp, root)
        for d in sorted(dns):
            p = os.path.join(dp, d)
            r = d if rel_dir == "." else os.path.join(rel_dir, d)
            st = os.lstat(p)
            if stat.S_ISLNK(st.st_mode):
                entries[r] = ("L", os.readlink(p))
            else:
                entries[r] = ("D", 0)
        for f in sorted(fns):
            p = os.path.join(dp, f)
            r = f if rel_dir == "." else os.path.join(rel_dir, f)
            st = os.lstat(p)
            if stat.S_ISLNK(st.st_mode):
                entries[r] = ("L", os.readlink(p))
            elif stat.S_ISREG(st.st_mode):
                entries[r] = ("F", st.st_size)
            else:
                entries[r] = ("O", st.st_mode & 0o170000)
    return entries

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(CHUNK)
            if not b:
                break
            h.update(b)
    return h.hexdigest()

a = walk_tree(orig_root)
b = walk_tree(trim_root)
if a != b:
    only_a = sorted(set(a) - set(b))
    only_b = sorted(set(b) - set(a))
    diff_m = sorted(k for k in (set(a) & set(b)) if a[k] != b[k])
    raise SystemExit(
        f"tree mismatch: only_orig={only_a[:5]} only_trimmed={only_b[:5]} diff={diff_m[:5]}"
    )

files = [k for k, v in a.items() if v[0] == "F"]
if mode == "full":
    for r in files:
        ha = sha256_file(os.path.join(orig_root, r))
        hb = sha256_file(os.path.join(trim_root, r))
        if ha != hb:
            raise SystemExit(f"content mismatch in '{r}': orig={ha} trimmed={hb}")
print(f"verified {len(files)} file(s), {len(a)} total entries ({mode})")
PY
}

info "reflinking '$SRC_ABS' -> staging clone via copy_file_range(2)..."
reflink_clone "$SRC_ABS" "$STAGE_FILE"

LOOP_TRIM="$(losetup -f -P --show "$STAGE_FILE")"
LOOP_NAME="${LOOP_TRIM##*/}"
DISCARD_MAX="$(cat "/sys/block/$LOOP_NAME/queue/discard_max_bytes" 2>/dev/null || echo 0)"
if [ "$DISCARD_MAX" = "0" ]; then
    die "loop device $LOOP_TRIM reports discard_max_bytes=0; backing filesystem or kernel rejected hole-punching"
fi
info "attached $LOOP_TRIM (discard_max_bytes=$DISCARD_MAX)"

# Discover partitioned children first; if none, treat the whole loop device as a single FS.
# Probe FSTYPE via blkid directly rather than relying on udev-populated lsblk cache.
mapfile -t DEV_ROWS < <(lsblk -rn -o PATH,TYPE "$LOOP_TRIM" | awk '$2=="part" {print $0}')
if [ "${#DEV_ROWS[@]}" -eq 0 ]; then
    DEV_ROWS=("$LOOP_TRIM loop")
fi

if [ "$VERIFY_MODE" != "none" ]; then
    LOOP_ORIG="$(losetup -f -P -r --show "$SRC_ABS")"
fi

TRIMMED_COUNT=0
SKIPPED_COUNT=0

for row in "${DEV_ROWS[@]}"; do
    IFS=' ' read -r dev_trim dtype <<< "$row"
    fstype="$(blkid -o value -s TYPE "$dev_trim" 2>/dev/null || true)"

    if [ -z "$fstype" ] || [ "$fstype" = "swap" ] || [ "$fstype" = "LVM2_member" ]; then
        info "skipping $dev_trim (type=${dtype}, fstype=${fstype:-none})"
        SKIPPED_COUNT=$((SKIPPED_COUNT + 1))
        continue
    fi

    # Map trim dev -> corresponding read-only original loop dev (/dev/loopX or /dev/loopXpN)
    suffix="${dev_trim#"$LOOP_TRIM"}"
    dev_orig="${LOOP_ORIG}${suffix}"

    info "mounting $dev_trim ($fstype) rw for fstrim..."
    if ! mount_rw_for_trim "$dev_trim" "$fstype" "$MNT_TRIM"; then
        [ "$ALLOW_PARTIAL" -eq 1 ] || die "failed to mount $dev_trim ($fstype) rw; refusing to risk inconsistent trim (use --allow-partial to skip)"
        warn "failed to mount $dev_trim ($fstype) rw; skipping (--allow-partial)"
        SKIPPED_COUNT=$((SKIPPED_COUNT + 1))
        continue
    fi
    MOUNTED_TRIM=1

    if ! trim_out="$(fstrim -v "$MNT_TRIM" 2>&1)"; then
        umount "$MNT_TRIM" 2>/dev/null || true
        MOUNTED_TRIM=0
        [ "$ALLOW_PARTIAL" -eq 1 ] || die "fstrim failed on $dev_trim ($fstype): $trim_out"
        warn "fstrim failed on $dev_trim ($fstype): $trim_out; skipping (--allow-partial)"
        SKIPPED_COUNT=$((SKIPPED_COUNT + 1))
        continue
    fi
    info "  $dev_trim ($fstype): $trim_out"
    sync -f "$MNT_TRIM" 2>/dev/null || true
    umount "$MNT_TRIM"
    MOUNTED_TRIM=0

    if [ "$VERIFY_MODE" != "none" ]; then
        mount_ro_for_verify "$dev_orig" "$fstype" "$MNT_ORIG" || die "failed to mount original $dev_orig ($fstype) ro for verify"
        MOUNTED_ORIG=1
        mount_ro_for_verify "$dev_trim" "$fstype" "$MNT_TRIM" || die "failed to remount trimmed $dev_trim ($fstype) ro for verify"
        MOUNTED_TRIM=1

        verify_msg="$(verify_dirs "$MNT_ORIG" "$MNT_TRIM" "$VERIFY_MODE")" || die "verification failed on $dev_trim ($fstype): $?"
        info "  verify $dev_trim: $verify_msg"

        umount "$MNT_TRIM"; MOUNTED_TRIM=0
        umount "$MNT_ORIG"; MOUNTED_ORIG=0
    fi

    TRIMMED_COUNT=$((TRIMMED_COUNT + 1))
done

[ "$TRIMMED_COUNT" -gt 0 ] || die "no filesystems were trimmed (skipped=$SKIPPED_COUNT)"

if [ -n "$LOOP_ORIG" ]; then
    losetup -d "$LOOP_ORIG"
    LOOP_ORIG=""
fi
losetup -d "$LOOP_TRIM"
LOOP_TRIM=""

# Flush staging file cleanly before final rename
python3 - "$STAGE_FILE" <<'PY'
import os, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
try:
    os.fsync(fd)
finally:
    os.close(fd)
PY

if [ "$REPLACE" -eq 1 ]; then
    mv -f "$STAGE_FILE" "$SRC_ABS"
    STAGE_FILE=""
    info "DONE: replaced '$SRC_ABS' with trimmed & verified image ($TRIMMED_COUNT filesystem(s) trimmed)"
else
    mv -f "$STAGE_FILE" "$FINAL_OUT"
    STAGE_FILE=""
    info "DONE: wrote '$FINAL_OUT' ($TRIMMED_COUNT filesystem(s) trimmed); original '$SRC_ABS' left untouched"
fi
