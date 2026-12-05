#!/usr/bin/env python3
"""Write a separate NTFS image with free clusters replaced by zeros."""
import argparse
import os
import stat
import struct
import subprocess
import sys
from pathlib import Path

WINDOW = 1 << 20
ZERO = bytes(WINDOW)


def attribute(source, inode, attr_type, limit):
    fd = source.fileno()
    argv = ["ntfscat", "-i", str(inode), "-a", str(attr_type), f"/proc/self/fd/{fd}"]
    with subprocess.Popen(argv, stdout=subprocess.PIPE, pass_fds=(fd,)) as process:
        data = process.stdout.read(limit + 1)
        if len(data) > limit:
            process.kill()
            raise ValueError(f"NTFS attribute {attr_type} of inode {inode} is too large")
        if process.wait():
            raise ValueError(f"cannot read NTFS attribute {attr_type} of inode {inode}")
    return data


def used_ranges(bitmap, clusters):
    """Yield (allocated, cluster count), excluding the first and final clusters."""
    cursor = 1
    end = clusters - 1
    while cursor < end:
        value = bool(bitmap[cursor // 8] & (1 << (cursor % 8)))
        start = cursor
        while cursor < end:
            byte = bitmap[cursor // 8]
            if cursor % 8 == 0 and cursor + 8 <= end and byte == (255 if value else 0):
                cursor += 8
            elif bool(byte & (1 << (cursor % 8))) == value:
                cursor += 1
            else:
                break
        yield value, cursor - start


def output_range(source, output, count, sparse):
    if sparse:
        output.seek(count, os.SEEK_CUR)
        return
    while count:
        take = min(count, WINDOW)
        data = source.read(take) if source else ZERO[:take]
        if len(data) != take:
            raise ValueError("source ended during normalization")
        output.write(data)
        count -= take


def normalize(source, output, initial, bitmap, cluster_size, clusters, sparse):
    offset = cluster_size
    cleared = 0
    source.seek(0)
    output_range(source, output, cluster_size, False)
    for allocated, clusters_in_run in used_ranges(bitmap, clusters):
        count = clusters_in_run * cluster_size
        if allocated:
            source.seek(offset)
            output_range(source, output, count, False)
        else:
            output_range(None, output, count, sparse)
            cleared += count
        offset += count
    source.seek(offset)
    output_range(source, output, initial.st_size - offset, False)
    final = os.fstat(source.fileno())
    if (initial.st_size, initial.st_mtime_ns, initial.st_ctime_ns) != (
        final.st_size, final.st_mtime_ns, final.st_ctime_ns
    ):
        raise ValueError("source changed during normalization")
    output.flush()
    return cleared


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="offline, clean NTFS partition image")
    parser.add_argument("output", help="new image path (sparse where supported), or - for a byte stream")
    args = parser.parse_args()

    with args.source.open("rb") as source:
        initial = os.fstat(source.fileno())
        if not stat.S_ISREG(initial.st_mode):
            raise ValueError("source must be a regular partition-image file")
        boot = source.read(512)
        if len(boot) != 512 or boot[3:11] != b"NTFS    " or boot[510:] != b"\x55\xaa":
            raise ValueError("invalid NTFS boot sector")
        sector, per_cluster = struct.unpack_from("<HB", boot, 11)
        sectors, = struct.unpack_from("<Q", boot, 40)
        if sector not in (512, 1024, 2048, 4096) or per_cluster not in (
            1, 2, 4, 8, 16, 32, 64, 128
        ):
            raise ValueError("unsupported NTFS sector/cluster geometry")
        cluster_size = sector * per_cluster
        clusters = sectors // per_cluster
        if clusters < 3 or sectors * sector > initial.st_size:
            raise ValueError("invalid or truncated NTFS partition size")
        volume_info = attribute(source, 3, 0x70, 12)
        if len(volume_info) != 12 or struct.unpack_from("<H", volume_info, 10)[0] & 1:
            raise ValueError("the NTFS volume must be clean")
        bitmap_size = (clusters + 7) // 8
        bitmap = attribute(source, 6, 0x80, (bitmap_size + 7) & ~7)
        if len(bitmap) < bitmap_size or not bitmap[0] & 1:
            raise ValueError("invalid NTFS allocation bitmap")

        if args.output == "-":
            current = os.fstat(sys.stdout.fileno())
            if (current.st_dev, current.st_ino) == (initial.st_dev, initial.st_ino):
                raise ValueError("output refers to the source")
            cleared = normalize(source, sys.stdout.buffer, initial, bitmap,
                                cluster_size, clusters, False)
        else:
            destination = Path(args.output)
            with destination.open("xb") as output:
                output_id = os.fstat(output.fileno())
                try:
                    cleared = normalize(source, output, initial, bitmap,
                                        cluster_size, clusters, True)
                    os.fsync(output.fileno())
                except BaseException:
                    try:
                        current = destination.lstat()
                        if (current.st_dev, current.st_ino) == (output_id.st_dev, output_id.st_ino):
                            destination.unlink()
                    except FileNotFoundError:
                        pass
                    raise
        print(f"Normalized {cleared} bytes in free NTFS clusters", file=sys.stderr)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as exc:
        sys.exit(f"ntfs-normalize: {exc}")
