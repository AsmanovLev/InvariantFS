# Reclaiming Deleted Guest Space in Disk Images (`fstrim` over `invf-fuse`)

When a raw partition or full-disk image (`ext4`, `xfs`, `btrfs`, `vfat`, `ntfs`, ...) was captured from a live machine, clusters belonging to previously deleted files still hold non-zero garbage. On InvariantFS, that free-space noise lands verbatim in container fallback blobs (`!mbrblob`) or RAW segments and defeats deduplication and compression.

For **live backups** (where recovering old deleted sectors is NOT required), you can turn guest free space into sparse `INVFS_ALGO_HOLE` ranges without modifying the original image first, using zero-copy cloning + Linux `loop` + `fstrim(8)`.

---

## When NOT to use this

* **Forensic / undelete images:** `fstrim` discards unallocated blocks and turns them into zeros. Keep raw images verbatim if you need deleted-sector recovery.
* **Dirty or hibernated Windows NTFS volumes:** Do not force-mount a dirty or Fast-Startup-hibernated NTFS volume (`ntfs3` refuses by default; forcing risks filesystem corruption).

---

## Automated workflow: `tools/invf-fstrim-image.sh`

[`tools/invf-fstrim-image.sh`](../../tools/invf-fstrim-image.sh) automates the whole safe sequence for single-partition images and partitioned full-disk images (GPT/MBR):

```bash
# 1. Mount the InvariantFS volume with -o allow_other if root runs losetup/fstrim
bin/invf-fuse -o allow_other volume.img /mnt/invfs

# 2. Non-destructive run (creates /mnt/invfs/disk.img.trimmed, keeps disk.img intact)
sudo tools/invf-fstrim-image.sh /mnt/invfs/disk.img

# 3. Optional: stitch split pieces first via invf-concat, trim, verify, then replace original
sudo tools/invf-fstrim-image.sh --concat --replace /mnt/invfs/part_* /mnt/invfs/disk.img
```

What the script enforces:

1. **Same-mount zero-copy reflink clone** via `copy_file_range(2)` (`invf_copy_file_range` in `src/cli/fuse_fs.c`) into a hidden staging file — no byte-by-byte copy. Note that `cp --reflink=always` fails with `ENOTTY` on FUSE (`invf_ioctl` does not implement `FICLONE`), whereas `cp --reflink=auto` and `copy_file_range(2)` use zero-copy.
2. **Loop attach & discard check** (`losetup -f -P --show` + verifying `/sys/block/loopX/queue/discard_max_bytes` is non-zero). Partition tables are probed automatically (`lsblk`); non-FS partitions such as `swap` are skipped.
3. **RW mount + `fstrim -v`** on the staging clone only (`ntfs3` requires `-o discard` to enable `FITRIM`). The kernel `loop` driver translates `FITRIM` into `fallocate(FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE)` against `invf-fuse` (`invf_fallocate` in `src/cli/fuse_fs.c`).
4. **Live-file verification (`--verify full` default):** mounts the original **read-only** (`ro,noload` on `ext*`, `ro,norecovery` on `xfs`, `ro,rescue=nologreplay` on `btrfs`, `ro` otherwise) alongside the trimmed clone (`ro`) and compares the entire directory tree, file sizes, symlink targets, and SHA-256 of every regular file.
5. **Original left intact unless `--replace` passes cleanly:** any failure aborts and cleans up the staging clone.

---

## Manual step-by-step recipe

If you want to run the steps by hand for a single partition image on `/mnt/invfs`:

```bash
# 1. Assemble split uploads (zero-copy) if needed
bin/invf-concat /mnt/invfs/seg_* /mnt/invfs/orig.img

# 2. Zero-copy clone (cp --reflink=auto uses copy_file_range(2))
cp --reflink=auto /mnt/invfs/orig.img /mnt/invfs/trimmed.img

# 3. Attach loop device, confirm discard support, mount, trim, detach
LOOP=$(sudo losetup -f --show /mnt/invfs/trimmed.img)
cat /sys/block/${LOOP##*/}/queue/discard_max_bytes   # must be > 0
sudo mkdir -p /mnt/trim_tmp
sudo mount "$LOOP" /mnt/trim_tmp
sudo fstrim -v /mnt/trim_tmp
sudo umount /mnt/trim_tmp
sudo losetup -d "$LOOP"

# 4. Verify live files against read-only original, then retire original & sweep
sudo rm /mnt/invfs/orig.img
fusermount3 -u /mnt/invfs
INVFS_CODECPACKS=tools/codecpacks bin/invf-sweep volume.img
bin/invf-fsck volume.img
```

---

## Operational notes

* **`df` after `rm` on FUSE:** `invf_unlink` retires old data blocks lazily; live `df` may not jump immediately upon `rm orig.img`. Unmounting and running `invf-sweep` collects orphaned metadata pages and turns zeroed 64 KiB segments into `INVFS_ALGO_HOLE` entries.
* **No-`mount` alternative for NTFS:** if `root` / `loop` / `ntfs3` are unavailable on the host, [`tools/ntfs-normalize.py`](../../tools/ntfs-normalize.py) can inspect `$Volume` (`0x70`) and `$Bitmap` (`0x80`) via `ntfscat` in userspace without kernel mounting (currently writes a normalized copy; the same `$Bitmap` span loop can drive `fallocate(PUNCH_HOLE)` in place).
* **Related E2E tests:** `tools/test-reflink-concat.sh` covers `invf-concat`, `cp --reflink=auto`, and `fallocate -p` over `invf-fuse`.
