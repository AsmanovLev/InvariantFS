# Memory Profile Baseline on Bare-Metal Stand (1.9 TiB Root Volume)

Measured on `2026-12-05` against `invf-fuse` built from commit `22f659f` (`INVFS_MEM_TRACE=1` + `SIGUSR2` + `vol_mem_stats`) booting as PID-namespace root on the bare-metal Gentoo test stand (`192.168.0.2`, Linux `6.18.57`).

## Volume & Boot Context

- **Device / FS**: `/dev/sda2`, `invfs[sda2]` `1.9T` total, `953G` used (`52%`), `911G` free (`241990352` free blocks)
- **Dataset**: `272922` files, `81306` delta records (`38 MiB`, below `262144 / 64 MiB` mount fold trigger)
- **Kernel cmdline**: `rootfstype=invfs root=/dev/sda2 invfs.survive_term invfs.memtrace=1`
- **Boot timings** (`/var/log/fuse-boot.log`):
  - `vol_open(/dev/sda2)`: `7.798s` (`sb=0.143s`, `mbuf=0.023s`, `delta=5.874s`, `pba_ref=1.144s`, `cpacks=0.613s`)
  - `build_file_table`: `20.663s` (`walk=20.523s`, `qsort=0.140s`, `272922` files)
  - FUSE mounted at `28.463s` (`max_read=1048576`, `max_write=1048576`, `max_readahead=1048576`)

## Phased `[mem-trace]` and `/proc/<pid>/status` Measurements

| Phase | `VmRSS` | `VmHWM` | Threads | `file-table` (live / cap) | `ARC-payload` | `meta-idx` total |
|---|---:|---:|---:|---:|---:|---:|
| **After mount** (`after-file-table`) | `427888 KiB` (417.9 MiB) | `427888 KiB` | 1 | `288205632 / 553648128 B` (274.9 / 528.0 MiB) | `0 / 268435456 B` (`0`) | `202497509 B` (193.1 MiB) |
| **Idle** (`sigusr2`, ~9m uptime) | `987348 KiB` (964.2 MiB) | `1261896 KiB` (1232.3 MiB) | 12 | `288206688 / 288208800 B` (274.9 MiB) | `73380 / 268435456 B` (`1`) | `739383403 B` (705.1 MiB) |
| **After `/usr` + `Dedup.zip` read** (400 files + 27 MiB) | `994332 KiB` (971.0 MiB) | `1275128 KiB` (1245.2 MiB) | 12 | `288206688 / 288208800 B` (274.9 MiB) | `73380 / 268435456 B` (`1`) | `739399817 B` (705.1 MiB) |
| **After 350 MiB sequential read** (15G `.gguf`) | `1018116 KiB` (994.3 MiB) | `1297744 KiB` (1267.3 MiB) | 12 | `288207744 / 288207744 B` (274.9 MiB) | `73380 / 268435456 B` (`1`) | `739399847 B` (705.1 MiB) |

### `meta-idx` Breakdown

| Component | After mount (`after-file-table`) | Idle (`sigusr2`) | Post-350 MiB read (`sigusr2`) |
|---|---:|---:|---:|
| `bm` (`bitmap` + `spn_bitmap` + `meta_type_bitmap`) | `193953792 B` (185.0 MiB) | `193955765 B` (185.0 MiB) | `193955765 B` (185.0 MiB) |
| `pba` (`pba_ref` hash table) | `0 B` `[0]` | `536870912 B` `[16500907]` (512.0 MiB) | `536870912 B` `[16500907]` (512.0 MiB) |
| `delta` | `8403805 B` `[81306]` (8.0 MiB) | `8404053 B` `[81329]` (8.0 MiB) | `8404113 B` `[81333]` (8.0 MiB) |
| `heat` | `4096 B` `[18]` | `16384 B` `[569]` | `32768 B` `[923]` |
| `tier` | `0 B` | `0 B` | `0 B` |
| `cmap` | `0 B` | `0 B` | `0 B` |
| `other` | `135816 B` | `136289 B` | `136289 B` |

### `/proc/<pid>/smaps_rollup` and Largest Anonymous VMAs

At idle (`sigusr2`):
- `VmPeak`: `2450212 kB`, `VmSize`: `1909620 kB`, `VmData`: `1282564 kB`
- `Pss`: `987340 kB`, `Pss_Anon`: `983732 kB`, `Pss_File`: `3608 kB`, `Private_Dirty`: `987340 kB`, `Swap`: `0 kB`

After 350 MiB read (`sigusr2`):
- `VmPeak`: `2450212 kB`, `VmSize`: `1910432 kB`, `VmData`: `1336948 kB`
- `RssAnon`: `1014500 kB`, `RssFile`: `3616 kB`

Top anonymous mappings in `/proc/<pid>/smaps` after the read workload:
- `524288 KiB` RSS (`524292 KiB` virtual) — `v->pba_ref` (`16500907` live entries)
- `281456 KiB` RSS (`281456 KiB` virtual) — `file-table` (`272922` `fs_entry` slots of `1056` bytes)
- `69296 KiB` + `65584 KiB` (`134880 KiB` / `131.7 MiB` RSS across `132428 + 66492 KiB` virtual) — volume bitmaps (`bitmap`, `spn_bitmap`, `meta_type_bitmap`)
- `9368 KiB` `[heap]` + `8696 KiB` anon + 12 glibc/FUSE worker thread arenas/buffers (`~1–6.7 MiB` each)

## Conclusions

1. **No memory leak and no ARC bloat**: `ARC-payload` remained at `73380 B` (`1` entry out of `256 MiB` budget) both at idle and after ~380 MiB of reads.
2. **Steady-state ~1 GiB RSS is structural**:
   - `pba_ref` (`512.0 MiB`) accounts for over half of RSS; it builds asynchronously after mount via `vol_pba_warmup_start` (`lazy_reclaim=1`), explaining the jump from `418 MiB` (`after-file-table`) to `964 MiB` (idle) and the `1.23–1.27 GiB` `VmHWM` spike during `pba_ref_grow` rehash (`256 MiB` -> `512 MiB`).
   - `file-table` (`274.9 MiB`, peaking at `528 MiB` capacity before final shrink) reflects `sizeof(fs_entry) = 1056 B` (inline `INVFS_FUSE_PATH_MAX = 1024`).
   - Volume bitmaps reserve `185.0 MiB` (`~131.7 MiB` resident) across the `1.9 TiB` block space.
3. **Future optimization levers (if lowering steady-state RSS on multi-TB volumes becomes a priority)**:
   - Compact `pba_ref` slot layout or `INVFS_PBA_WARMUP=0` / lazy-on-demand build (trading first-reclaim latency for `-512 MiB` idle RSS).
   - Shrink `fs_entry` (separate path buffer / arena instead of fixed 1024-byte array per entry).
