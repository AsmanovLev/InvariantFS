# WP: JXL lane onto host_io (no temp files, one call per image)

**Status:** open, not started. Scope: `tools/codecpacks/jxl.codecpack` +
the WP13 pack-sweep call sites in `src/core/vol_cpack.c`.

## Why

Measured 2026-12-01 on the dev box (WSL, 600x400 JPEG, 156 KB, three runs):

| step | time |
|---|---|
| `jxlest estimate` | 2.9–4.5 ms |
| `cjxl` (encode, `--lossless_jpeg=1`) | 74–115 ms |
| `djxl` (decode-back guard) | 24–30 ms |
| total per image | **102–148 ms** |
| one `fork+exec` (`/bin/true`) | 1.0–4.4 ms |
| **process-startup share (3 spawns)** | **7–9%** |

So CPU is not the argument: the work is libjxl's. The argument is the
**number of moving parts per image** — three processes and two temp files
(`<pid>_tmp.jpg`, `<pid>_tmp.jxl`) for every JPEG, in whatever `$TMPDIR` the
sweep happens to have:

- a full or `noexec` temp dir fails the lane mid-flight (already paid once with
  `/dev/shm` on the stand);
- a crash leaves a temp file behind, and nothing owns it;
- the decode-back guard can only catch corruption when `djxl` actually ran —
  it says nothing about a spawn that died.

The pool path (`invf-plugin-host`, SPSC slot + eventfd, ADR-007) removes all
three: buffers live in the 64 MiB slot, no temp files, one long-lived worker
instead of three spawns per image.

## Explicit non-goal

**Do not delete the argv path.** Measured the same day: container conversion
spawns the pack **2 times per whole image** (2 ms of a 12.1 s run, 0.02%), and
the read path spawns it **0 times** — `cpack_member_read()` reads member data
from the volume's own blocks (`vol_read_range`), and `cpack_container_read()` is
documented "no rebuild exec". The exec tax only exists here, in JXL, and only at
7–9%. Removing argv globally would buy nothing measurable and would drop the only
language-agnostic contract for third-party packs.

## Scope

1. **JXL pack as a `.so`** with a host_io entry point: `estimate`, `encode`,
   `decode` as opcodes over the slot, replacing the three `manifest` commands
   (`estimate = jxlest estimate {in}`, `encode = cjxl …`, `decode = djxl …`).
   libjxl becomes a link-time dependency of the pack, not a subprocess call.
2. **One call per image.** Today the sweep probes (`estimate`) and then encodes;
   fold the estimate into the encode reply (it already knows the geometry) so a
   deferred/rejected image costs one call, not two.
3. **Keep the decode-back guard**, but in-memory: encode → decode into the slot →
   `memcmp` against the source bytes. The guard is the reason this lane is safe;
   it must not become a temp file.
4. **Fallback:** a pack without the `.so` (or a pool that is not available) keeps
   using the argv lane. That lane stays, undocumented as a public contract.

## Acceptance

- `tools/test-jxl.sh` passes unchanged (it is the differential oracle: same
  6 JPEGs, same stamps, bit-exact `invf-cat`, same negative and retry legs).
- `strace -f -e trace=execve` over `test-jxl` shows **0** execs of `cjxl`/`djxl`
  (today: 35 execs of `jxlest` and 2×(cjxl+djxl) per image).
- No temp files created: run with `TMPDIR=/nonexistent` and the lane still works.
- `invf-verify --deep` on the produced volume: 0 corrupt, bit-exact.
- Sweep wall time on 100 JPEGs improves by **≥5%** (the measured share) — if it
  does not, the change is refused: fewer processes is not a reason to ship a
  bigger binary.

## Risks

- **In-process libjxl crash** takes the worker, not the engine — acceptable only
  because the worker is a separate process; verify the pool restarts it.
- **Memory**: a 2 MB JPEG can decode to ~24 MB; the 64 MiB slot is enough for one
  image at a time, and the lane must refuse (not truncate) above that.
- **Sandbox**: today `helper_exec` applies Landlock + privdrop + env scrub. The
  pack must not gain more reach by moving in-process — check what the worker's
  `dlmopen` namespace actually grants.

## Where to start

`src/core/vol_cpack.c:811` and `:924` are the two places that already choose the
pool when it is available (`invfs_plugin_pool_container_cmd`); the JXL lane is
the third caller that needs the same treatment. `tools/invf-plugin-host.c` is the
worker, `src/core/invf_plugin_ipc.h` the protocol (v2: `req.extract_idx`,
in-memory buffers).
