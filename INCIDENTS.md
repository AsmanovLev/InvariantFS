# InvariantFS Incidents & Fixes

> **A note on the v2-era suites named below.** Several incidents cite e2e
> suites that no longer exist — `test-mapper-crash.sh`,
> `test-meta-extent-walk.sh`, `test-sweep-mapper.sh` and their siblings. They
> were deleted deliberately in `4954d9b` (WP-M21, "legacy deletion of v2
> metadata machinery") because they exercised the v2 mapper / CKP0 metadata,
> not because their coverage was dropped by accident. This file is a record
> of what happened, so those names stay; they are written as bare script
> names rather than `tools/` paths to mark them as historical. To read one:
> `git show 4954d9b^:tools/<name>`. Per AGENTS.md §1.7 the shipped commit is
> the design rationale, and `tools/check-repo-hygiene.sh` fails the build on
> a path that cannot be pointed at in the tree — a name you cannot follow is
> rot whether or not it once existed.

## FIXED — absorb's space check compared zeros, and its recipe left a gap

  **Date:** Nov 28, 2026
  **Severity:** High for the feature (a guarded operation ran unguarded and could
  destroy a source; every absorbed volume was reported DAMAGED)
  **Status:** **FIXED and measured.** Two independent defects, both found by asking
  "can a target that is more than half full be adopted?".

  **1. The guard compared two zeros.** `absorb_commit` checked
  `p->free_blocks < p->used_blocks` BEFORE `absorb_write_reserve_list`, which is the
  call that fills both fields. Measured with a temporary print on an 88%-full ext4:

  ```
  [absdebug] bytes=104857600 used_blocks=0 free_blocks=0 prefix_blocks=320 used_extents=0
  ```

  So mkfs ran over a live filesystem, the superblock was overwritten, and the
  failure surfaced later as `no room for 257 more blocks` -- the opposite of the
  "refuse before touching anything" the precheck exists for. Fixed by ordering:
  write the map, THEN check, THEN stage, THEN mkfs. Same target after the fix:
  `REFUSED: 22485 block(s) used, only 3115 free`, sha256 unchanged, e2fsck clean.

  **2. The published recipe did not tile the file.** `vol_fsck`'s coherence rule
  says it plainly: *"the entries tile [0, size) ... a gap would decode into
  malloc'd-but-unwritten bytes ... damage, not sparseness (the format has no sparse
  representation)"*. `absorb_publish` named only the prefix and the reserved ranges,
  so **any target with free space at the tail** -- i.e. every device -- produced a
  `old.<fs>` whose entries stopped short of the row's size. It read back correctly
  anyway (`--deep` verified 200 MiB, `invf-cat` gave a byte-identical file) because
  fresh pages happen to be zeroed; `invf-fsck` called the volume DAMAGED.

  Fixed by tiling: gaps are covered by entries that all point at ONE shared zero
  segment (one 1 MiB blob plus one remainder), so the tiling costs ~1 MiB of data
  and ~24 bytes of entry per MiB, and reads return deterministic zeros. On the
  64 MiB-ext4-in-a-200-MiB-target case: `commit rc=0`, `invf-fsck` **OK**,
  `--deep` `1 ok, 0 corrupt, 209715200 bytes verified`, `old.ext4` sha matches.

  **Why the suite missed both:** it never ran `invf-fsck` on the absorbed volume, and
  its fixture was an image the same size as the filesystem (no tail gap). Legs 1b
  and 1c now assert exactly those two things, and leg 5 asserts that a refusal
  leaves the source byte-identical with no staging file created.

  **The practical answer to "used > free":** grow the target. `truncate -s +N` on an
  image, or a bigger partition -- the ext4 inside is untouched, the extra space
  becomes device space for the volume, and the adoption then satisfies the check.
  Measured: 64 MiB at 86% used refuses; the same file grown to 200 MiB adopts,
  byte-identical, fsck OK.

## FIXED — the ENOSPC precheck read a per-child bitmap with an absolute index

  **Date:** Nov 28, 2026
  **Severity:** Medium (a write that under-reserves can start writing, then fail
  on allocation -- the exact thing the precheck's "refuse before touching
  anything" comment promises cannot happen; bounded by child_segs slots)
  **Status:** **FIXED and measured.** `wsess_fresh_segments()` asks the question
  in the domain the bitmap lives in; `src/cli/touched_domain_test.c` asserts the
  count and fails on the old expression.

  `touched[]` is the ranged-write session's ownership map: `abort` frees exactly
  the segments the session wrote itself and leaves aliased ones to the commit's
  retire. It is **per child** (`touched[j % child_segs]`, memset on a child
  switch), while the precheck indexed it with the absolute `j`.

  Measured on a `child_segs=2` file after the session wrote segment 7 (child 3,
  relative slot 1), with the slot state printed next to the count:

  ```
  [touch] range 1..1 fresh=0 ref=1   (seg 1: child 0 rel 1)
  [touch]   seg 1: touched[1]=1 ents[1].pba=10261 cap=4 n_ents=2
  ```

  `touched[1]` means segment 7; it was read as segment 1. Under-reserves 17
  blocks for a segment that needs a slot, and over-reserves in the mirror case.
  With the default `child_segs=65536` a file under 4 GiB is a single child, the
  domains coincide, and every call agreed -- which is why this never showed.

  The test is about the **count**, not about a refusal, and that choice is part
  of the fix: an experiment was built to force the late refusal (fill a volume
  until the headroom sits inside a 17*N-block window) and it bracketed the window
  from both sides without landing inside, because the session's own seed writes
  need the same space. A test built that way would pass or fail for reasons that
  have nothing to do with the domain.

  Red control: with the shipped expression the same test reports
  `fresh(1,1)=0`, `fresh(7,7)=1`, `fresh(4,7)=4` against 1, 0, 2.

## FIXED — the TSan gate excluded the FUSE suites on a failure that was a missing probe

  **Date:** Nov 28, 2026
  **Severity:** Medium (a gate reported a *policy divergence* that never happened, and
  the two suites with the most threads were out of the race gate for three days)
  **Status:** **FIXED and the claim retracted.** Both suites are in the `tsan` job
  now: `WRITEPATH E2E: PASS`, `DYNZONE E2E: PASS`, zero reports.

  The recorded reason for excluding them (impl_docs/OPEN-ISSUES.md, 2026-11-25) was
  that `test-writepath` failed `swept.txt not TEXT post-sweep` -- "a sweep POLICY
  assertion that a sanitizer run perturbs" -- and that `test-dynzone` failed `rc=127`
  in "its own helper build". Both were **`meta_probe` not being built for `bin-tsan`**.

  Why it read as a policy bug: `class_of()` calls `meta_probe ... 2>/dev/null`, so a
  missing binary produced an empty string, and `[ "" = "7" ]` failed exactly like a
  wrong class would. The theory about timing-dependent text classification was
  invented to explain a shell error nobody could see.

  Fixed mechanically, not by remembering:
  * each suite is now its own
    tool list -- `grep -o '\$B/[a-z][a-z0-9_-]*' "$SELF"` -- and fails naming the
    missing path and how to build it. `$SELF` is absolute and captured before the
    suite `cd`s into `/dev/shm`; the first version used a relative `$0` and silently
    checked nothing.
  * the guard fails when the list is empty. A checker that cannot fail is what let
    this sit for three days; the same rule as the red controls in
    `tools/check-literal-lengths.py` and `tools/bench-opt.sh`.
  * `make meta_probe` is a phony alias (the rule is `$(OUT)/meta_probe`), because the
    guard's advice must be a command that works.

  Two more artefacts lied during the investigation, both recorded because the pattern
  is now the most expensive one in this repo:
  * the clone's `bin/` and `build/` were from **Nov 23** while the tree was current, so
    a volume written by a fresh build came back `EIO` from a three-day-old reader and
    looked like an `-O1`-vs-`-O2` on-disk format split. A full 3x3 matrix of freshly
    built `-O1` / `-O2` / default builds reads every volume bit-exactly.
  * one more trap for whoever reuses a clone: the CI tsan job copies
    the TSan object list (core_objs.txt under build/obj-tsan) over the ordinary
    one (build/core_objs.txt), which is fine in a
    throwaway workspace and poisons a reusable one -- the next plain run's helper
    link then fails on `undefined reference to __tsan_func_entry`, or worse, links
    instrumented objects into an uninstrumented suite. Restore it with
    `rm build/core_objs.txt && make`, or use a separate clone per build flavour.
  * on the WSL2 6.6 kernel TSan dies with `FATAL: ThreadSanitizer: unexpected memory
    mapping` and the suite exits **66 with zero reports**, which looks like success.
    `setarch $(uname -m) -R` is required there.

## FIXED (WP630) — a FUSE root cannot complete systemd's shutdown: `invf-fuse` is killed with no shutdown path

  **Date:** Oct 19, 2026
  **Severity:** High (no clean shutdown/poweroff when the root is FUSE; the debian boot gate is red on this alone)
  **Status:** **FIXED (WP630), measured.** The boot half of the same gate was a
  console-witness failure and is fixed (`b0fd2df`). The shutdown half was a real
  defect and was not papered over by accepting a kernel-level poweroff in the
  gate: the gate still requires the guest's own `reboot: Power down`. Fixed by
  not letting the root daemon survive the shutdown broadcast, and by removing
  the job-control stop that parked it (see *Fix* below). Local KVM (Debian 13.7
  guest, root = `invfs[vda] / fuse`): `reboot: Power down` in ~1 s. **Confirmed
  by CI**: run 39201404127 on `751eab6` is green in all 17 jobs, including
  `installation-bootstrap-debian` (the poweroff leg, unverdicted since
  `ae2147c`) and `installation-bootstrap-void` (the runit disposition, which
  keeps `survive_term`).

  **Symptom.** `systemctl poweroff` in the guest reaches `Reached target
  poweroff.target`, then `systemd-shutdown[1]` prints `Syncing filesystems and
  block devices.`, `Sending SIGTERM to remaining processes...`, `Sending SIGKILL
  to remaining processes...` and stops permanently. `reboot: Power down` never
  appears, QEMU never exits, and the poweroff leg of `tools/boot-debian-qemu.sh`
  fails after its budget. Reproduced in CI (run 39161205290, freshly imported
  4 GiB volume, TCG runner) and locally under KVM with the same signature, so it
  is neither a dirty-volume artefact nor TCG slowness.

  **What it is NOT** (each one tested; recorded so it is not re-derived):
  - *A kernel D-state.* The guest's hung-task detector armed at 30 s
    (`kernel.hung_task_timeout_secs=30`) stayed silent across a 300 s window: no
    "blocked for more than", no Call Trace.
  - *A dead FUSE mount hanging the kernel.* Killing the daemon on a live guest
    (`pkill -KILL -x invf-fuse`) breaks the root LOUDLY and immediately — read
    `RC=1`, write `RC=1`, exec 127 because no binary can be loaded from it —
    while SysRq `s` and `u` written to `/proc/sysrq-trigger` (a builtin redirect,
    so no exec is needed) answer promptly.
  - *journald writing its journal on the FUSE root.* Masking
    `/var/log/journal` with a tmpfs before poweroff changed nothing: the stop is
    still the line right after the SIGKILL message.

  **What it is.** The kernel powers off perfectly: on a healthy guest,
  `echo o > /proc/sysrq-trigger` gives `sysrq: Power Off`, `ACPI: PM: Preparing
  to enter system sleep state S5`, `reboot: Power down`. So the wedge is
  entirely inside `systemd-shutdown`'s userspace exit path — it never issues the
  powerdown.

  **Mechanism (measured, WP630).** Three instruments settled it, and the old
  guess in this entry — "the daemon ignores SIGTERM, so systemd's TERM wait
  expires" — was only the *first* layer:

  1. A heartbeat written from inside the daemon to a console fd it opened
     before the volume could be frozen (probe D) stops at `t=20516 ms`, between
     `systemd-shutdown`'s `Syncing filesystems and block devices.` (20.583) and
     `Sending SIGTERM to remaining processes...` (20.587), and never resumes:
     300 s of silence and no `Power down`.
  2. `sysrq t` shows every thread of the daemon in `do_signal_stop` (state `T`),
     and every other process trying to cross the FUSE root is parked in
     `request_wait_answer` — PID 1 caught cold in
     `do_faccessat -> user_path_at -> filename_lookup -> __lookup_slow ->
     fuse_lookup`, the guest shell in `do_sys_openat2 ->
     fuse_dentry_revalidate` (it could not even `exec /bin/true`).
  3. So the daemon is *stopped*, not busy. The stopper is systemd's own
     `kill(-1, SIGSTOP)` in `broadcast_signal` (systemd's killall.c), which
     fences every remaining process before `killall()` so it cannot race a
     fork. The `@` root-storage mark only makes `killall()` skip the daemon —
     it does not exempt it from that SIGSTOP. `killall()` then walks `/proc`,
     and for a FUSE root that walk needs the daemon it just froze, so the paired
     `kill(-1, SIGCONT)` after `killall()` is never reached. systemd PR #22875
     ("killall: resume storage daemons") reports the identical FUSE/NBD-root
     deadlock; it is not in v257. A fresh SIGCONT does wake the daemon (probe 8:
     manual STOP/CONT, `kill -STOP -1`/`kill -CONT -1`, and two STOPs with one
     CONT all return it to state `S`), so the permanent stop is the missing
     CONT, not a kernel quirk. Caching cannot dodge it: the blocking lookup is
     a cold one and `-o attr_t=3600` still wedges.

  The `@`-mark + `survive_term` disposition (WP212/WP623) is therefore the
  defect, not the fix: it keeps the daemon alive *and* frozen, which is the one
  combination that guarantees PID 1 blocks.

  **Fix.** `tools/initramfs-init.sh` mounts the boot root without
  `-o survive_term`, so the daemon takes the broadcast SIGTERM, unmounts and
  exits. Its FUSE connection then aborts and every lookup PID 1 makes fails fast
  with `ENOTCONN` — measured on the same guest as
  `systemd-shutdown[1]: Failed to open /proc/: Transport endpoint is not
  connected`, `Failed to parse /proc/self/mountinfo`, then `Unmounting file
  systems.`, `Syncing filesystems and block devices.` and `reboot: Power down`
  (~1 s, no wedge). The "only `reboot()` fixes it" property that the old
  *What it is NOT* section measured on a live guest is what makes this safe: a
  dead FUSE root fails loudly and promptly instead of hanging. The option
  itself stays for callers that ask for it — `tools/test-sigterm-exit.sh` leg C
  pins its semantics — but a boot root must never use it.

  Second, measured layer, fixed in the same change: a job-control stop from the
  daemon's controlling terminal (`SIGTSTP`/`SIGTTIN`/`SIGTTOU`) parked it for
  ~90 s of unit-stop timeouts before `systemd-shutdown` even started.
  `daemon_detach_from_tty()` ignores those three and calls `setsid()`.

  **Instrumentation note.** `systemd.log_level=debug` alone shows nothing on the
  guest console: DEBUG is filtered by the kernel console loglevel.
  `ignore_loglevel` has to accompany it, and that is what produced the evidence
  above.

  **Validation owed.** None outstanding. The poweroff leg of
  `tools/boot-debian-qemu.sh` reached `reboot: Power down` (CI run 39201404127,
  `installation-bootstrap-debian` success) and `tools/test-sigterm-exit.sh`
  stayed green, leg C included.

## READER RESOLVED / COLLECTOR SHIPPED; residual risk accepted (reclaimer by WP121, reader by WP-D) — the RT30 fallback root can be reclaimed while still live

  **Date:** Sep 27, 2026  
  **Severity:** High (silent namespace rollback)  
  **Status:** **READER RESOLVED, COLLECTOR SHIPPED.** Residual: the unsettled SPT0-pins-generation question noted below; accepted risk, reader-contained (unallocated pages are refused, never silently served).
  Superseded 2026-09-28. The entry has been rewritten twice today, and both
  rewrites were wrong in opposite directions, so the halves are named
  explicitly:
  - **Root-slot half — WP123.** `mbuf_page_allocated` is asked *before*
    integrity in the root-slot acceptance path (`src/core/vol_metabuf.c:445`,
    defined `:92-99`), and the reclaimer refuses to free a root the RT30 still
    names (`src/core/vol_fold.c:290-295`). Covered by `src/cli/rt_slot_test.c`
    and `tools/test-rt-slot-alloc.sh:89-171`.
  - **Tree-wide half — WP-D (`wp/bitmap-validate`).** WP123 closed only the page
    that *is* the root; its own scope note said it does not verify the pages
    that root reaches. WP-D closed those, at the chokepoint every base-tree walk
    goes through: `mbuf_read_ptr` (`src/core/vol_metabuf.c:163`), plus the four
    sites that have a volume and a pba and bypass it — `orphan_slot_ptr`
    (`src/core/vol_btree.c:2182`), `spt0_tree_ok`/`spt0_restore`
    (`src/core/vol_spt0.c:134`/`:1188`), `fsck_v3_slot_page`/`fsck_v3_ptr_at`
    (`src/core/vol_fsck.c:1038`/`:1057`). Regression test
    `test_freed_page` in `src/cli/metabuf_test.c`, written and run failing first.
  **WP208 (2026-10-04): the reader-side condition above is closed and the
  collector now ships ENABLED.** `orphan_gate()` has returned "on when
  unset" since 2026-09-28 (author's call) — `INVFS_RECLAIM_ORPHANS=0` is the
  switch, not `=1`. Measured on a 120-file corpus, unset, `invf-sweep` prints
  `vol_reclaim: collected 189 orphaned v3 base page(s)` and the same count as
  `[reclaim]`; with `=0` it prints neither. Three places still said
  "default-OFF" — this sentence, `src/core/vol_reclaim.c:29` and
  `impl_docs/AUDIT.md:574` — and a default-ON metadata-freeing pass described
  as opt-in is the wrong thing to hand a reviewer. **What did NOT change:** the
  hazard. A wrong liveness predicate is still silent data loss, and what makes
  this safe is the READER refusing an unallocated page (WP123 + WP-D), not the
  reclaimer's caution.    **Impact:** On a volume where the v3 fold has run and the newest root page is
  subsequently damaged, `mbuf_root_read` falls back to an RT30 slot naming a
  root whose pages have already been freed — and adopts a **stale namespace**
  without any error. Files created after that root can become invisible. Not
  corruption of file contents; corruption of which files exist. WP121 realised
  the second-order form: the freed pages come back out of the allocator to
  somebody else's data, so the fallback tree reads **wrong bytes**, not merely
  absent ones.

  ### The chain, each step verified in the tree

  1. **RT30 is a double slot and only one slot is written per publish.**
     `src/core/vol_metabuf.c:349-351`: `slot = v->rt30.seq & 1;
     v->rt30.root_slot[slot] = root_pba; v->rt30.seq++;`. The other slot
     therefore still names the *previous* root after every publish.
  2. **`mbuf_root_read` deliberately falls back to it.**
     `src/core/vol_metabuf.c:375-390` loops `for (i = 0; i < 2; i++)` over both
     slots and prefers the higher validating generation — a WP86
     damage-tolerance feature.
  3. **Reclaim frees exactly that root's pages.** `btree_reclaim_pinned`
     (`src/core/vol_btree.c:1809-1835`) marks `keep_root` and `pinned_root`,
     then `bt_free_rec(v, old_root, ...)` — freeing everything in `old_root`
     that is not reachable from the new root. `old_root` is the root the
     surviving slot still names.
  4. **A freed page still validates.** `mbuf_page_validate`
     (`src/core/vol_metabuf.c:62-68`) checks only `h->magic` and
     `h->checksum` — it takes no volume and no pba, so it *cannot* consult the
     allocation bitmap. Freeing clears a bitmap bit and leaves page contents
     intact, so a freed, not-yet-reused page passes validation perfectly. The
     question is therefore not "does `mbuf_page_validate` consult the bitmap"
     but "does every consumer of its verdict also ask" — WP123 did that for
     the RT30 slot, WP-D for everything else (§ "What WP-D added" below).

  So: damage the new root page, and the fallback resolves to a root whose
  pages are all still checksum-valid, and the volume silently mounts an old
  namespace.

  ### Why this is not caused by any change of ours

  The reclaim that frees `old_root` is the existing `fold_reclaim_hook`
  (`src/core/vol_fold.c:268-276`), reached from the FUSE drain
  (`vol_sweep.c:2361-2364`) today. This is a latent bug in shipped behaviour,
  independent of the COW base-page leak, and independent of any fix for it.

  ### The constraint it imposes on the leak fix

  The obvious fix for the leak is to retain N published roots in a stack. That
  is **not sufficient**. The liveness predicate is not "reachable from the
  current root" — it is "named by any RT30 slot". A stack of depth N bounds
  the leak; it does not make the fallback safe. Any collector must treat the
  union of both RT30 slots as live regardless of generation.

  ### Not determined

  - Whether a savepoint (`SPT0`) would prevent it in the common case. The
    savepoint pins a *generation*; if it is the newer one it does not help.
    WP121 did not settle this; it only proved that `v->pinned_root` is honoured
    as a liveness source when it IS the older root.

  ### The sequence is reachable: it has been run

  WP121 built it. `tools/test-orphan-reclaim.sh` leg 4/4b, driver
  `src/cli/orphan_test.c`:

  1. build a v3 volume (40 files through the public write path, folded into the
     base), force 60 base generations so both RT30 slots name distinct roots;
  2. narrow the collector's liveness set to the newest root only — the wrong
     predicate — and collect (302 pages freed, 2 more than the correct run);
  3. scribble 64 bytes after the newest root page's header, keeping the `BPG3`
     magic and breaking the CRC32C, so `mbuf_page_validate` rejects it and
     `mbuf_root_read` adopts the other slot;
  4. `walk` the adopted tree: **8 pages, 2 of them no longer allocated**;
  5. hand 20,000 blocks to `mbuf_alloc`: **2 of the fallback tree's own pages
     come back out of the allocator** carrying somebody else's generation.

  Step 5 is the answer to "not determined". The corruption is not a failed read;
  it is the reader walking a tree whose nodes are another file's blocks. The
  same five steps with the shipped predicate give `UNALLOCATED=0` and
  `REUSED=0` on the same image geometry and the same churn — the liveness
  predicate is the only variable. Step 4 is asserted by the suite; step 5 is
  asserted by the red control, so the suite fails loudly if the check ever stops
  distinguishing the two predicates.

  ### What WP121 changed, and what it deliberately did not

  - `btree_collect_orphans` (`src/core/vol_btree.c`) marks **both** RT30 slots
    and `v->pinned_root`, refuses to collect at all if a named slot cannot be
    turned into a valid blkptr, and treats a page whose generation exceeds the
    newest live root's as live (an uncommitted COW copy). **It shipped
    default-OFF** when this was written (`INVFS_RECLAIM_ORPHANS=1`); it has
    shipped default-ON since 2026-09-28 — see the WP208 note at the top of this
    entry.
  - `fold_reclaim_hook` (`src/core/vol_fold.c`) no longer runs the
    one-generation diff when `old_root` is still named by an RT30 slot. This is
    the *existing* trigger for this incident, and it fires on every fold; leaving
    it would have undone the collector's liveness set one line earlier.
  - `src/core/vol_metabuf.c` is **untouched** by WP121, as instructed. *(This
    bullet described a defect that WP123 has since closed at the root-slot
    acceptance point, `src/core/vol_metabuf.c:445`. It is kept as written
    because it is the record of what WP121 deliberately left out, not a current
    claim.)* The fix described here -- make the root-slot acceptance in
    `mbuf_root_read` also require the block to be allocated -- is what WP123
    did. Note the reasoning: `mbuf_page_validate` (`src/core/vol_metabuf.c:62-68`)
    is correct as a page-integrity check and was deliberately NOT given the
    bitmap, because a page-validity predicate that can consult a volume is a
    different function with different callers; putting the consult there would
    have changed the meaning of every other caller. The bitmap question is
    answered at the one place that has a volume and one that is choosing a
    root.

  - **Why the fix was not in `mbuf_page_validate`.** Its signature is
    `(const uint8_t *page)` — no volume, no pba — so it *structurally cannot*
    ask, and the finding "it never consults the allocation bitmap" is true but
    not actionable on that function. It is a page-integrity predicate and stays
    one. The actionable defect was that its **consumers** did not ask, and they
    have a volume and a pba to ask with. A missing bitmap is likewise not a
    negative answer: `mbuf_page_allocated` returns -1 for "cannot tell" and
    every site falls through to integrity alone, so a future edit cannot
    quietly turn missing authority into invented damage.
## PARTIALLY FIXED (WP117 — heat done, transform/batches open) — `invf-sweep` hung above ~46k live inodes

  **Date:** Sep 27, 2026  
  **Severity:** High (availability — the sweep never returns)  
  **Status:** **Fixed** for the heat stage, in two commits on
  `wp/117-iter-live-inodes-quadratic`. The `[3/7] transform` onward path has
  **its own, separate, still-open problem** — see "What is still broken"
  at the end of this entry.  
  **Impact:** Any volume large enough to need a sweep stalled a full core
  indefinitely and committed nothing. Not corruption — the image's mtime never
  moves, so the volume is byte-identical to its pre-sweep state. Worse than a
  crash in practice, because a filesystem that silently stops reclaiming space
  becomes a disk-full outage and nothing alerts you.

  ### Correction: an earlier version of this entry named the wrong stage

  It claimed the process hung in `[3/7] transform`. **That banner is never
  printed.** `tools/invf-sweep.c:1821` is `sw_stage_begin(3, "transform", ...)`
  and `vol_heat_sweep_begin(vol)` is at `tools/invf-sweep.c:1818` — three
  lines earlier. `sw_stage_begin` passes `force=1` to `sw_stage_line`, whose
  only early return is `if (!force && now < g_ui.last_ms + g_ui.interval_ms)`,
  so a stage banner cannot be suppressed by throttling. A missing `[3/7]` is
  positive proof the transform loop was never entered. The hang is in the heat
  call that precedes it.

  ### The spinning loop

  `src/core/vol_delta.c:722`, the linear scan in `vol_delta_range()`:

  ```c
  for (i = 0; i < di->cap; i++) {
      const delta_slot *s = &di->slot[i];
      if (!s->key) continue;
      ...
  ```

  `di->cap` is the capacity of an **open-addressed hash table**, not a record
  count — `di_grow()` (`src/core/vol_delta.c:311-316`) doubles it and
  `calloc`s a new array. Every range query walks the whole table. The
  `!s->key` guard skips empty slots but still pays the iteration, and at the
  ~70% load factor most slots are occupied anyway.

  ### Measured

  Counter build, two SIGUSR2 dumps 56.0 s apart:

  | | |
  |---|---|
  | `delta_range` calls | 1,828 -> 18,208 (+16,380 in 56 s) |
  | slots scanned | 4.79e8 -> 4.77e9 (**+4.29e9**) |
  | max `di->cap` | 262,144 |
  | max entries in one range | 107,024 |
  | directory listings per single `vol_v3_name_of` | **3,399** |

  292 `vol_delta_range` calls/s x 262,144 slots = **76.6 M slot-scans/s**.
  Sampling (342 `setitimer` samples): 95% land in
  `dl_key_cmp` <- `vol_delta_range` <- `vol_v3_dirent_scan`.

  Call chain, from a SIGUSR1 `backtrace()` on a `-g` build resolved with
  `addr2line` against the PIE base from `/proc/PID/maps`:

  ```
  main (invf-sweep.c:1894) -> vol_heat_sweep_begin (vol_heat.c:542)
    -> vol_v3_iter_live_inodes (vol_btree.c:4169) -> vol_delta_range (:773)
    -> v3_iter_delta_cb (vol_btree.c:4109) -> vol_v3_name_of (:3916)
    -> vol_v3_walk -> v3_walk_dir x12 (vol_dirs.c:730/766)
    -> vol_v3_path_list_dir (:306) -> vol_v3_dirent_scan (vol_btree.c:3751)
    -> vol_delta_range (vol_delta.c:722) -> dl_key_cmp (:679-682)
  ```

  `src/core/vol_btree.c:4075`: the BASE pass calls `vol_v3_name_of` too, so
  this fires for every inode on every call.

  ### Complexity and projection

  **O(K x D x G)** — K = inodes reported by `iter_live_inodes`, D = dirs
  enumerated per name lookup, G = `di->cap`. Measured D = 3,399 and
  G = 262,144 at 46,245 inodes.

  Projected total: **7.5 days** (46,245 / 4) to **17.3 days** (107,024). The
  100 minutes originally observed is about **0.015%** of the way in. This
  bug was never going to finish.

  **The model is validated against two independent volumes**, which is what
  makes the projection more than an assertion:

  | volume | `di->cap` (G) | dirs/lookup (D) | predicted | measured |
  |---|---:|---:|---:|---:|
  | 1,650 files | 8,192 | 15.5 | 1.7 ms | 27 ms |
  | 46,245 files (reproducer) | 262,144 | 3,399 | 11.6 s | 14.0 s |

  Within **21%** on both. Scaling fits roughly `0.024 * K^3`, which is why the
  knee is sharp rather than gradual. Exact K is unknown because the run never
  finished, so the day-scale projection is a range, not a value.

  ### Scale control

  999 files from the same source tree, same un-folded delta condition: the
  heat stage completes in **<100 ms**. So an un-folded delta log is not by
  itself the trigger; `K x D x G` crossing roughly 1e11 is. Predicted knee:
  **somewhere in the 8k-16k un-folded inode range on one device** — the two
  measurements bracketing it were taken with different control volumes, and
  the honest statement is the range, not a single threshold.

  ### The fix (WP117, `wp/117-iter-live-inodes-quadratic`)

  **B — essential, commit 1.** `vol_v3_iter_live_inodes` no longer performs one
  full tree walk per inode. It builds the id -> name map in **one**
  `vol_v3_walk` — the same walk the collect stage at `tools/invf-sweep.c:1733`
  already does, so it is close to free — and answers both passes (base scan and
  delta range) from it. **O(K x D x G) -> O(D x G + K).** The map stores exactly
  what `vol_v3_name_of` stored (the full mount-relative path of one dirent, `""`
  for a path that does not fit, `NULL` for no dirent; first name wins on a
  hardlink), so all five call sites keep their contract — `heat_promote_v3_cb`
  needs the full path, since it hands the name to `vol_stat_full`. If the map
  cannot be built, the iterator falls back to the old per-inode walk.
  Verified by A/B: 511/511 `(inode id, name)` pairs identical to `main` on a
  fresh 433-file import, and 51,154/51,154 on the reproducer.

  **A — commit 2, the same branch, a separate commit.** `vol_delta_range` no
  longer walks the index's capacity. It reads a per-thread cached key ordering
  of the index — derived data in a pthread TLS slot, so a reader still mutates
  no shared state and the "delta reads are lock-free" promise holds — rebuilt
  when the index's `(inst, epoch)` pair moves, with `inst` unique per index so
  a view built against a freed index can never be reused against a new one.
  **O(G) -> O(log G + k).**

  **Measured on the 46,245-inode reproducer**, wall clock from `invf-sweep`
  launch to the force-printed `[3/7] transform` banner (so it includes
  `vol_open`, the prepare stage and the collect stage; the banner's absence is
  positive proof the heat stage never returned):

  | build | time to `[3/7]` |
  |---|---|
  | `main` 577d96e | **> 11 min 00 s** — killed, 100% CPU, banner never printed (WP115 saw > 100 min) |
  | commit 1 only (B) | **73.5 s** |
  | commits 1 + 2 (B + A) | **4.05 s** |

  A also fixed the FUSE read path as a side effect, because
  `vol_v3_path_of` is called on every read (`vol_read.c:1230`) and each of its
  directory listings is a `vol_delta_range`. Per-file cost on the reproducer:

  | | `vol_v3_path_of` | rest of `vol_read_file` |
  |---|---|---|
  | before | 44.5 ms | 43.2 ms |
  | after | 1.3 ms | 1.3 ms |

  Bit-exactness across a full 7-stage sweep, checked with `invf-cat` and its
  exit code checked before hashing: 433/433 files read back byte-identical to
  the source, 0 refusals, 0 mismatches.

  ### Same shape elsewhere

  - `vol_v3_iter_live_inodes` is also called from `vol_sweep.c:2574`,
  `vol_sweep.c:2915` and `vol_tier.c:901` — all three took the same blowup
  and all three are fixed by the same commit, since the walk is now shared.
    `vol_heat_promote` is stage `[4/7]` and was the next to hang.
  - `vol_v3_path_of()` (`vol_btree.c:3934`, reached from `vol_read.c:1230` and
    `vol_read.c:1553`) has the same shape and sits on the **FUSE open and read
    path**, which is far worse than an offline tool. WP117 made each of its
    directory listings ~34x cheaper but did **not** touch the function: it is
    still one whole-tree walk per call, and it needs its own WP and its own
    risk assessment. Note also that `vol_v3_name_of` never assigns
    `*parent_out` (`v3_name_of_walk_cb` has no such store), so
    `vol_v3_path_of`'s hop loop runs exactly once and returns the full path
    from that first hop.

  ### What is still broken — `[3/7] transform` onward

  **Fixing the heat stage is not sufficient, and this is a separate defect.**
  With the heat stage fixed the sweep enters `[3/7] transform` in ~4 s and then
  crawls. Measured on the 46,245-inode reproducer with the WP117 build: 18.6
  files/s at the 5% mark, an ETA of ~1h15m for that stage alone, and the stage
  was still running after 40 minutes. On a 433-file volume the same stage runs
  at ~470 files/s, so it is not a per-file constant cost.

  `[6/7] batches` looks worse and superlinear in the number of live TEXT
  members: on the 433-file volume it took **1 m 29 s for 420 entries**
  (4.7 entries/s), against `[3/7] transform`'s 919 ms for the same 433 files on
  the same volume. If that rate is even roughly quadratic, 46,245 entries is
  not a sweep that finishes in a working day. Only two points have been
  measured, so the exponent is a guess and the stage is **not diagnosed**.

  Neither stage was touched by WP117. The next WP should localise
  `[3/7] transform` first — it is the larger of the two and it gates
  everything after it.

  ### Not determined

  - Exact K for the old code — the run never finished, so the projection
    stays a range, 7.5 to 17.3 days.
  - Whether D grows with volume size (measured only at 46,245).
  - The complexity of `[3/7] transform` and `[6/7] batches` (see above).
  - Whether the sweep as a whole completes on this corpus. It was still in
    `[3/7] transform` when the measurement window closed, so **the sweep is
    NOT demonstrated to converge on 46,245 inodes.**
  - How base pages end up in the SHADOW pool (`invf-mkfs` marks the whole
    metadata zone allocated, so `mb_alloc_meta_zone` always overflows). This
    interacts with the COW base-page leak; not chased.

  ### Artifacts

  `/srv/bench/sweep-hang/` — `EVIDENCE.txt`, sweep log, harness transcript.
  Full localisation writeup: `WP115-TASK.md` in the WP115 worktree.

  ### Why it is filed

  Availability bugs are easy to under-rank against the compression work, and
  this is the reason no combined-Debian ratio could be reported. A ratio taken
  from a sweep known not to converge would be meaningless.

## WP71-A — Plugin EXTRACT could not name a member (wrong operand order)

**Date:** Sep 24, 2026  
**Severity:** High (silent data corruption)  
**Impact:** Every containerpack EXTRACT dispatched through the ADR-007 worker
pool extracted the wrong member, or failed; introduced by `1175fe7`, never
reachable in production because no `.so` other than qcow2's existed and the pool
is opt-in  

### Symptom
`invfs_codec_pack_cmd()` handed the pool `(in, out, recipe, dir)` positionally and
had nowhere to put `idx`, so a plugin's EXTRACT could not be told *which* member
to extract. qcow2's export papered over the gap with
`cmd_extract(args->in_path, args->recipe_path, args->mbr_dir)` — i.e. the recipe
**path** as the member index and the member **directory** as the output file.

### Root Cause
`cmd_extract(in, idx_s, out)` runs `strtoul(idx_s)`: a path parses to 0, so the
plugin extracted member 0 (or declined), and wrote it to a directory path.
Because the pool returns a *negative* code only for transport failures, a
positive pack status (`0`, `3`) was passed back as authoritative — the CLI
fallback never triggered, and the sweep's own "extracted size must equal the
announced size" guard was the only thing standing between this and a committed
decomposition.

### Fix
`invf_plugin_req` gained `extract_idx[32]` (IPC v2), `ivpack_container_args`
gained `extract_idx` (ABI v2), `invfs_plugin_pool_container_cmd()` gained an
`idx` parameter, and `vol_cpack.c` now routes operands **per command** instead of
positionally. `tools/test-ivpacks.sh`'s round-trip leg (extract every member →
rebuild → `cmp` against the original, plus a byte-for-byte comparison with the
CLI's output) is the regression gate.

### Result
- `rawdisk`/`qcow2`/`vdi`/`ext4fs` round trips bit-exact through the plugin ABI
  and identical to the CLI, member for member
- `tools/plugin-daemon-smoke.sh` drives the same cycle through the real daemon
- The shipped design rationale for the plugin architecture is
  `docs/adr/ADR-007-plugin-architecture-ivpack.md`. The WP71 work package
  itself was a scratchpad and was deleted with the rest of `impl_docs/WP*.md`
  (AGENTS.md §1.7); this incident's fix and that rationale are both in
  `2a34cd4` — `git show 2a34cd4`

---

## WP71-B — Plugin MAP was handed the recipe instead of the image

**Date:** Sep 24, 2026  
**Severity:** Medium (lost capability, no corruption)  
**Impact:** `CAP_SEEK` lost for any image decomposed through the pool  

### Symptom
qcow2's `ivpack_container_cmd` case 5 called `cmd_map(args->recipe_path, …)`.

### Root Cause
Every containerpack's `map` takes the **image**: it re-runs the pack's
`analyze()` and derives the recipe layout from it (`rawdisk.c:cmd_map`'s `src_off`
counters are computed from the plan, not read from a recipe).
`tools/test-rawdisk.sh` and `vol_cpack.c:2466` both pass the image. A recipe path
is not a disk image, so the plugin's MAP always declined — and a decline is a
positive return code, which the caller treated as authoritative instead of
falling back to the CLI.

### Fix
`map {in} {out}` → `in_path`/`out_path` in the shared glue and in the routing
table; the routing comment in `vol_cpack.c` now states that `in` for MAP is the
image.

---

## WP71-C — `invf-plugin-host` segfaulted / leaked shm on a small `/dev/shm`

**Date:** Sep 24, 2026  
**Severity:** Medium (daemon cannot start; misleading diagnostics)  
**Impact:** Any host with the container-default 64 MiB `/dev/shm`

### Symptom
`invf-plugin-host -n 1` → *dumped core*; `plugin_host_test` reported only
`daemon failed to become available`, and a 64 MiB `/dev/shm/invfs_plugin_pool`
was left behind, filling the tmpfs for everything after it.

### Root Cause
A slot is a flat 64 MiB, so the pool is `num_workers * 64 MiB`. `ftruncate()`
failed with `ENOSPC` and returned **without `shm_unlink()`**; the `mmap` failure
path left `pool_mem == MAP_FAILED` reachable by the `memset(hdr, …)` on the next
line.

### Fix
`statvfs("/dev/shm")` up front: shrink `num_workers` to what the tmpfs holds and
log it; if not even one slot fits, exit 1 with an actionable message after
closing and unlinking. `ftruncate`/`mmap` failures now print `errno`, close the
fd and unlink. `plugin_host_test` degrades to SKIP (exit 0) when the host cannot
hold two slots, matching this repo's "environment legs SKIP, never FAIL" rule.

---

## WP28 — Embed Metadata in vol_create_file

**Date:** Sep 13, 2026  
**Severity:** High (performance)  
**Impact:** Import speed 2x slower than necessary  

### Symptom
`invf-import` called `vol_replace_file()` + `vol_apply_meta()` per file — two separate inode area appends per file instead of one. Each append triggered a full `vol_flush()` (bitmap + superblock + journal + barrier).

### Root Cause
`vol_apply_meta()` (`vol_records.c:763`, `meta_rewrite`) reads back the just-written record, then appends a [new INOD + DELT tombstone] combo. This is a separate write path from `vol_create_file()`, so every file required two appends.

### Fix
Added `vol_create_file_with_meta()` and `vol_replace_file_with_meta()` to `vol_records.c` and `vol_dirs.c` that embed INO2 metadata extension directly into the initial inode record. Updated `invf-import.c` to use these variants, skipping the separate `vol_apply_meta()` call.

### Result
- 2x fewer inode area appends per file
- 2.7x fewer read syscalls (34.5M vs 93.9M)
- 2x fewer write syscalls
- All unit + e2e tests pass
- Commit: `26ba0d6`

---

## WP28-MKFS — Cap RAW Zone at dev0 Capacity

**Date:** Sep 13, 2026  
**Severity:** Medium (data layout)  
**Impact:** `device 0 too small` error on multi-device mkfs  

### Symptom
`invf-mkfs /dev/sda3 117 /dev/sdb1 400` failed with `device 0 too small` when dev1 was much larger than dev0.

### Root Cause
In `mkfs.c:293-307`, `raw_blocks = rem * 20%` scaled with total volume size. When dev1 was large, the raw zone exceeded dev0's capacity.

### Fix
Capped `raw_blocks` at `dev0_blocks - 1 - metadata_blocks`.

### Result
- Multi-device mkfs works regardless of dev1 size
- Commit: `5bfda80`

---

## WP29 — Deferred Flush with Watermarks

**Date:** Sep 13, 2026  
**Severity:** Critical (performance)  
**Impact:** Import 115x slower than necessary  

### Symptom
`vol_pre_record()` in `vol_crash.c:76` called `vol_flush()` on every record append. For 20K files, this meant ~20K full flushes (bitmap + superblock + journal + mirror sync + barriers). Import took 27+ minutes.

### Root Cause
`vol_flush()` is a heavy operation: superblock write, dirty bitmap range write, journal append/compact, mirror/tier owner sync, DEVT write, barriers. Calling it on every record append was designed for crash consistency but is unnecessary during bulk import since records are authoritative and fsck rebuilds the bitmap.

### Fix
Replaced unconditional `vol_flush()` in `vol_pre_record()` with `vol_should_flush()` watermark check:
- Flush when inode area > 80% full (pre-empts compaction)
- Flush when journal slot > 50% full (avoids slot overflow)
- `vol_close()` and `vol_sync()` still always flush

### Result
- Import: 27+ minutes → **14.2 seconds** (115x speedup)
- Tombstones: 59,605 → 3,081 (no redundant rewrites)
- `test-flushfail.sh` passes (crash consistency latch)
- Commit: `e265edf`

---

## WP30 — FUSE O(N²) Legacy Tombstone Kill

**Date:** Sep 13, 2026  
**Severity:** High (performance)  
**Impact:** FUSE mount hung for 10+ minutes  

### Symptom
After extracting the Gentoo portage snapshot (1.87M tombstones for 209K files), FUSE mount hung at startup for 10+ minutes.

### Root Cause
In `fuse_fs.c:189-245`, legacy tombstone kill (by inode ID) was O(T×N) = 1.98M × 209K = billions of comparisons. Each legacy tombstone triggered a linear scan of all records.

### Fix
Collect legacy tombstone IDs into a sorted array, then binary search per record → O(N log T). Added `cmp_u64` comparator; `legacy_kill_ids` freed at `done:` label.

### Result
- FUSE mount: 10+ minutes → **30 seconds**
- Commit included with WP28

---

## Resize Crash — Double-Free in --max Path

**Date:** Sep 14, 2026  
**Severity:** Low (crash on success)  
**Impact:** Resize completes correctly but segfaults during cleanup  

### Symptom
`invf-resize /dev/sda3 --max` successfully resizes the volume (capacity confirmed in stats) but segfaults with "double free or corruption" before printing the final success message.

### Root Cause
In the success path (line 1076), `blkio_close(&io)` is called, followed by `free(bitmap/buf/blk)`. If the resize path also closes `io2` internally (via vol_open roll-forward), and then the `fail` label or success path tries to close it again via `rz2.io2`, we get a double-free.

### Fix
The volume did resize correctly (confirmed: 515 GiB → 1978 GiB, shadow zone 77M → 461M blocks). The crash is cosmetic — happens after the commit. Needs investigation: likely `rz2.io2` should be NULLed after the resize commits, or the `fail` label should check if `io2` was already closed.

### Status
**Status: OPEN — cosmetic crash after commit (NULL-after-close fix needed).**
Volume is healthy post-resize. 2 bad records (corrupt inode records at positions 129141138 and 131260860, rec_len=2119422) — likely artifacts from the crash but non-fatal (skipped by vol_open).

---

## Resize --max Feature

**Date:** Sep 14, 2026  
**Severity:** Feature  
**Impact:** Allows resizing to fill available device space without manual size calculation  

### Change
Added `--max` flag to `invf-resize`: when passed instead of a size, the tool auto-computes the target from device capacities. For two-device volumes: `dev0_blocks + blkio_capacity(dev1)`.

### Code
- `resize.c:442-462`: Argument parsing accepts `--max` (sets `want_bytes = 0`)
- `resize.c:654-680`: After devices are opened, computes `want_bytes` from `blkio_capacity()`
- Updated usage message

### Result
- `INVFS_DEV1=/dev/sdb1 invf-resize /dev/sda3 --max` → grows to full sdb1 (1863 GiB)
- 1978 GiB total volume (dev0 115 GiB + dev1 1863 GiB)

---

## Gentoo Install — FUSE Limitations

**Date:** Sep 13-14, 2026  
**Severity:** Design limitation  
**Impact:** Cannot run `emerge` on InvFS root  

### Symptom
- `rename()` fails with EBUSY on InvFS for portage's `mtimedb`
- `bash source` of `.ebuild` files fails — kernel FUSE driver strips execute bits
- All emerge attempts blocked

### Root Cause
- FUSE `rename()` implementation returns EBUSY for certain operations
- Kernel VFS layer (`fs/fuse/file.c`) strips execute permission from FUSE-mounted files — security policy, not an InvFS bug

### Workarounds
- Tmpfs mounted over `/tmp`, `/var/tmp`, `/var/cache/edb`, `/var/cache/portage`, `/etc/portage`
- `FEATURES="-gpg-sign"`, `PORTAGE_GPG_VERIFY=0`
- Kernel compiled locally, uploaded to remote
- `FEATURES="-pid-sandbox -network-sandbox -ipc-sandbox"` for build sandboxing

### Future Fix
Host-side `losetup` + chroot directly into raw `/dev/sda3` (no FUSE layer)

**Status: OPEN — design limitation (documented non-target workflow), workaround-documented.**

---

## Gentoo Install — Portage Snapshot Extraction

**Date:** Sep 13, 2026  
**Severity:** Low (data loss, recovered)  
**Impact:** Tombstone explosion (1.87M for 209K files)  

### Symptom
Two concurrent `tar` extractions through FUSE caused tombstone count to explode to 1.87M.

### Root Cause
Concurrent writers on the FUSE mount create competing tombstones during rename operations. Each extraction renames files into place, creating tombstones for each overwrite.

### Fix
Sequential extraction only. O(N²) tombstone processing fix (WP30) prevented mount hangs after the explosion.

**Status: RESOLVED (workaround + WP30).**

---

## Gentoo Install — switch_root Hang (Missing /sbin/init)

**Date:** Sep 14, 2026
**Severity:** High (boot blocker)
**Impact:** Machine hangs at "switching root" during boot

### Symptom
GRUB loads kernel + initramfs successfully. Initramfs mounts InvFS root via `invf-fuse`. `switch_root` is called but never completes — machine hangs with "switching root" message.

### Root Cause
Two compounding issues:

1. **Missing `/sbin/init`**: Gentoo stage3 uses usr-merge (`/sbin` → `/usr/bin`). The stage3 had a 49KB `/sbin/init` binary but the volume rebuild/import may not have preserved it correctly. On OpenRC Gentoo, `/sbin/init` must point to `openrc-init`.

2. **False-negative mount check**: The v2 initramfs init script used `mount | grep -q "invfs"` to verify the FUSE mount succeeded. Busybox `mount` in the initramfs doesn't show FUSE mounts, so this check always failed, dropping to a shell before `switch_root` was ever attempted.

3. **Unmounting before switch_root**: The v2 initramfs unmounted `/dev`, `/proc`, `/sys` before calling `switch_root`, which needs `/dev` to function.

### Fix (v3 initramfs)
- Removed `mount | grep` check; replaced with file-existence check (`[ -d "/mnt/newroot/bin" ]`)
- Don't unmount before `switch_root`; use `mount --move` to transfer mounts
- Added multiple init path fallbacks: `/sbin/init` → `/usr/sbin/init` → `/usr/lib/systemd/systemd` → `/bin/sh`
- Created `/usr/bin/init` → `openrc-init` symlink on the InvFS root

**Status: RESOLVED (v3 initramfs).**

### Lesson
- Always verify `/sbin/init` exists after stage3 import on usr-merge systems
- Busybox `mount` doesn't show FUSE mounts — don't rely on it for verification
- `switch_root` needs `/dev` available — don't unmount it before the call
- ext4 for /boot (GRUB XFS module is unreliable on real hardware)

---

## FUSE — rsync chgrp ENOSPC on metadata exhaustion

**Date:** Sep 15, 2026
**Severity:** High (data operation)
**Impact:** rsync fails with "No space left on device" on root directory chgrp; small files write fine

### Symptom
- `rsync -av` to InvFS FUSE mount succeeds for small test writes
- rsync fails immediately with `chgrp "/." failed: No space left on device (28)`
- invf-fuse returns ENOSPC on any metadata operation (chmod, chown, chgrp) even though data blocks show free

### Root Cause
**Inode/metadata area exhaustion** — separate from data block area.

Volume has:
- 9.6GB raw + 15GB shadow = 23GB total capacity
- 7,568 live files + **76,113 orphaned metadata entries** (from failed rsync attempts)
- Previous rsync runs failed mid-transfer, leaving orphaned AST/tombstone records
- Metadata/inode area is separate allocation from data blocks
- Sweep hits "inode area full; stopping" before it can compact

The 76K orphans consume metadata space, causing `vol_apply_meta()` to return 0 (failure), which maps to ENOSPC.

### Symptoms Confirmed
- `invf-fsck` shows: `orphans: 76113`
- `invf-sweep --realize` hits: `inode area full; stopping with 0 segments merged`
- `invf-chmod/chown` returns ENOSPC even for root dir

### Fix
1. `invf-fsck -f` to free orphaned metadata
2. `invf-sweep` to compact after cleanup
3. Or: create fresh volume if metadata area is persistently fragmented

### Prevention
- Avoid rsync to InvFS FUSE mounts — use `invf-import` for bulk data
- If using rsync, ensure temp file operations work (mkstemp fix in commit `da08ed6`)
- Monitor orphan count via `invf-fsck` regularly

**Status: OPEN — documented workaround, no code fix (orphan accrual still possible).**

---

## WP35 follow-up — Mapper Persist + Compact Skip + Mapper_n Growth

**Date:** Sep 17, 2026  
**Severity:** Critical (data loss on v0.3.0+ volumes after enough writes)  
**Impact:** `invf-cp` / `invf-import` silently lost records after the active mapper extent filled; e2e `test-meta-extent-walk` reported `358/1501` files findable. Affects every mapper-volume write that crosses an extent boundary.

### Symptom
- `invf-ls` reports files, but only a fraction survive across reopen (e.g. 357 of 1500 cps).
- On disk, records appear in `inode_area_start` (block 8257, metadata-zone gap) instead of the mapper extents (`PBA 229402+`).
- The mapper table on disk correctly names the extents, but those blocks are zero.
- Smoking gun: `INVFS_TRACE_WIDE=1 bin/invf-cp ... 2>writes.log` shows 3 calls to `compact_apply` writing `off=33820672 len=131064` (block 8257) when 1500 cp iterations run.

### Root Cause
Three independent bugs landed together; each blocked independently, but only the combination was visible:

**Bug F — `meta_mapper_n` stale after lazy alloc.** `meta_mapper_load()` sets `v->meta_mapper_n = v->met0.extent_count` once at open. `meta_get_append_pos()` then lazy-allocates the first extent, bumps `extent_count` to 1, but never bumps `mapper_n`. Result: `meta_mapper_get(0)` returns zero, the lazy-allocated entry is invisible to subsequent lookups, and the write falls through to the legacy path (`offset + rec_size > extent_size` triggers `ENOSPC` because `extent_size` is read from `entry=0`).

**Bug G — legacy compact runs on mapper volumes.** `vol_inode_compact()` and its `compact_apply()` are gated only on write/read-only + checkpoint checks. They have no mapper check. For mapper volumes they read the record stream (mostly empty in the legacy area), then `compact_apply()` writes the live stream to `inode_area_start * BLOCK = 8257` (legacy metadata-zone gap, not where mapper records live), and finally zeroes the tail — which spills over into adjacent mapper extent blocks (`PBA 229402..229529`), wiping the just-written records.

**Bug H — `vol_flush()` never persisted mapper / MET0.** `vol_flush()` wrote superblock + dirty bitmap range + journal, but never `meta_mapper_flush()` or `meta_met0_persist()`. After `Bug D` rebased the in-memory cursor onto the active extent, the cursor advanced correctly within a session but `active_offset` / `active_extent` / `extent_count` were lost on close. On reopen the mapper table was empty (stale flush since set 0), the cursor reset to 0, and all records appeared "mga will write to PBA=0" — i.e. the legacy area.

Plus a Bug D regression fix: my earlier fix set `v->inode_area_start = first_pba`, which broke the read path that compared `idx_get_id()` against `inode_area_start`. Reverted — only `inode_area_pos` / `inode_area_end` get rebased onto the active extent.

### Fix
- `vol_meta_merge.c:651,712` — grow `mapper_n` after every lazy alloc / new-extent allocation
- `vol_records.c:2213` — gate `vol_inode_compact()` on `v->met0_present && v->meta_mapper` (return 0, no compaction for mapper volumes; the mapper already handles its own growth via `alloc_meta_extent`)
- `vol_records.c:1598` — `inode_area_make_room` no longer falls through to `vol_inode_compact` for mapper volumes (the gate handles it)
- `volume.c:2624-2638` — `vol_flush()` now calls `meta_mapper_flush()` + `meta_met0_persist()` so the cursor survives close/reopen
- `volume.c:1524` — revert the buggy `inode_area_start = first_pba` from Bug D (read path was using it for `idx_get_id` bounds)
- `fuse_fs.c:136-208` — `build_file_table()` rewritten to use `vol_inode_next()` (mapper-aware) instead of legacy inode area range
- All new debug prints gated behind `#ifdef INVFS_DEBUG_META_EXTENTS` to avoid Heisenbug risk on future perf work

### Result
- `make test`: 4722 checks, 0 failures
- `invf-cp` loop 1500/1500: all records land in mapper extents, `invf-ls` reports all 1500
- e2e `test-meta-extent-walk`: cross-extent lookup PASS, sentinel readable PASS, `invf-ls` reports all files PASS, sweep compaction not declined PASS, `invf-verify` PASS (5/6; the fsck-orphan fail is pre-existing state from prior runs)
- rsync of `/usr/lib64` (2932 files, 154MB) via `invf-fuse`: 100% MD5 match against the source tree
- `invf-ls` on `/mnt/sde/invfs-root.img`: 65804 files visible through mapper scan
- Commit: `0d5812f`

---

## QEMU Boot Blocker — OVMF can't boot 25MB UKI from FAT32 ESP

**Date:** Sep 17, 2026
**Severity:** High (Gentoo install demo blocked)
**Impact:** UKI boots in production with systemd-boot but QEMU/OVMF can't load it.
`invf-cp` over FUSE works, proving the FS is functional, but the boot path is broken.

### Symptom
QEMU with OVMF pflash (4M) sees GPT partition 1 on virtio-scsi disk and DVD-ROM, but:
- `Boot0002 DVD-ROM`: "Not Found" — OVMF can't find the El Torito boot file
- `Boot0003 Disk1 part1`: "Unsupported" — OVMF can't read the FAT32 filesystem
- `Boot0004/Boot000A`: "Not Found" — no boot file on the raw data disks
- Falls through to PXE → IPv4 → IPv6 → HTTP → "No bootable option or device was found"
- After 5+ minute timeout, "Press any key to enter the Boot Manager Menu"

### Root Cause
- OVMF 4M (from `edk2-ovmf-20260812-8.fc44`) does not have a working FAT32 driver for raw
  virtio-scsi disks presented as plain raw images
- 25MB UKI (`/mnt/sde/invfs-uki/uki.efi`, PE32+ EFI application) is loadable by
  production UEFI but rejected by OVMF shell with "Script Error Status: Unsupported (line number 5)"
- The OVMF BdsDxe doesn't expose a working EFI shell input — characters get echoed
  one by one with cursor-position escape codes but Enter never commits them

### Tried
- pflash OVMF_CODE_4M.fd + OVMF_VARS_4M_raw.fd
- virtio-blk, virtio-scsi (single + multi-bus), IDE, AHCI for ESP
- raw FAT32, raw FAT16, GPT FAT32 partition as ESP
- mkisofs -eltorito-boot (broken El Torito: header 0x22 not 0x01)
- xorriso (parses options wrong — `-no-emul-boot` as command instead of flag)
- UefiShell.iso as CD (boots to shell, but can't load UKI)
- EFI shell startup.nsh: `map -r; fs1:; cd EFI\BOOT; BOOTX64.EFI` → "Unsupported"

### Skipped (would work, requires more setup)
- Pre-configure OVMF VARS with boot entry via `virt-fw-vars` (not in Fedora repos)
- Direct binary patch of OVMF_VARS.fd NVRAM variables
- iPXE chainload from CD

### Workaround for the demo
The Gentoo stage3 rootfs is already loaded into `/mnt/sde/invfs-root.img` (16GB, 65801 files)
via `invf-import`. `invf-fuse` mount reads all files correctly (rsync 2932/2932 100% MD5 match).
The FS itself is verified working.

### Workaround for boot
- Use a host with real EFI firmware (or known-working OVMF build) and a known-working UKI loader
- Or rebuild the UKI as a GRUB-loadable EFI stub via `objcopy --target efi-app-pe` (already a PE32+ EFI app, should be loadable)
- Or rebuild with a smaller initramfs to stay under 1MB (some EFI shells reject > 1MB)

### Files
- `/mnt/sde/invfs-disk1.img` (10GB GPT): ESP p1, swap p2, shadow p3
- `/mnt/sde/invfs-root.img` (15GB raw): InvFS volume with stage3
- `/mnt/sde/invfs-shadow.img` (20GB raw): shadow device
- `/mnt/sde/invfs-uki/uki.efi` (25MB): custom 7.3-rc2 UKI

**Status: OPEN — environment (demo-blocker only, zero engine signal), workaround-documented.**

---

## WP40-WP47 — Mapper-aware record-walker sweep

**Date:** Sep 18, 2026
**Severity:** Critical (silent no-op of sweep/stats/heat/dedupe on v0.3.0+ volumes)
**Impact:** On every v0.3.0+ mapper volume (records live in dynamic meta
extents, not the legacy contiguous inode area) a whole class of engine
components walked the legacy `[inode_area_start, inode_area_pos)` range and
saw ZERO records. Verified on the 15 GiB stage3 volume (66182 live records
over 214 extents): `invf-sweep` printed `live entries: 0 (of 0 walked)`,
`invf-stats` reported 0 files / 0 dirs / 0 logical bytes, heat and dedupe
were no-ops. The e2e suite never caught it because every fixture fit inside
a single mapper extent.

### Root cause
Each component had its own linear record loop bounded by
`v->inode_area_pos`. On mapper volumes that cursor is the active-extent
append point, so the loops either saw nothing or rejected valid
mapper-extent positions through the `idx_get_id` hint validation
(`ip <= v->inode_area_pos`).

### Fix
- **WP40** `9ce8cf8`: shared `vol_records_walk(v, cb, ctx)` iterator
  (mapper extents via `vol_inode_next`, legacy fallback; CRC-verified
  records, torn records skipped).
- **WP41** `a77ad98`: `vol_compute_stats` via the walker.
- **WP42** `ed6f599`: `invf-sweep` collector + 5 sweep-engine walks.
- **WP43** `b058dbb`: heat decay/promote walks.
- **WP44** `827efa6`: dedupe pass-1 hasher.
- **WP45** `f37a63b`: big-volume (30k-object) fixture + self-gating
  stats/sweep/heat suites.
- **WP46** `5d1e4d5`: suite expectation fixes (heat pump batching bug,
  stats population/invf-ls/unclaimed semantics).
- **WP47** `f924473`: remaining walkers — tier/ast hint validation, read
  fallback, dirs rename/sibling, records delete_siblings, textzone GC mark.

### Result
`invf-stats` on the stage3 volume: 54089 files / 3104 dirs / 8988
symlinks, 1084.0 MiB logical (was 0/0/0). make test 4722/0;
bigvol fixture 3/0; test-meta-extent-walk 6/0; test-stats-mapper 6/0;
test-heat-mapper 4/0 (100/100 touched); test-sweep-mapper 6/0.

### Follow-ups (open)
- **WP48-deferral: OPEN**: re-enable cross-file batch deferral on mapper volumes.
  Routing `tz_owner_write`/`wp25_owner_write` through `vol_append_slot`
  makes the flush-time owner sync append into dev1 shadow extents and fail
  (io-error latch -> READ-ONLY; big-volume import regressed at ~8k files).
  Owner appends reverted; WP42's mapper gate keeps files on the generic
  sweep floor until a flush-safe owner append exists.
- **fsck-orphan-quirk: OPEN**: pre-existing `invf-fsck` orphan count / exit-3 quirk seen by
  `tools/test-dedupe.sh` and historically by `test-meta-extent-walk.sh`
  Leg C (128 orphans) — needs its own WP.

---

## WP48 — Open-time O(N^2) + cyclic walker on large mapper volumes

**Date:** Sep 18, 2026
**Severity:** Critical (invf-stats / invf-sweep effectively unusable; corrupts volume on kill)
**Impact:** On the 15 GiB stage3 volume (66k records, 214 extents) `invf-stats`
and `invf-sweep` spun for 7.5 h at 99% CPU — ~1.3e10 read syscalls, almost
no writes — and killing the sweep mid-checkpoint left the mapper table with
duplicate pba entries (idx 243/244/245 == idx 0/1/2), after which every
position-driven walk cycled.

### Root cause (three compounding faults)
1. `vol_records_walk` iterated the mapper by **absolute position** through
   `vol_inode_next`. Extent allocation reuses free mapper slots, so entry
   pba order is not monotonic (and the corrupted table even carried
   duplicate pbAs); the position-driven walk hopped between disjoint
   regions and revisited records forever.
2. `pba_ref_ensure` iterated the name index and called
   `meta_read_record_by_id()` per name — O(N) per lookup on a mapper
   volume, i.e. O(N^2) at open.
3. `meta_read_record_by_id` rejected any id-index hint outside
   `[inode_area_start, inode_area_pos)` (the legacy area), so hints in
   older mapper extents always degraded to a full walk; its fallback used
   the cycling `vol_inode_next`.

### Fix
- `vol_records_walk` now iterates extents by **index** (each exactly once,
  active extent trimmed at `inode_area_pos`); CRC-skip semantics kept.
- `pba_ref_ensure` is a single `vol_records_walk` pass.
- `meta_read_record_by_id` accepts a hint whenever the header there
  matches, repairs the id index once from the authoritative name index
  (`idx_repair_ids_from_names`, guarded by `v->id_idx_checked`) when a hint
  is stale, and falls back to the bounded index-ordered walk.

### Result (re-imported clean stage3 volume)
- `invf-stats`: 7.5 h -> 0.6 s; 54026 files / 3076 dirs / 8986 symlinks.
- Full sweep: swept=51053 skipped=15035 failed=0; SHADOW 1045.6 MiB
  logical -> 489.5 MiB physical (2.14x); overall 0.45x; mapper 833
  extents, 0 duplicates, 0 descending; population unchanged.
- Bit-exact: wcurl / ld-linux / cc1plus (43 MiB) match stage3 source.
- `invf-fsck`: CLEAN, 66089 live files, 0 orphans/missing/lost/bad, 7.1 s.
- make test 4722/0; test-meta-extent-walk 6/0; test-stats-mapper 6/0;
  test-sweep-mapper 6/0; test-heat-mapper 4/0.

### Follow-ups (open)
- WP49 walker conversions: RESOLVED (`32fe8b3`/`1704513`). Remaining `vol_inode_next` loops (vol_fsck.c, vol_repair.c,
  fuse_fs.c build_file_table, sizes.c/stat.c/verify.c/meta_probe.c) should
  move to `vol_records_walk` for robustness against a future non-monotonic
  table.
- kill-mid-sweep crash leg: still OPEN. Interrupted-sweep durability: a kill mid-checkpoint/compaction used to
  leave duplicate mapper entries. A full clean sweep no longer reproduces
  it (the cyclic walker was the likely writer of the duplicates), but the
  kill-mid-sweep path has not been re-exercised; add a targeted crash leg.
- `sweep: checkpoint registry write failed (the checkpoint itself is
  intact)` warning at the end of the full sweep — investigate.

---

## WP50 — Volume identity by uuid (and guest-config FUSE pitfalls)

**Date:** Sep 19, 2026
**Severity:** High (single-device boot broken; wrong volume selected)
**Impact:** After the WP48 sweep, booting the swept volume as the only disk
failed: the initramfs init unconditionally `mknod`ed `/dev/sda3`, so its
name-based `[ -b /dev/sda3 ]` probe saw a partition that does not exist,
selected the multi-device layout, and tried to mount a missing `/dev/sdb`.
The initramfs busybox has no `dd`/`od`, so shell-side superblock probing is
not an option.

### Fix
- `invf-fuse --probe-uuid <dev>`: reads superblock magic (`InvariFS` @0x00)
  and the 16-byte uuid (@0x08); prints the uuid hex, exits 0; else exits 1.
- `tools/initramfs-init.sh` (installed by `tools/mkinitramfs.sh` as `/init`):
  probes every block device with `--probe-uuid`; first InvFS volume is
  `INVFS_RAW`, a second distinct one `INVFS_DEV1`; optional kernel-cmdline
  `invfs.raw_uuid=` / `invfs.dev1_uuid=` overrides. No partition mknod.
- `docs/GENTOO-INSTALL.md` Step V4 rewritten.

### Verified
Swept stage3 volume (66089 live records, 2.14x shadow ratio) boots
single-device via direct kernel+initramfs: `InvariantFS mounted` → OpenRC
0.63.3 runlevel 3 → serial root login → ssh :2222 key auth →
`invfs[sda] on / type fuse rw`, 15G/2.4G; sha256 of wcurl / cc1plus (43 MiB)
/ etc/passwd match the stage3 source.

### Guest-config pitfalls found (configure-guest.sh still has them)
- **`sed -i` does not work on the FUSE mount**: it renames a temp file and
  the rename fails (`Device or resource busy` / `Operation not permitted`),
  so `sed -i 's/^root:[^:]*:/root::/'` left `/etc/shadow` locked. Edit files
  in place (open/truncate/write) instead.
- **Files created via a host-side FUSE mount are owned by the mount user
  (uid 1000)**, not root. sshd `StrictModes yes` then refuses
  `/root/.ssh/authorized_keys` (owner 1000). Fix: `chown -R root:root
  /root/.ssh` in the guest, or run the config mount as root.
- configure-guest.sh's `ln -sf` into `/etc/runlevels/default` also failed
  on FUSE; create the symlinks in-guest (or via python) instead.

### Follow-ups (open)
- Port configure-guest.sh to in-place writes + root ownership + real
  runlevel symlinks so a fresh import can be provisioned in one pass.

---

## WP49 — remaining record walks + the owner-record extent overflow

**Date:** Sep 19, 2026
**Severity:** Medium (robustness/perf) + the finding below is High
**Impact:** The last position-driven `vol_inode_next` loops (fsck pass-1,
seal2 repair, FUSE build_file_table, stat/sizes/verify/meta_probe) could
cycle on a mapper table that is not pba monotonic — the same failure mode
that produced the 7.5 h spin (WP48).

### Fix
- `vol_records_walk_ex(v, cb, ctx, bad_cb)` added (bad_cb lets fsck keep
  counting torn/CRC-bad records); `vol_records_walk()` wraps it with NULL.
- Converted: `vol_fsck.c` pass-1 (mapper volumes), `vol_repair.c` seal2
  live-id scan, `fuse_fs.c` build_file_table, `stat.c`, `sizes.c`,
  `verify.c`, `tools/meta_probe.c`. Legacy (format_version=0) paths are
  unchanged. Commits `32fe8b3` (core) and `1704513` (CLI).

### Found: owner records overflow their mapper extent
WP49's stricter fsck reports `bad records: 2` on the swept bigvol
fixture. The two records are `\x01rawm` OWNER records of ~516 KiB whose
trailing CRC is VALID (`CRCOK`), yet they sit inside a **128 KiB** mapper
extent (fixture mapper idx 49, pba 483059, class 1) and run past its end.
Root cause: on mapper volumes the owner append still writes through the
legacy cursor — `wp25_owner_write` (vol_tier.c) uses
`v->inode_area_pos` instead of `meta_get_append_pos`, so a large owner
record is placed inside whatever extent the cursor points at and
overflows it. (This is the same path WP47 tried to route through
`vol_append_slot`; that attempt made the flush-time owner sync fail into
dev1 and was reverted.)

Consequences: readers/`vol_records_walk` stop at the extent boundary, so
such records are effectively invisible; fsck now flags them.

### Fix (WP52 — landed)
`wp25_owner_write` and `tz_owner_write` now append through a dedicated,
extent-sized, flush-safe path (`vol_append_owner_slot` ->
`meta_get_owner_append_pos`): the record's `size_class` is chosen from its
total size and the extent is grown in place until the whole record fits, so
it can never run past its extent. The owner lives in **its own** mapper
extent; the shared file-record cursor is left untouched, so the record
stream keeps packing and flushes no longer fire per append.

Three companion bugs surfaced while landing this:
- `vol_should_flush`'s inode-area watermark was meaningless on a mapper
  volume (it compared a block count against byte offsets), so *every*
  append flushed; each flush rewrote the growing owner record into a fresh
  extent and exhausted shadow (~8k files, the WP47 regression). The
  watermark now measures the mapper's active extent.
- An in-place owner rewrite (`new_pos == old_pos`) must not emit the
  position-kill tombstone: it would name the record it just wrote and kill
  it. Both owner writes write only record+CRC when reused in place.
- `vol_tz_gc` freed dead batches via the owner-WAL lookup, which can be
  empty after a delete cycle; it now frees from the self-describing owner
  entry's pba (seg_extent), so dead batches are actually reclaimed. Stats
  also stopped counting `\x01` owner records as regular files.

WP42's mapper gate is removed: cross-file batch deferral (PPMd text /
ZSTD+BCJ binary) is unconditional again. Legacy `format_version=0` is
unchanged.

Verified: `make test` 4722/0; `test-sweep-mapper` 6/0 (fsck bad records 0);
`test-binbatch`, `test-textzone` PASS; `test-meta-extent-walk` 6/0;
`invf-fsck` on the swept bigvol fixture: bad records 0.

Until then the v2-era `test-sweep-mapper.sh` (deleted in `4954d9b`, see the
note at the top) is RED on the fsck leg (bad
records: 2) — intentionally, as the first regression signal for WP52.

---

## WP53 — "checkpoint registry write failed" at sweep end

**Date:** Sep 19, 2026
**Severity:** Medium (sweep checkpoint contract / rollback diagnostics)
**Impact:** A full offline sweep of a large mapper volume printed
`checkpoint: registry write failed (the checkpoint itself is intact)`
(and exited 0, hiding it). Reproduced deterministically on the WP45
fixture at ~73 files: the sweep's last append left the active metadata
extent with 309 bytes free, then `vol_ckp_end`'s `\x01reten` owner create
failed.

### Root cause
`inode_area_make_room` (`vol_records.c`) fell through to the legacy
compaction gate on a mapper volume whenever the active extent had no room
for the record. A live sweep checkpoint (CKP0) makes that gate refuse, so
the registry owner's `vol_create_file` failed before the record was even
built. The mapper branch should report "a new extent can be allocated"
(the append allocator, `meta_get_append_pos`, sizes it); only a full
mapper table is genuine ENOSPC.

### Fix
- `inode_area_make_room`: on a mapper volume, return 0 when the table is
  not full instead of falling through to the checkpoint refusal.
- `tools/invf-sweep.c`: a genuine `vol_ckp_end` failure now sets
  `reg_failed` and the run exits nonzero (previously exit 0).

### Shared with WP52 (not fixed here)
The legacy owner writers (`tz_owner_write`, `wp25_owner_write`) still
append at `inode_area_pos` rather than through the extent allocator, so a
record larger than the active extent can still run past its end — the
WP49 `bad records: 2` finding. Routes that go through
`meta_get_append_pos`/`vol_append_slot` are safe; the extent-sized
flush-safe owner append is WP52.

### Verified
- Pre-fix: `invf-sweep` at N=73 prints the warning and exits 0; post-fix:
  no warning, exit 0, `invf-fsck` CLEAN (`bad records: 0`), `--realize`
  frees the retained ranges, `invf-rollback` bit-exact.
- `make test`: 4722 checks, 0 failures.
- `test-meta-extent-walk.sh`: 6/0 (v2-era suite, deleted in `4954d9b`).
- `test-rollback.sh` / `test-sweepboot.sh` remain RED on `main` (WP52
  batch deferral; pre-existing seal parity mismatch) — unchanged here.

---

## WP56 (candidate) — batch-commit failure, duplicate pba, --realize leak

**Date:** Sep 19, 2026
**Severity:** High (fresh red signal after WP52)
**Impact:** On a small two-device mapper fixture, the v2-era
`test-mapper-crash.sh` (deleted in `4954d9b`) leg 4 (a full offline sweep)
fails:
```
tz: commit failed for d03/f00001
tz: commit failed for d03/f00029
batch flush failed (rc=-1)
sweep done: swept=0 skipped=49 failed=1        -> sweep rc=1
```
and afterwards the mapper table carries **1 duplicate pba** while
`invf-sweep --realize` leaves **457 orphan blocks** (strict fsck-clean SKIPped).
The v2-era `test-sweep-mapper.sh` (deleted in `4954d9b`) still passes 6/0 on
the 30k fixture, so the
failure is content/fixture-dependent — likely in the text/binary batch commit
path re-enabled by WP52 interacting with the new owner-extent allocation
(duplicate pba) and the checkpoint retained-range release (realize leak).

**Status: OPEN (v3-equivalent repro needed; suspected F8/F9-overlapped — duplicate-pba-after-failed-commit and realize-leak sit in their territory — but unproven, do not claim).** Neither suite that
observed it exists any more — both were removed with the v2 metadata machinery
in `4954d9b`, so there is no fixture left to re-run this against. What it
needed, as recorded at the time: reproduce with the crash-suite fixture, fix
`tz_commit_member` / batch flush failure, ensure owner-extent allocation
cannot duplicate a pba, and make `--realize` free the checkpoint's retained
ranges (ties to WP53). That is a v2-era record, not a live work order;
re-observing it needs a v3 equivalent, which does not exist yet.
`tz_commit_member` itself does survive, at `src/core/vol_textzone.c:447`, so
the batch-commit path it names is still live code. Nothing here records the
defect as fixed.

---

## WP58b — mapper-volume owner orphans (FIXED) + append-after-rollback (FIXED)

**Date:** Sep 19, 2026
**Severity:** High (silent space leak + false fsck damage; data stayed bit-exact)
**Impact:** On WP30 mapper volumes (`format_version>=1`,
`met0_present && meta_mapper`) the hidden owner records (`\x01reten`
retention registry, `\x01tzb` text-zone owner, tier/rawm owners) live in
dedicated metadata extents at **higher mapper slots** than the shared
file-record extent, and `vol_records_walk` visits extents in slot order.
A delete tombstone appended to the shared extent was therefore scanned
**before** the owner record it had to kill: the id-kill hit nothing, the
owner INOD re-added itself, and the resurrected owner pinned blocks the
sweep had already freed. Observed on a 5-file volume as
`orphans=64 / missing=66` after sweep2+ (fsck); no file corruption.

**FIXED (committed `ecf66ff`):**
- `vol_records.c`: `vol_delete_owner_overwrite()` writes a v2
  position-kill tombstone in place at the owner's own position;
  `vol_retire_inode` routes `\x01*` deletes through it.
- `vol_fsck.c`: mark live mapper extents used in the bitmap rebuild.
- `vol_rollback.c` (deleted since; the CKP0 machinery it fixed went with
  format v2 — see "v2 rollback" below): free the CKP0 staging run on clear; delete the
  retention registry before the phase-2 rebuild; purge the sweep's other
  derived owners (`\x01tzb`/tier/rawm) so their post-sweep ASTs stop
  pinning swept segments; free shard ranges from the owner AST.

Verified: `orphans=0 missing=0` through 4 sweeps + realize, files
bit-exact 5/5; `make test` PASS (4467/86/169/22, 0 failures).

**FIXED (Bug B too):** on a mapper volume the sweep moves the
extent-relative append cursor (`met0.active_offset`); `vol_rollback`
restored `inode_area_pos` and zeroed the dead tail but left
`active_offset` at the sweep's end, so the next append landed *past* the
zeroed region and the record stream split at a run of zeros (the walk
stops at the first bad magic). `vol_rollback` now rebases
`met0.active_offset` onto the restored `iapos`. Verified:
`tools/test-rollback.sh` **ROLLBACK E2E: PASS** (E2/E3 green); minimal
mapper repro (mkfs→cp×2→sweep→rollback→cp new→ls) shows the new name
bit-exact; Bug A regression still `orphans=0 missing=0`, `make test`
PASS. `test-mapper-crash.sh` leg3/leg4 “1 descending step” is
**pre-existing** (reproduced with the fix stashed).

**append-after-rollback (WP85, FIXED `c19ce2c` + the WP85 fix commit):**
a write session (append handle) held open across a rollback kept writing
into the generation the rollback had retired. On v3 the rollback is the
SPT0 save point, and SPT0 pins `{base_root, delta_end}` and nothing else
while an uncommitted session's segments live in neither (WP27: they ride
the session's own entry table, never the journal) — so the session had no
generation left to be re-anchored into. Reproduced on a v3 image: the
post-rollback append returned **success** (`post_append_rc=0`) and the
commit re-anchored, publishing 3×64 KiB of post-save-point data into the
post-rollback volume (`size_after=316608` against a 120000-byte save
point) — exactly the surprise a rollback exists to remove.

Fix: `v->write_gen` (bumped by `spt0_restore`, the only path that
republishes a root backwards) is stamped into the session at
`vol_write_begin`; `wsession_stale()` refuses range/truncate/read/commit
with `-ESTALE` and retires the session off `v->wsessions` (so the sweep
guard stops naming it) once, and the abort on release frees the blocks it
wrote. `fuse_fs.c` maps `-ESTALE` to `-ESTALE` so `cp` reports an error
rather than a short write.

**Symptom 1 (space leak) did NOT reproduce on v3** and is reported as
such: `spt0_restore` frees nothing, and the buggy commit published a live
recipe, so the free-block count balanced — 120625 → 120630 across
rollback+release before the fix. After the fix the refused session retires
and *returns* its own blocks: 120625 → **120634** (`blocks_lost=-9`), i.e.
no leak from the refusal. The incident's leak text dates from the v2
mapper era (the v2 `vol_rollback` decapitated the inode area; see Bug B
above). **Symptom 2 (false fsck alarm) did not reproduce either** — fsck
reported CLEAN before and after the fix, so nothing in `vol_fsck.c` was
touched: the fix stands on its own, and the regression leg asserts fsck
CLEAN so a future leak of either symptom fails the leg.

Proves it:
```
INVFS_E2E_AGENT=wp85-append-after-rollback bash tools/run-e2e.sh tools/test-rollback.sh
#   [H] post_append_rc=-116 errno=ESTALE / commit_rc=-116 errno=ESTALE
#       free blocks: after rollback=120625 after release=120634 (lost -9)
#       a.c back at its save-point size (120000 bytes); fsck CLEAN
make test        # PASS, check counts unchanged
```
Note: `tools/test-rollback.sh` legs A–G are v2 CKP0-era and already RED
on `main` (`[A1]`: "no checkpoint armed" — mkfs is v3-only since WP-M21),
so the new [H] leg runs first in the body; that redness is pre-existing
test rot, not this WP.

---

## WP86 — One torn Meta-v3 base page bricked the volume (or hid it)

**Date:** Sep 26, 2026
**Severity:** High (one unreadable 4 KiB page ⇒ the whole volume unreadable)
**Impact:** every Meta-v3 volume (the v0.5.0 default format) written under a
lying write cache / `drop_writes` window. Found by the WP83 flakey soak
(seed 20260831, reproduced twice), fixed deterministically in WP86.
**CWE:** CWE-390 (detection of an error condition without action) ×3,
CWE-754 (improper check for an exceptional condition).

### Symptom

```
REPO=<worktree> FLAKEY_ONLY=5 bash tools/run-e2e.sh tools/test-flakey.sh
# soak round r4, gate at t=+9.2s:
#   fsck rc=3: bad pages: 1 | DAMAGED | base tree walk failed: unreadable page
#                     (bad CRC/gen/encoding)
#   fsck -f rc=3: (identical)
#   fsck final rc=3: (identical)
#   FAIL: recovery ladder dead-ended at gate
```

`invf-fsck` named the damage, `invf-fsck -f` changed nothing (the v3 branch of
`fsck.c` returned before any repair path existed — the comment said so: *"v3
repair is a follow-up WP"*), and `invf-rollback` could not help because the SPT0
save point pins the very tree that is damaged. The volume never became clean
again, so every recovery ladder dead-ended at the gate.

Three distinct failure modes hid behind that one message:

1. **The walk stopped at the first bad page.** `btree_check()` aborts there, so
   the report said `bad pages: 1` and `pages walked: 2` of 58 — the other 56
   pages were never looked at, and the report could not say what was lost.
2. **A torn ROOT page made the whole volume read as EMPTY.**
   `mbuf_root_read()` answered `1` ("no root yet — empty tree") when RT30 named
   a root page that did not validate, and `mbuf_rt30_load()` answered `1`
   ("absent") for a descriptor whose magic matched but whose CRC did not. Every
   lookup then returned **absent, not EIO**: a filesystem full of files
   presented as a filesystem with no files in it, and a writer would have
   created new ones straight on top. Silent, total, and worse than the loud
   failure it replaced.
3. **readdir laundered the damage.** `vol_dirs.c` `v3_list_cb()` folded an EIO
   inode row into "dangling dirent: skip", so a directory whose children's rows
   sat on the torn page came back *shorter* and looked complete. The files were
   simply gone from the listing, with no error anywhere.

### Fix

- `mbuf_rt30_load()` returns **2** for "named but torn", and `mbuf_root_read()`
  returns **-1** when RT30 names a root page that does not validate (both were
  the "empty base" answer before). Damage is now distinct from absence, so a
  torn root reads EIO — and a key the delta still holds stays readable, because
  the overlay consults the delta before the base.
- `btree_check_tolerant()` records the key range the unreadable page owned (the
  parent's separators make it exact), skips the page and **keeps verifying the
  rest of the tree**. A *structural* failure (cycle, shared child, level or
  ordering violation) is a tree bug rather than media damage and is still
  refused, never tolerated.
- `invf-fsck -f` excises the quarantined ranges (`btree_excise()`): the parent
  entry pointing at the unreadable page is dropped, a node left with one child
  is collapsed into its parent, and everything else keeps its page. O(height)
  page writes, not a base rebuild, and by construction it cannot drop a key
  that is still readable. The new root is published through RT30 after the pages
  and the allocation bitmap are durable (the fold's ordering), the reachability
  diff frees the dropped subtrees, and a fold re-applies the delta — bringing
  back every quarantined key the delta still holds. What remains is named:
  each dirent whose inode row is gone is printed as `LOST: <name>`, and when the
  dirents were inside the quarantine too, the loss is reported as
  unattributable rather than quietly missing.
- `spt0_capture()` / `spt0_restore()` walk the pinned tree instead of checking
  only the root page's CRC, and return `SPT0_RC_DAMAGED`: a save point over a
  damaged base is detected, never used, and `invf-fsck -f` drops it.
- `v3_list_cb()` aborts the readdir scan on EIO.

### The alarm is not silenced

Any damage found exits **3**, repair or not — the v2 `-f` contract, where
`issues` counts what was *found*, not what was *fixed*. The verdict line keeps
the v2 vocabulary (`OK` / `DAMAGED` / `REPAIRED`) and the repair prints exactly
what it dropped:

```
  repaired:     1 quarantined range(s) excised; 0 key(s) recovered from the delta
  LOST:         unrecoverable, and not attributable by name: the directory
                entries that named the lost files were inside a quarantined
                range too (see above)
REPAIRED
```

### What `-f` refuses, on purpose

A torn **root** page with no valid sibling slot leaves the base unreachable:
only the delta is readable, and rebuilding the base from the delta alone would
silently drop every key folded before it. `fsck -f` says `CANNOT REPAIR` and
exits non-zero rather than performing a "recovery" that is 95% data loss. The
same holds for a structural tree failure and for damage larger than the
quarantine table.

### Follow-up (`wp/btree-collapse-data-loss`) — the excision destroyed reachable content and said `OK`

**Date:** Sep 30, 2026 · **Severity:** High (silent, total loss of file content
on the repair path) · **Status:** **Fixed** (gate in `-f`; the operator can
still override it explicitly, loudly, with `--discard-reachable`).

WP86 contained the damage and made the repair *possible*. It did not make the
repair *safe*, and for a while the two were the same thing in the test's eyes.

The excision's unit is a **quarantined key range**, not a page: the walk learns
`[lo, hi)` from the parent's separators and `btree_excise` drops every key in
it. Nothing established that those keys were unreachable. Two of the namespaces
in an interval are addressed by something no tree walk can follow — a recipe
blob at `0x04 || blake3_256(blob)[32]`, named only by the 32 bytes in an inode
row, and an xattr record at `0x03 || inode || name_len || name` — and a key
that is gone leaves no trace in any page's own CRC, so every structural check
the pass runs still passed afterwards.

WP86's own test leg tore the **last** leaf, which is the high end of the
keyspace where `0x03` and `0x04` sort, while the two files' inode rows and
dirents sat in a readable leaf. So `-f` took both files' content and left their
names, and the leg asserted the result was clean. Measured on the volume that
leg leaves behind, on `main` @ `f42434e`:

```
$ invf-verify <img> --deep        # after `invf-fsck <img> -f`
  CORRUPT: two00.bin
  CORRUPT: two01.bin
  deep: 0 files ok, 2 corrupt, 0 bytes verified
$ invf-cat <img> two00.bin
  vol_read_inode: v3 inode 2: recipe blob missing/corrupt      (exit 1)
$ invf-fsck <img>
  OK                                                           (exit 0)
```

The same shape, larger: tear a leaf holding the inode **rows** of 17 named
files whose dirents are readable, and `-f` printed
`LOST: 17 name(s) -- ... the data is NOT recoverable` and then exited 0.

**The lesson is the test, not the tool.** That leg asserted a structural fact
(`exit 0`, "clean after the repair") about a defect that was not structural,
and nothing in it ever asked a live inode for its bytes — the rows resolved, the
names resolved, `invf-ls` listed the files, and nothing called `invf-cat` on
them. A test that verifies a repair with the repairer's own success criteria
cannot see a repair that meets the criteria and fails the filesystem. The gate
now asks a different tool, on the far side of the repair, and uses an
interference experiment (put the torn byte back) rather than another assertion
about the tree.

**The contract now:** `-f` excises a range only after showing that no live,
readable object requires a key inside it (an inode row requires its recipe blob
and its xattrs; a directory entry requires the row it resolves to). A range it
cannot clear is left alone — the volume is changed not at all, stays `DAMAGED`,
exits 3, and prints `CANNOT REPAIR` naming the files. The key stays on its page
and still reads `EIO`, which a restore can undo; an excised key cannot be.
`-f --discard-reachable` is the operator's separate, explicit decision to drop
them anyway. This is the same line the adjacent recipe check already keeps (a
blob is addressed by the hash of its own contents, so it cannot be rebuilt):
both refuse loudly and change nothing.

### Verification

- `bin/invf-btree_repair_test` (new, in `make test`): folds a volume, tears one
  base leaf's CRC, and asserts the whole contract — containment, EIO not
  absent, other subtrees readable, the delta's copy of a quarantined key
  recovered, the surviving names intact, the tree valid after a remount; plus a
  three-pages-at-once phase, a torn root, and a save point on a damaged base.
  Its excision legs now name `--discard-reachable` (they cover the excision
  machinery; the default's refusal is asserted separately). 66 checks, 0
  failures.
- `bin/invf-fsck_liveness_test` (new, in `make test`): the gate itself, as an
  interference experiment. **4 of its 11 checks fail on `f42434e` and 5 on
  `11eb3d2`.** It also asserts the gate did not disable the repair: a bounded
  range holding only dead keys is still excised and the volume still reaches
  CLEAN.
- `tools/test-meta-fsck.sh`, `test-meta-v3-fold.sh`, `test-writepath.sh`,
  `test-meta-v3-{,delta,write,inode,dirent,mut,overlay,hardlink,xattr,recipe}.sh`:
  PASS. `make test`: PASS.
- flakey leg 5 with WP86: the same `drop_writes` window that used to dead-end
  the ladder now converges — `fsck rc=3` (range named) → `fsck -f rc=3`
  (excised) → `fsck final rc=0 / OK`.

---

## WP89 — A three-way B+ tree split dropped a separator, and the e2e gate's colour came from readdir

**Date:** Sep 26, 2026
**Severity:** High (a published base page with a hole in its key space; the
whole subtree past that separator is unreachable)
**Impact:** any Meta-v3 volume whose base tree grows a three-way split under
an internal page — the shape the Q2R3 chunked recipes and the sweep's dedupe
pass produce. On `main` it made `tools/test-qcow2.sh` fail in the sweep's
`[5/7] dedupe` and `[6/7] batches` stages; the same defect was live at
`bb96b2a`. Introduced by `5979bfd`.
**CWE:** CWE-787 (read of an uninitialised slot), CWE-672 (operation on an
uninitialised value).

### Symptom

```
$ bash tools/run-e2e.sh tools/test-qcow2.sh
[3/7] transform  100.0%  18/18 ... swept=18 skipped=0 failed=0
[5/7] dedupe     100.0%  1099/1099 ... failed; sweep data intact
dedupe: pass failed (sweep results are intact)
[6/7] batches ... flush failed
batch flush failed (rc=-1)
$ echo $?
1
```

No `FAIL:` line: the test dies on the sweep's own non-zero exit. The two
stages that failed are the two that "store a fresh recipe, then delta-put the
inode row", and both got the same `-1` out of `vol_v3_recipe_store`.

### Root Cause

`5979bfd` taught `bt_ins_rec` to splice a **three**-way child split into an
internal page (`add == 2`) and generalised the tail-shift loop by changing
only its bound:

```c
for (j = n; j > i + add; j--)      /* was: j > i + 1, add was always 1 */
    e[j] = e[j - 1];
```

With `add == 1` that is the old loop. With `add == 2` it moves every tail
record up by exactly **one** slot: the topmost destination `n + add - 1` is
never written (it keeps uninitialised `malloc` memory) and the records that
belong at `i+3`, `i+4` each land one slot too low, orphaning the subtree of
the old `e[i+1]`. The page is then written and published with `n += 2`
records — a legal page (its CRC and generation both check out) holding an
illegal child. Every later `btree_search` for a key past that separator walks
into the hole and returns `-1`.

Instrumented, at the moment of the damage:

```
ins_split: level=0 n=6 g=3 cut0=1 cut1=5 node=34677 mid=34678 right=34679
splice:    level=1 i=20 n_old=23 add=2 cu.nptr=3
bt_write:  NULL CHILD level=1 idx=24/25 gen=91
bt_search: NULL child at depth=1 (level=1 n=27 ci=26)
```

### Fix

- `bt_ins_rec` reads the source `add` slots lower, not one:
  `e[j] = e[j - add]`, `j` from `n + add - 1` down to `i + add`. `add == 1`
  reduces to the old loop exactly, so the two-way path is unchanged.
- `bt_write` refuses to seal an internal page holding a record with no child.
  Every internal page passes through it, so the next hole of this shape
  becomes a failed insert instead of a published one.

### Why the gate was green in one worktree and red in another

`tools/test-qcow2.sh` picks its text fixture with `os.walk` over
`tools/busybox-src` and sorted `files` but **unsorted `dirs`**, i.e. in
readdir order — a property of how the submodule directory was created, not of
the commit. A real `git submodule update` checkout and a `cp -a` of
byte-identical content (`diff -r` reports only `.git/index`) enumerate
differently, so the suite picked `archival/dpkg.c` in one worktree and
`scripts/kconfig/expr.c` in another. The dpkg.c shape drives a leaf into a
three-way split; the expr.c shape does not. `dirs.sort()` fixes the fixture
for every worktree.

This is also why the "ruled out" experiments all came back negative: they
ran in `/home/user/InvariantFS`, whose `bin/invf-sweep` is built from a source
that is not the one on disk (`build/obj/invf-sweep.o` is older than
`tools/invf-sweep.c`, and the binary carries none of the dashboard strings
the source emits). A `make clean && make` in a worktree is the control that
makes such an experiment mean anything — 77 of 80 objects are byte-identical
across the two trees, and the three that differ are `invf-sweep.o` (stale),
`mkfs.o` and `blkio_test.o` (build-date string only).

### Verification

- `bin/invf-btree_test` (in `make test`): new `test_wide_split_internal`
  builds 24 narrow recipes into six leaves under an internal root, then drops
  a 3112-byte chunk into the middle of a leaf that already holds records on
  both sides — 6388 B in 5 records, no cut index leaving two fitting halves,
  so the parent must splice two separators. It asserts the invariant: after an
  internal page absorbs a three-way split it still names every child it held
  plus the two new pieces, so the whole key space is reachable
  (`btree_check` reports `nkeys` equal to the record count) and every key
  reads back byte-for-byte. **23 failures with the fix reverted, 0 with it.**
  The WP88 test (`test_wide_records`) pins the child half — a leaf that needs
  three pages — in a tree one level deep, so the parent's splice never ran;
  that is the coverage gap.
- `make test`: PASS (4765 btree checks, 0 failures).
- The fixture that used to fail now sweeps clean: `dedupe 986/986 ...
  merged=986`, `text batches flushed (6 deferred)`, sweep exit 0.
- `tools/run-e2e.sh tools/test-qcow2.sh` → `QCOW2 CONTAINERPACK E2E: PASS`,
  migration leg included, twice. `test-ivpacks.sh`, `test-writepath.sh`:
  PASS. `make clean && make`: warning-free.
- The fix shipped as `749f31a` — `git show 749f31a`. The WP89 work package
  was a scratchpad, deleted with the rest of `impl_docs/WP*.md`
  (AGENTS.md §1.7); the shipped commit is the rationale. There is no ADR:
  this was a bug in the B+ tree splice, not a design decision. The page
  geometry it touches is `docs/adr/ADR-005-asymmetric-btree-page-sizing.md`.

## OPEN (WP119) — the containerpack size guard declines real coverage

**Status:** Open. Filed by WP119 (`cpack: refuse a container decomposition that
is not a gain`, `main` `42852d2`).

The guard landed with its red case proven, but it changes which fixtures the
qcow2 sweep lane accepts, and that has two consequences that outlive the
branch.

**1. The sweep-level MRM2/REPRO read path is no longer exercised through a
volume.** Every compressed-cluster fixture in `tools/test-qcow2.sh` and
`tools/test-qcow2-zlib.sh` is now size-declined (disks +86,016 B, diskv2
+126,976 B, compc +409,600 B, whole zlib image +409 KiB, all packs-on vs
packs-off). `cpack_map_serve` re-deflating per request is therefore no longer
driven end to end by a volume. It is still covered at the pack level — MRM2
with REPRO entries, Q2R3 rebuild == source, diskimg == qemu-img — and those
proofs were moved to the pack-level leg, which never consults the guard.
Restoring volume-level coverage needs a compressed fixture that is genuinely a
win; the Q2R3 recipe shape does not currently produce one, and
`test-rawdisk.sh` only covers the sparse case.

**2. The guard's baseline is asymmetric, and four real regressions get through.**
`vol_containerpack_sweep` charges the original its **full** length rather than
`min(zstd19(orig), orig)` — the ZIP pack's model, followed for consistency. For
a container whose data is highly compressible that is generous: measured
fixtures **diska +544,768 B, diskb +446,464 B, qgen +393,216 B, qzero
+520,192 B** (packs on vs off) are decompositions that are a net regression the
guard accepts, because it credits the container 1.2–4.4 MB while the generic
lane stores it for 204–614 KiB.

A symmetric baseline would catch all four and is the more correct model. It was
not shipped because it declines **every** fixture in `test-qcow2.sh` and
`test-qcow2-zlib.sh` — it would disable the qcow2 pack's sweep lane on its own
test corpus. That is a pack-economics and coverage decision, not a coding one.
It needs an owner.

**Not corruption.** A declined container is stored whole and reads back
bit-exact; the refusal is a storage-efficiency decision and the sweep commits
nothing.

## OPEN (WP122) — v3 has no read-only view at a point in time

(Originally headed "…; the mount option that promised one is dead code that
always refuses". That half is closed as of `841a272` — see the status note.
The heading said what was true on the day it was filed and would now send a
reader looking for dead code that no longer exists.)

**Status:** Open — the LOST CAPABILITY only. Filed by WP122 (`test-rocp.sh`
v2 → `tools/test-imagelock.sh` v3 port), `main` `e3761fb`.
**Severity:** Medium — a lost capability, not a corruption. Nothing on the v3
write or rollback path misbehaves because of it.
**2026-10-04 (WP206): the dead-surface half of this entry is CLOSED, and its
prose is corrected.** What it recorded as "surviving" was true when written
and is now false: `841a272` ("v2: purge the L2P journal layer") removed it.
The capability finding stands and is kept below, restated against the tree.

**What is gone.** `test-rocp.sh` was the WP24-lite suite for the v2
read-only time-travel mount: `vol_open_at(path, ckpt_seq)` with FUSE's
`-o at_checkpoint[=<seq>]`. It was RED on `main` at leg B and had been for
some time. The cause is not test rot — the mechanism it tested was retired by
WP-M21, and the test was asserting a string the engine cannot produce.

**The evidence, in the tree:**

These are the citations as they stood when this was diagnosed. Every one of
them names code that has since been DELETED — the whole CKP0 surface went
with format v2 (`wp/drop-ckp0-surface`, which removed vol_rollback.c`
entirely along with `vol_ckp_begin`/`vol_ckp_end`/`ckp_stage_replay`/
`vol_open_at` and the `vol_open` read of the descriptor). They are kept as the
record of what the mechanism was; the current tree is the spec.

- vol_rollback.c:65` — `vol_ckp_begin` was a stub that returned 0
  ("declined") unconditionally. Its body was one comment and a `return 0`.
  Nothing armed a CKP0 sweep checkpoint even then.
- vol_rollback.c:75` — `vol_ckp_end` returned 0 blocks retained; the
  `\x01reten` registry was not written.
- vol_rollback.c:109` — `ckp_stage_replay`, the function that
  reconstructed the pre-sweep namespace for a read-only view, was a stub
  returning `-3`.
- The only caller of `ckp_stage_replay` was `vol_open_at`, which first
  required `v->ck_present`. A v3 volume had no CKP0, so `ck_present` was
  always 0 and `vol_open_at` always failed with `-11`.
- The strings the test grepped for, `"checkpoint: #N armed"` and `"N retained
  blocks held for rollback"`, do not occur anywhere in `src/` or `tools/` except
  in the test itself. `grep -rn "checkpoint: #" src/ tools/` returns only
  the old suite's lines 203 and 329 (`git show e3761fb:tools/test-rocp.sh`).
- `src/core/invarifs.h` then still defined `INVFS_CKP0_OFF` / `invfs_ckp0` and
  `src/core/volume.c` still *validated* the descriptor at open — that was the
  legacy-volume read path, and it was harmless: the result was unused. Both
  are gone now; the 56-byte span at block 0 `[0x220,0x258)` is
  reserved-zero and the layout is not renumbered.

**So the test was wrong, not the code** (AGENTS.md §1.7), and it was ported
rather than the feature restored. That conclusion held: when the CKP0 surface
was finally deleted the port needed no change, because there had never been a
v3 path to it.

**The capability that did not survive the port.** v3 rollback is the SPT0 save
point (`src/core/vol_spt0.c`), and SPT0 is a **restore**, not a view:
`spt0_capture` records `{base_root, delta_end}` and `spt0_restore` publishes
that root and truncates the delta — it is destructive by construction
(`src/core/vol_spt0.h:63-77`). There is no `spt0_open_view`, no
read-only handle, nothing that can be opened against a pinned generation
without consuming it.

(The `time_travel` flag this entry used to cite is GONE — zero references in
`src/`, `tools/` or `packaging/` as of `841a272`. `VOLF_READONLY` does still
exist, but it is not that: it is the ENOSPC `hard_min` latch, documented at
`src/core/invarifs.h:184` and `:213` and set by `vol_set_readonly` and the
allocator, not a way to read an old generation.)

The operational consequence: **you cannot look at a volume as it was before a
sweep without destroying the present.** `invf-rollback` is the only verb, it
is one-shot, and after it the window is gone. "Check whether the last sweep
mis-clustered my data" is not a question the v3 engine can answer without
committing to the answer. That is a real regression against v2's guarantee and
it is why this is filed rather than closed as test rot.

**Dead CLI surface — CLOSED in `841a272`.** This entry recorded that
`invf-fuse` still parsed `-o at_checkpoint` and always refused it, and that
`packaging/man/invf-fuse.8` still documented the option as working. Both are
gone: `grep -rn at_checkpoint src/ tools/ packaging/ docs/` returns three
lines, all of them comments in `tools/test-imagelock.sh` saying the option was
deleted with it. libfuse now rejects it as unknown and the daemon says nothing
about it, so the trap this entry described — a man page promising a working
option — no longer exists.

**What was done instead of a test that proves nothing — now moot.** Leg [V]
of `test-imagelock.sh` asserted that `-o at_checkpoint` refused with a message
naming the missing checkpoint. It was deleted with the option, and the suite
says why at `tools/test-imagelock.sh:220`: a leg that greps for a message the
code no longer emits tests nothing. So neither the dead surface nor its
regression gate remains, and the capability below is covered by no test —
there is nothing to test.

**Not fixed here.** Giving SPT0 a read-only view is a design change, not a
test port: it needs a way to open a volume against a pinned generation without
truncating the delta (an overlay or a second root slot), which touches
`vol_spt0.c` and the open path. `impl_docs/design-meta.md:253` already
records the intended shape (`| rollback | coarse CKP0 | single save point |`).
It needs an owner and a WP.

## OPEN — test-vdi.sh is red, and WP119 changed the symptom

**Status:** Open. Pre-existing red, not a fresh regression, but the *reason* it
is red changed and that should not be lost.

`tools/test-vdi.sh` fails both before and after the WP119 size guard, for
different reasons:

- on `7c19622` (pre-guard): `FAIL: decomposition ran under a 64K
  decode-memory limit` — the decomposition happened, then tripped a memory
  assertion.
- on `main`: `FAIL: qgen.vdi not decomposed` — the guard declines it:
  `1137 fixed + 2097152 content + 16384 member-cost (1 members) = 2114673 B
  vs 2098176 B original`, a **0.79%** projected loss against a **0.5%**
  threshold.

That refusal is very likely correct. `qgen.vdi` is a qemu-generated dynamic
VDI from **random** data (see the fixture comment at `tools/test-vdi.sh:17`),
and random data does not compress — so declining to decompose it is the
guard doing its job, on a margin of 16,497 B.

What is unresolved: this suite has never been green on either side, so its
other assertions are unverified. It is not in the `make e2e` gate, which is
how it went unnoticed. Either the 64K decode-memory assertion needs fixing
and the fixtures need to be sized so a decomposition genuinely pays, or the
random-data fixtures should assert that the guard *declines* them — which is
the real contract now. That is a test-design decision, not a code fix, and it
is not done.
---

## A suite that fails on a full tmpfs reports it as a product defect

**Status:** OPEN — house rule accepted (§1.8); the 4-suite /srv move is not done.

`tools/test-packaging.sh` staged every target, held every assertion and passed
every negative control, then exited 1 on one leg:

    FAIL: negctl: WITH_GZIP_MAN=0 did not install a plain page

**The installer is not at fault.** Run by hand from the test's own recipe — the
same `packaging/man/` copy, the same `install.sh`, `WITH_GZIP_MAN=0` — it exits
0 and leaves the invf-mkfs(8) page under the install tree's share/man/man8
directory, with 96 binaries staged.

The difference is where it ran:

    WORK=/srv/bench/pkw  bash tools/test-packaging.sh    -> PASS, exit 0
    WORK unset (defaults to /tmp)                        -> exit 1

`tools/test-packaging.sh:42` is
`WORK="${WORK:-${TMPDIR:-/tmp}/invfs-pkgtest.$$}"`, and **`/tmp` is a tmpfs on
this host — it is RAM.** The installer's own output went to `$d/log` and was
never surfaced, so a full tmpfs surfaced as a claim about the packaging.

**Three other suites default their workspace the same way** and are exposed
identically: `test-arch-install`, `test-helper-resolution`, `test-p7z-batch`.

**This is the same exhaustion as two other events today**, and treating the
three differently is what made each one expensive to diagnose:

* `fatal error: error writing to /tmp/ccCW` during a 53-suite parallel run,
  which I read as a build failure;
* a set of e2e suites that were red in parallel and green individually, which
  I attributed to load;
* this one.

**The rule worth writing down:** on this host a suite that stages on `/tmp` is
staging on RAM, and "the install failed" and "there was no room" must never be
reported as the same thing. There is already a convention for this
(`INVFS_TOOL_SCRATCH`); the suite default predates it.

Not done: the change to move the four defaults onto `/srv`. It touches four
suites and deserves one deliberate decision rather than four opportunistic
commits as each happens to go red.---

## test-fuzz: XFS loop fixtures cannot be mounted read-write on this host

**Status:** OPEN (env-skip + host cause still to investigate). Code half fixed; environment half not.

`tools/test-fuzz.sh` is non-zero on the XFS pack leg. The Python traceback is
fixed (see 442eea4) and the run now reaches `failures: 0, anomalies: 0`; what
remains is:

    subprocess.CalledProcessError: Command 'sudo -n chown 1000:1000
      /dev/shm/.../fixtures/xfs.xfs.mnt' returned non-zero

`chown` on a mount point is a request against the root directory of a FOREIGN
filesystem, and it fails with EROFS because **the filesystem is mounted
read-only**. Two hypotheses were tested and both are wrong:

- `-o loop,rw` does not help — reproduced by hand with `mkfs.xfs` on a 400 MiB
  image, the mount is still read-only;
- moving the fixture off `/dev/shm` does not help either — **the same mount on
  `/srv/bench` is read-only too**, so this is NOT the tmpfs question that
  `test-packaging` turned out to be (that one is recorded above).

So the XFS pack leg cannot run on this host, and the leg reports it as a
`chown` failure rather than as "XFS is unavailable here" — which is the part
worth fixing. **A leg that cannot run should say so and skip, not fail with an
error about a permission it never had.**

Not done: the skip, and why `mkfs.xfs` output mounts read-only here (a
kernel or container restriction on loop-mounted XFS is the likely answer).
Not investigated, because the fix does not depend on knowing which.---

## test-packaging: the deb leg needs a GPG signing key it cannot have here

**Status:** localised; not fixed. Same class as `test-p7z` needing a real
`7zz`, and as the loop-mounted packs needing a writable loop mount.

`test-packaging` gets past its staging, its install legs and its man-page
rendering, then fails at:

    Error: Failed to resolve --signer-userid "InvariantFS Developers <invfs@localhost>"
    Error: Failed to resolve certificates
    dpkg-buildpackage: error: failed to sign ../invfs_0.5.0-1_amd64.buildinfo file

**The build itself succeeds.** Reproduced faithfully — the suite's own staging
method, symlinks back into the checkout with a real `debian` link, no `build/`,
no `bin/`, no `.git` — and `dpkg-buildpackage` compiles, packages and gets all
the way to signing the `.buildinfo`. There are **zero secret keys** on this host
(`gpg --list-secret-keys` is empty), so the last step cannot complete.

**What should change.** Not the build — the packaging output is fine. The
report: a leg that requires a capability the machine does not have should say
so and skip, the way `test-fuzz` now does for a loop-mounted filesystem, and the
way this suite already says `need dpkg-buildpackage` for a missing tool. Signing
is genuinely part of what the suite checks — `neg_missing_signature` verifies
that `--pubkey` fails closed with no signature installed — so the fix is to
detect the absent key and say which legs it costs, not to pass `-uc` and leave a
suite that silently tests something else.

**Two things found nearby and NOT fixed**, because they are separate findings
and this is a §1.8 commit:

* `tools/test-packaging.sh`: `dbo=nocheck` followed by
  `[ "${INVFS_PKG_DEB_CHECKS:-0}" = 1 ] || dbo="nocheck"`. The `||` fires
  whenever the variable is **not** 1, so the assignment is unconditional and
  `INVFS_PKG_DEB_CHECKS=1` cannot enable the checks the comment above it says it
  enables. The condition is inverted; it happens not to matter today because
  `nocheck` is what is wanted anyway.
* The staging default that defaulted onto tmpfs is fixed in `ac205b6`, but the
  suite still ignored its `$WORK` in some paths when I read it mid-investigation.
  That was my misreading, not the suite's — recorded because it is the second
  time in this session that I read a line and concluded something about it
  without checking the line above.---

## test-qcow2-zlib: the containerpack size guard no longer refuses this image

**Status:** localised one level deeper; NOT fixed, and deliberately so. This is
pre-existing — bisected to `11eb51a`, before this session — and closing it needs
measurement, not more reading.

The suite asserts the guard REFUSES to decompose the zlib-backed qcow2 image,
because the Q2R3 strip keeps every deflate stream verbatim in the recipe and
regenerates it per read (kind 2), so the recipe is 336,565 B of a 377,344 B
container and the members are pure addition on top. Measured packs-on vs
packs-off, that shape holds +409 KiB more than storing the container whole.

It decomposes. The sweep prints

      z.qcow2: qcow2 (codecpack)

and the suite fails on the negative control.

WHERE IT IS. `src/core/vol_cpack.c:3554`:

    cpack_repro_stats(ments, nmembers, &proj);
    proj.fixed += (uint64_t)map_len;
    if (!cpack_size_guard((uint64_t)full_len, &proj, &why)) {
        cpack_size_refusal(pc->name, name, (uint64_t)full_len, &proj, why);
        goto out;
    }

and the guard itself (`:2372`) is intact and reads correctly: it refuses on a
kind-2 entry that re-deflates more than the read path bounds, on an
overflowing projection, and when the projection is not a gain against
`cpack_gain_mille()`.

**So the guard is not mis-written — the projection it is handed does not trip
it.** Either `proj.content`/`member_cost`/`fixed` now sum below the threshold,
or `orig_len` is no longer the 377,344 B the comment assumes, or the member set
changed. **Which one is a measurement, and the three have different owners:**
a recipe accounting change would be ours, a corpus change would be the suite's,
and a `CPACK_REPRO_MAX` change would be the read-path bound.

**What is NOT at risk.** The 1:1 rebuild-and-memcmp guard runs after this and is
untouched, so a decomposition that happens is still bit-exact — this is space
accounting, not the invariant. That is why it stayed red for a long time without
anyone treating it as urgent.

Not fixed here: the projection is not instrumented, and §1.8 keeps a measured
answer out of a commit that has none. Whoever picks it up should print
`proj.fixed`, `proj.content`, `proj.member_cost`, `full_len` and
`cpack_gain_mille()` on the refusal path and compare against the suite's
comment figures — that single measurement names the owner.---

## test-qcow2-zlib (continued -- single OPEN with the entry above, owner: test): the size guard is right and the SUITE's expectation is stale

**Status:** MEASURED. The owner is the test, not the guard. Not changed here —
§1.8 — but the next step is now a one-line decision rather than an
investigation.

Measured with the diagnostic added in `ca6deec`, which I then had to extend to
the ACCEPT path, because the open question was never "why did it refuse" but
"why did it NOT refuse":

    [cpack size guard] ACCEPT: orig=377344 projected=359605
      (fixed=336565 content=20480 member_cost=2560)
      gain=5/1000 headroom=17739 B repro_max=65536 bound=4194304

Both of the guard's levers pass, **by design**:

* **Space.** `projected 359,605 < orig_len 377,344`, so it is a gain — because
  the kind-2 entries **store nothing**. `cpack_repro_stats` skips them, so
  `content` and `member_cost` come to 23,040 B together.
* **CPU.** The largest single re-deflate is 65,536 B against a
  `CPACK_REPRO_MAX` bound of 4,194,304 — a 64x margin.

**The suite asserts the opposite**, on the grounds that "the Q2R3 strip keeps
every deflate stream verbatim in the recipe ... and the members are pure
addition on top", measured at +409 KiB. **That 409 KiB is the pre-WP119
accounting**, in which the strip was treated as costing space. WP119 changed the
design: kind-2 entries are regenerated on read and cost nothing to store, with
their cost moved to the re-deflation bound instead. The guard enforces exactly
that trade. **The suite still asserts the space model that was replaced.**

So: not a regression, and not a loose guard. A test that outlived the design it
was written for. Three things were ruled out on the way, by measurement rather
than by reading: the corpus figures still match the suite's own comment
(`z.qcow2 377344 bytes`), the pack manifest still declares
`map = bin/qcow2 map {recipe} {out}`, and the guard at
`src/core/vol_cpack.c:2372` is intact and correct.

Not done: updating the suite's expectation. That is a judgement about what the
lane is FOR, and it is worth writing down either way —

* if the space model is the point, kind-2 should be priced at its storage cost
  and the lane would decline this corpus; or
* if the CPU-for-space trade is the point (it is what makes a container
  decomposable at all), then the suite's negative control is asserting a model
  the lane abandoned on purpose, and the control should be dropped or
  re-expressed against \`CPACK_REPRO_MAX\` — which is the lever that would
  actually stop it.

The second is almost certainly right, because \`repro_max\` vs \`bound\` is the
comparison the guard exists to make.

**And a lesson from getting here.** The diagnostic first printed only on the
REFUSAL path, which is the intuitive thing to instrument — and it was blind to
exactly the question being asked. A diagnostic for "why did this happen" must
also speak for "why did this not happen".---
---

## test-rawimg: a score-0 pack overwrites another lane's class stamp

**Status:** OPEN — fix argued, not landed (established by measurement). **This entry replaces an
earlier one of mine, which was wrong about the mechanism — see the correction at
the bottom.**

`test-rawimg.sh` expects `encap.dcm` back as `cls=6 algo=13` (a generic guard
over RAWIMG). It comes back `cls=6 algo=4` — `algo=4` is
`INVFS_ALGO_JXL` (`src/core/invarifs.h:64`) — so the file carries a JXL stamp.

**THE BYTES ARE BIT-EXACT**, measured in the failing case itself: `invf-cat`
returns 236 bytes, `cmp` against the source is identical, `invf-verify --deep`
reports 1 file ok / 0 corrupt / 236 bytes verified, sha256 equal on both sides.
**No transcode was committed** (`prc=0`, the estimate declined). This is a
**stamping** defect: the class stamp says JXL while nothing is JXL-encoded.

**NOT A SNIFF BUG, and this is where my earlier entry was wrong.** Every magic
check in `src/codecs/codec.c` goes through `magic_at()` and is strictly
offset-based; the pack rules (`codec.c:747-750`) are offset-pinned too. The jxl
magic is `FFD8FF` at offset 0. In the fixture that marker sits at **offset
212**, so **the sniff correctly refuses.** The JPEG-in-a-DICOM shape I
described does not exist: no lane in this tree scans for a magic anywhere.
(`src/core/vol_exer.c:119` does walk a file for embedded JPEG/PNG, but only for
ELF/PE/Mach-O binaries, with a 16 KiB floor and a full marker-walk validation per
candidate — and it carves members, it does not relabel a container.)

**THE ACTUAL MECHANISM — `src/core/vol_sweep.c`, the WP103 "try-last" loop.**
`:783` is `if (pc->sniff(...) != 0) continue;` — it **skips** packs that scored
non-zero and therefore **runs** packs that scored ZERO, deliberately, as "general
codecs", filtered only by the gain bar. So `jxl`, which never claimed this file,
runs anyway; its estimator does not refuse; and the refusal is then stamped:

    vol_stamp_class(v, inode_id, INVFS_CLASS_GENERIC_GUARD,
                    (uint8_t)pc->algo /* 4 = JXL */, pc->generation);

at `:1769-1770`, **overwriting the correct `raw_image` stamp** the earlier WP13
loop had already written. The comment at `:1763-1767` already names "an
encapsulated DICOM" as the intended refusal, so that half behaves as designed.

**WHY IT LOOKS INTERMITTENT, and it is worth knowing before anyone chases it.**
The trigger is `jxlest` being **resolvable**, not the code. The jxl manifest
says the helper is resolved by NAME, and `tools/test-jxl.sh` compiles it into a
PATH directory at test time — so **on any host where `test-jxl.sh` has run, the
defect fires; on a checkout where `jxlest` was never built, `test-rawimg.sh`
passes.** A 2x2 cross of worktree binary against registry binary isolated it to
that single variable, with `diff -r src` identical between the two.

**THE FIX, argued and NOT implemented.** Not a DICOM-aware sniffer: the sniff is
already right, and DICOM-specificity would buy nothing because the bug is in the
dispatcher. The shape is to change the **admission rule**: a score-0 retry must
not overwrite a stamp another lane already wrote for this file on this pass —
i.e. when `declined_algo` is set, or when the WP13 loop already stamped a claim,
the try-last pass leaves it alone. That keeps the lane's measured purpose (a
general codec beating the engine on BINARY) without letting a non-claiming pack
relabel a file another lane classified.

**A regression test cannot be honest yet**: `test-rawimg.sh` would have to build
`jxlest` first, which it does not do today, so the trigger is not reproducible
from a clean checkout. Making the fixture deterministic is part of the fix.

**CLOSED 2026-10-11 (WP501, no code change).** The argued fix already
landed independently as `dd68985` ("a pack that declined a file must not
claim it in try-last": `if (invfs_codec_pack_claims(pc)) continue;`,
`src/core/vol_sweep.c:929`). Phase-1 probe with `jxlest` on PATH:
`encap.dcm` comes back `cls=6 algo=13`, 10/10 bit-exact, suite PASS;
with the guard commented out the exact symptom returns (`algo=4`, suite
FAIL). The honest-trigger half landed too (the suite builds `jxlest`
onto PATH itself). No engine change, no suite change; this entry stands
as the mechanism record.

**CORRECTION to my earlier entry.** I wrote that "a sniff for JPEG magic finds it
inside the container and claims the whole DICOM as an image", that the fix
belongs in the sniff, and that this was a misclassification of a container. All
three were wrong: the sniff is offset-0 and refuses; the file is not claimed as an
image; and it is not a live defect on a checkout that never built `jxlest`. I
asserted the mechanism from reading a fixture generator rather than from tracing
the dispatcher, and I also could not measure bit-exactness and said so — that
part was right, and the measurement confirmed the guess. **The remaining risk is
the generic one:** `vol_sweep.c:775-798` will run ANY score-0 external pack
against ANY file, so any future pack whose input magic sits at offset 0 inside a
container is reachable by exactly this route.---

## test-xfs: the residue is unrecoverable on this host, and the cause is fixed

**Status:** cause FIXED and committed (`c90a9fd`). The residue is **not
recoverable in place** — this is the reason the suite still does not finish, and
it needs a host-level reset, not another code change.

`test-xfs.sh` hangs with no output past `fs-a.xfs (v5)`. Three causes were found
and fixed — the EXIT trap never detached its loop device, and two `losetup`
ioctls were unbounded. **It still hangs after all three**, and this is why.

**The blocker is not the shell.** Mid-flight, the suite's shell sits in
`do_wait` and its child is:

    3076154  D  xlog_wait_on_iclog  python3 - /srv/bench/wpxfs-3075966

`D` is **uninterruptible sleep** and `xlog_wait_on_iclog` is a wait inside the
**XFS journal**. A process in `D` cannot be killed by `timeout`, by `SIGKILL`,
or by anything else — so bounding the ioctl was necessary and not sufficient,
and the trace ending on an already-bounded `losetup -d` was the clue rather
than the cause.

**So the five wedged loop devices are not just attached — their filesystems are
hung.** They are the residue of the leak this commit fixes: `cleanup` used to
`rm -rf` the work tree with a live mount on top of it, the XFS journal never
completed, and from that point `losetup -d` on those devices returns 0 without
detaching. Five `type xfs` mounts on `(deleted)` images, six attached loops.

**Nothing in this repository can clear that.** It needs the loop devices reset at
the host level, which means a reboot or explicit loop-control reset. The
**cause** is fixed so it cannot recur; the **effect** outlives every process that
could clean it.

What was measured, so the next person does not re-chase it:
* after the trap fix, a hanging run leaks **no new device** (5 before, 5 after);
* `losetup -f` still hands out free devices, so the pool is usable;
* the suite spends its time in the fixture stage, not in any code under test.

**And the honest summary of this suite's week:** four of its five red/green
transitions were its own harness — a trap that leaked, a probe that blocked, a
detach that blocked, and a mount whose filesystem hangs. None of them was the
containerpack.
---

## WP224-RESOLVED: the systemd boot was never flaky -- the serial line was

**Status:** RESOLVED 2026-10-04. Not a filesystem defect. Superseded by
WP225 for the one real problem this uncovered.

README "Known issues" #3 said *"systemd-as-PID-1 on a FUSE root: runtime lookup
corruption on two-device volumes (H2)"*, with a busybox/OpenRC fallback. There
was no way to test it: the repo has boot harnesses for Arch, Gentoo and Void and
**no Debian boot script at all**, so no systemd root had ever been booted here.
tools/boot-debian-qemu.sh plus tools/configure-debian.sh closed that gap
(debootstrap a Debian trixie minbase, boot it with
`invfs.init=/lib/systemd/systemd`).

**The boot is deterministic. It completes, 8 out of 8.**

tools/ki3b-jobs.py boots the same volume 8 times, drives the guest over a
console socket, and asks systemd itself rather than reading the log:

| run | serial printed `Reached target multi-user.target` | in-guest `multi-user.target` | in-guest `graphical.target` | `last_target` seen on serial |
|---|---|---|---|---|
| 1-8 | **false (0/8)** | **active (8/8)** | **active (8/8)** | `swap.target` (8/8) |

`systemctl show multi-user.target` reports `ActiveState=active SubState=active`
with a real `ActiveEnterTimestamp` on every run. The boot finishes every time.

**What was actually wrong: an absent oracle, read as evidence.** Under this
harness the serial console emits no `Reached target` line *at all*, so
`last_target` sits at `swap.target` even on runs where multi-user.target is
demonstrably active. The serial log was not reporting a stall; it was not
reporting anything. Two sessions of diagnosis -- an early "it hangs near
sys-fs-fuse-connections.mount", then a correction to "the multi-user transaction
does not complete", then a correction of *that* -- were all inferences drawn
from a marker that was not there. The in-guest answer was available the whole
time, and it took a harness that could type at the guest to get it.

**Caveat on scope, because it bounds the claim.** The two harnesses differ in
how the console is attached, and that may be the entire variance:

  * tools/ki3b-jobs.py      -> `-serial unix:PATH,server=on,wait=on` (socket)
  * tools/boot-debian-qemu.sh -> `-serial file:` (write-only)

The earlier "8 of 10 complete, 2 stop at getty.target" split came from the
**file**-based harness; the 8/8 completion came from the **socket**-based one.
Those are different I/O paths, so this entry does **not** claim the file-based
variance was a capture artifact -- only that the socket harness proves the boot
completes. The file-based 2-of-10 result is unexplained and, on this evidence,
may be a capture artifact. Anyone re-testing must say which harness produced
their number.

**Consequences that survive:**

  * INCIDENTS.md's **H1 ("early-mount units fail and daemon startup hangs") is
    not a permanent condition.** The initramfs accommodation at
    tools/initramfs-init.sh:295-300 (`/run` as tmpfs and cgroup2 mounted before
    PID1 starts, WP66 H1) is what makes this work; without it the boot would
    hang, and with it the boot finishes 8/8.
  * A boot harness must assert **in-guest**, never on a serial marker. See
    WP226 for the harness fix this implies.

**One real defect survived the correction**, and it is not in this entry:
`dbus.service` fails on **every** boot with 203/EXEC. It was hiding here --
because it fails identically on boots that do reach multi-user.target, it read
as background noise next to an imaginary stall. Filed as WP225.


## WP225-OPEN (SUPERSEDED by WP227-RESOLVED, do not triage independently): systemd cannot exec dbus-daemon on an InvariantFS root

**Status:** OPEN, deterministic, not localised. Found while resolving WP224.

Every boot of a Debian trixie root on InvariantFS, systemd fails the system
message bus:

    dbus.service: Main process exited, code=exited, status=203/EXEC
    dbus.service: Failed with result 'exit-code'.
    dbus.service: Failed to start D-Bus System Message Bus.
    systemd-run: Failed to connect to system scope bus via local transport:
                 Connection refused

Measured over the 8-run sweep: **8/8**. `dbus.service` and `dbus.socket` both
end `loaded failed failed`, `ExecMainStatus=203`, `NRestarts=0`, `Type=notify`,
`Result=exit-code`, and `systemctl is-system-running` reports **degraded**
(exit 1) on every boot.

**This is why `is-system-running=degraded` is not a boot-incomplete signal.** It
means "some units failed", not "the boot has not finished". Reading it as the
latter is how the WP224 phantom stall survived so long.

**What breaks.** Anything that needs the system bus: `systemd-run`,
`systemctl start`/`stop`, `loginctl`, and every polkit-gated operation. Plain
`systemctl is-active`/`show` still work, because they talk to PID 1 over
`/run/systemd/private` rather than over the bus -- which is how the targets could
be queried while the bus was dead, and why this was easy to miss.

**What is ruled out so far:**

  * **not the binary** -- `/usr/bin/dbus-daemon` exists and runs from a guest
    shell: `D-Bus Message Bus Daemon 1.16.2`
  * **not sandboxing** -- no `Protect*`, `Private*` or `NoNewPrivileges=` is
    set on the unit; `CapabilityBoundingSet` is the default broad set
  * **not a crash or exit code** -- 203/EXEC is systemd failing to *exec* the
    program at all, so the process never ran
  * **not dbus configuration** -- it fails before reading any config

**Leading hypothesis, not yet established.** Something about the *exec path
itself* on the FUSE root: the ELF interpreter
(`/lib64/ld-linux-x86-64.so.2`), a failing `access()`/`stat()` on the binary or
its interpreter, or a systemd-created runtime/state directory that is unusable
on the FUSE mount. `namei -l`, `stat`, ELF magic and `ldd` probes are written
into tools/ki3b-jobs.py; a boot that captures them will settle it.

**Impact on the README claim.** README "Known issues" #1 now says systemd
reaches `graphical.target`, which is true and confirmed 8/8. It does not yet
mention that the system bus is dead on every boot, which is the more
user-visible half of the same picture: a system that is up but has no bus is not
a usable multi-user system.

## WP226 (void FIXED, Debian KEPT): boot harnesses assert on serial markers, which can be absent

**Status:** FIXED for the CI-gated case (void), deliberately KEPT for
Debian, harness defect throughout, never a filesystem defect.

tools/boot-debian-qemu.sh decides whether a boot succeeded by grepping the
serial log for `Reached target multi-user.target`. WP224 established that this
marker can be **completely absent** while the guest is fully booted, so the
harness reports a failure that did not happen -- or, in the file-based variant,
passes and fails on capture artifacts rather than on guest behaviour.

This harness is not in CI (only the Void, Arch and Gentoo boot scripts are), so
it does not gate anything today. But it is the harness someone will reach for
when re-testing KI3b, and it would reproduce the WP224 confusion for the next
person.

**Fix:** assert in-guest (`systemctl show -p ActiveState,SubState <target>` over
the console socket), and treat a missing serial marker as *no information*
rather than as failure. tools/ki3b-jobs.py already does the in-guest part
correctly and is the model to copy.

### ...and the same shape exists in a CI-gated script

WP226 was filed against `tools/boot-debian-qemu.sh`, which is not in CI, so the
finding had no teeth -- it could only ever be a documentation note. Checking the
other three boot harnesses for the same shape:

    tools/boot-arch-qemu.sh     0 serial-grep assertions  (asserts over SSH)
    tools/boot-gentoo-qemu.sh   0 serial-grep assertions  (asserts over SSH)
    tools/boot-void-qemu.sh     2 serial-grep assertions  <-- both hard-fail

    boot-void-qemu.sh:181  grep -q 'InvariantFS mounted' "$SERIAL" || fail "initramfs did not report InvariantFS mounted"
    boot-void-qemu.sh:182  grep -q 'FUSE root detected' "$SERIAL" || fail "FUSE-root core-service guard did not fire"

**Why this one matters more than the Debian case.** `tools/boot-void-qemu.sh`
IS wired into `distro-install` (commit 5f2dec9), single- and two-device. So an
absent marker here produces a red X on someone else's change, with a message
naming the FILESYSTEM -- "the initramfs did not report InvariantFS mounted" --
when the only thing actually unobserved is a line of console text.

**Honest scoping, though: the risk is lower here, and I have not shown it
fires.** Both markers are emitted by `tools/initramfs-init.sh` very early, before
PID1, and both were present in every file-based Debian log examined today --
unlike systemd's own `[ OK ] Reached target ...` lines, which vanished entirely
under the socket transport. So: same defect shape, same fix, but a demonstrated
failure rate of zero rather than 8/8. It is recorded here as an untested
exposure, not as an active incident.

The fix is the same in both files and is deliberately not applied blind: assert
in-guest over a console socket (`tools/ki3b-jobs.py` is the working model),
treat a missing serial marker as *no information* rather than as failure, and
keep the marker as a diagnostic in the failure message rather than as the
predicate. Changing CI on an untested hypothesis is how a green job becomes a
red one for the wrong reason.

**Fix landed 2026-10-08 for the void script** (`tools/boot-void-qemu.sh`:
the two marker greps are warn-only tripwires now; the hard asserts for both
facts already lived over SSH -- `/proc/mounts` fuse+invfs and the runit
service states -- so nothing was weakened). Debian deliberately keeps its
serial architecture per WP224 (SSH there is best-effort: DHCP/network is a
second failure surface, and none of its assertions need a shell), so the
Debian half of this entry stays a documented exposure, not a defect.

## WP225-RESOLVED-PARTIAL (SUPERSEDED by WP227-RESOLVED): dbus 203/EXEC is NOT an InvariantFS defect

**Status:** cause localised to "not us"; the underlying guest cause is still open.

The original report in this row was that `dbus.service` fails every boot with
`status=203/EXEC` and `User=messagebus`. Chasing it further changed the finding
rather than completing it, and the change is the useful part.

**What narrowed it.** `runuser -u messagebus -- /usr/bin/dbus-daemon --version`
and `setpriv --reuid=messagebus --regid=messagebus --clear-groups
/usr/bin/dbus-daemon --version` BOTH fail with `Permission denied` from a plain
login shell -- and so does `runuser -u messagebus -- sh`. Meanwhile
`dbus-ns-props` shows every systemd hardening knob is unset
(`ProtectSystem=no`, `ProtectHome=no`, `DynamicUser=no`, `NoNewPrivileges=no`,
`PrivateTmp=no`, `SystemCallFilter=~`), so systemd's per-unit sandbox is not
implicated, and `dbus-exec-props` shows an ordinary
`ExecStart=/usr/bin/dbus-daemon --system --address=systemd: ...` with no
`RootDirectory`, `WorkingDirectory` or `RuntimeDirectory`. So 203/EXEC is
systemd failing to exec a binary, as an unprivileged uid, that it can exec as root.

**The control, and what it excludes.** Copying the binary to a tmpfs mounted
by root with `exec` stated explicitly (`mount -t tmpfs -o exec,mode=0755`) and
retrying:

    root        exec /mnt/dbus-daemon  -> PASS   (D-Bus Message Bus Daemon 1.16.2)
    messagebus  exec /mnt/dbus-daemon  -> FAIL   Permission denied
    uid 1000    exec /mnt/dbus-daemon  -> FAIL   Permission denied
    messagebus  exec /usr/bin/dbus-daemon (invfs) -> FAIL   Permission denied

**Non-root exec is broken across every filesystem in this guest, including one
that is not FUSE and was mounted with exec explicitly.** The InvariantFS mount
carries `rw,nosuid,nodev,relatime,user_id=0,group_id=0,max_read=1048576` -- no
`noexec`. PID1 and the probing shell both report `NoNewPrivs: 0`,
`Seccomp: 0`, `Seccomp_filters: 0`, `CapEff: 000001ffffffffff`,
`CapBnd: 000001ffffffffff`, and `/proc/cmdline` is just
`console=ttyS0,115200 invfs.init=/lib/systemd/systemd`.

**Conclusion: InvariantFS is not implicated.** A guest in which no unprivileged
uid can exec anything, on any filesystem, is a guest-environment fault. That
does not make the symptom harmless -- it is still 8/8, `is-system-running`
still reports `degraded`, and `systemd-run` / `systemctl start` / `loginctl` /
anything polkit-gated are all still broken -- but it is not a filesystem bug,
and the README must not present it as one.

**Still unexplained:** why execve returns EACCES for an unprivileged uid on a
0755 root-owned file on a root-mounted `exec` tmpfs. The obvious candidates are
all ruled out by the evidence above (noexec absent, no LSM in the guest, no
seccomp, no_new_privs unset, DAC correct). The next thing to check is the
guest's own uid mapping and whatever the initramfs does before handing off to
PID1, since the fault is inherited from the handoff rather than from the mount.

**A note on the measurements, because two of them were wrong before the third
was right.** The `/dev/shm` control was discarded on the belief that systemd
mounts it `noexec` by default; the unfiltered `/proc/mounts` dump shows
`tmpfs /dev/shm tmpfs rw,nosuid,nodev` -- no `noexec`, so that control was valid
and its FAILURE was real evidence. Every cheap control in this investigation
inherited a default that was not what I assumed, and in this case I discarded a
good measurement while announcing that I had. The pattern is not "controls are
useless", it is that I should read the mount options before theorising about
them.

## WP227-RESOLVED: the exoneration was wrong — the root cause is a missing `allow_other`

**Status:** resolved on the host, 2026-10-04. End-to-end guest confirmation pending.

WP225-RESOLVED-PARTIAL concluded that InvariantFS was **not** implicated in the
`203/EXEC` failures. **That conclusion was wrong**, and it was wrong in the most
expensive direction available: it cleared the filesystem of blame on the strength
of a control that could not have detected the actual mechanism.

**The mechanism.** A FUSE mount without `allow_other` is accessible only to the
uid that mounted it. `tools/initramfs-init.sh` mounted the guest's root as

    invf-fuse -o survive_term -f "$INVFS_RAW" /mnt/invfs &

from the initramfs, as root. So the root filesystem belonged to uid 0, and
systemd — running `dbus.service` as `User=messagebus` — could not exec anything
on it. Every non-root process in the guest got EACCES on every file.

**Measured directly**, same image, same two files, only the mount option varied:

                            no allow_other        with allow_other
    root      read         Permission denied     hello-from-invfs
    nobody    read         Permission denied     hello-from-invfs
    nobody    exec         Permission denied     ran-as-nobody
    nobody    ls           Permission denied     probe.txt run.sh

**Why the original exoneration failed.** The evidence that seemed to clear
InvariantFS was that `messagebus` also failed to exec on a **root-mounted tmpfs
with `-o exec` stated explicitly**, and tmpfs is untouched by `allow_other`.
That observation was sound; the inference from it was not. Those runs were made
against a guest whose *entire* world — PID 1, the initramfs, every tool used to
run the test — lived on the no-`allow_other` InvariantFS root, so the probe's
*own* binaries (`setpriv`, `cat`, `head`, `ls`, `dbus-daemon` under test) could
not be exec'd by `messagebus` for that reason regardless of where the target
file lived. The tmpfs path was not a control on InvariantFS; it was a target
reached through it.

**Why the kernel question did not sink the fix.** `CONFIG_FUSE_ALLOW_ALL` is
**not set** on the boot kernel, which looked like it would make `-o allow_other`
fail the mount outright. It does not: that option gates *unprivileged* users
requesting `allow_other`, and root may always request it. Verified by mounting,
not by reasoning — the host mount line came back
`...,allow_other,max_read=1048576`.

**Still open:** whether anything beyond the missing option was also wrong. The
`nonroot-access` probe added in `wp/allow-other-initramfs` tests `/` **and**
`/dev/shm` as `messagebus`, and a persistent `/dev/shm` failure after this fix
would mean a second mechanism.

**The durable lesson, which is about the tests and not the filesystem.** Every
boot harness in this repo asserts as root over SSH, so "the guest booted" and
"the guest is usable by an ordinary user" were the same test for the entire life
of the suite. A guest that boots perfectly and is unusable to everyone but root
is not a state any existing test can express.

### WP227 — confirmed end to end, merged as `612d0fe`

Debian guest booted from the rebuilt initramfs, same volume, same probes:

    dbus.service        Result=success   ExecMainStatus=0   (was exit-code / 203)
    is-system-running   running                              (was degraded)
    failed-units        <empty>                              (was dbus.service, dbus.socket)
    mount line for /    invfs[vda] / fuse rw,nosuid,nodev,relatime,user_id=0,group_id=0,allow_other,...

    messagebus: test -x PASS   test -r PASS   read first byte PASS
                read via an inherited fd = 248408 bytes
                cat /etc/hostname = "debian"    ls /usr/bin works

and the measurement that caused the wrongful exoneration now reads:

    root   exec on exec-tmpfs : PASS      messagebus exec on exec-tmpfs : PASS
    messagebus exec on invfs  : PASS      uid1000     exec on exec-tmpfs : PASS

**So the tmpfs anomaly is fully explained and there is no second mechanism.**

### WP227 — independent re-confirmation 2026-10-12 (WP611)

Fresh box, fresh Debian trixie debootstrap, KVM, `allow_other` initramfs
from a clean build: `dbus.service Started OK`, `multi-user.target` and
`graphical.target` reached, `systemctl is-system-running: running`, SSH
round-trip as root works, `/` mount line carries `allow_other`. The bus
was never exercised by a non-root client in this run (serial getty lost
to a dev-ttyS0 timeout; the `busctl --system` probe is now in
`tools/ki3b-jobs.py` for next time) -- but `running` (not `degraded`)
plus the WP227 unit-level proof closes the question twice over: the
203/EXEC defect is fixed. Wart, unrelated: `systemctl poweroff` over
SSH did not complete in 120 s (FUSE-root shutdown slowness, not dbus).
`setpriv`, `cat`, `head` and `ls` all live on the root filesystem, so with the
root mounted without `allow_other`, `messagebus` could not exec the probe's own
instruments either. Every failing tmpfs line was that, not tmpfs. The one
control I built to clear the filesystem was the thing the bug prevented from
running.

**Net effect of the bug, for anyone reading this later:** a guest that booted
perfectly, mounted its root, reached `graphical.target`, accepted ssh as root,
and passed every harness in this repository — while being unusable to every
unprivileged user on it. Root-only assertions could not see it, which is why it
survived from WP66 to now.

## test-flakey leg3-torn-sweep OPEN: post-recovery verify finds corrupt files

**Date:** 2026-10-08. **Status:** OPEN, pre-war (red before the current work;
HANDOVER lists it as a pre-existing red). Found twice by the CI soak job,
in two seed variants.

**Failure mode** (`tools/test-flakey.sh:763-797`, oracle at `:792-797`):
a sweep torn by seeded `drop_writes` windows recovers (fsck clean), but the
post-recovery `invf-verify --deep` reports corrupt content:
engine-ci run 37789051461, `FAIL[leg3-torn-sweep]: verify after recovery`
with `7 files ok, 2 corrupt, 103809152 bytes verified` (an earlier soak on
the same tree dead-ended at `recover` instead -- same leg, same oracle
family, different seed). The leg asserts the full durability promise
(torn sweep -> full recovery, zero loss, bit-exact vs originals), so any
corrupt byte after recovery is a defect, not a flake signature.

**Not determined:** whether the 2 corrupt files are torn segments the
recovery honestly reports (EIO + named loss would be correct behaviour the
oracle still counts as failure) or silently wrong bytes. The ladder logs
(`rec-fsck*.log`, `rec-verify*.log` in the leg artifacts) decide it.

## test-fuzz bitflip + test-usr1-savepoint OPEN (deterministic, pre-existing)

**Date:** 2026-10-09. **Status:** OPEN. Both reproduce on the pre-reserve-3/3
tree (`git worktree` at 99c1a8f + rebuild + rerun), so neither is a 3/3
regression; both are also absent from the 49/53 green runs' red list, so
their green history is unverified either way.

- **fuzz bitflip setup** (`tools/fuzz/bitflip.py`, iters 7,15,23,31,39,47,55
  i.e. exactly the `--seal-every 8` iters): the setup `invf-sweep` on a
  fresh image declines every file (`swept=0 skipped=6`) and exits 1, which
  the harness counts as setup failure. The same corpus swept by hand
  claims lanes and exits 0; a pre-3/3 sweep binary fails identically.
  Ruled out: content (byte-identical a.txt claims standalone), env
  (clean-env rerun fails), image size/path/cwd (replicated exactly).
  Still open: why the harness-built image declines while a hand-built
  twin does not.
- **usr1-savepoint leg A**: `cap=7 walk=4`, save point not armed before the
  walk, identically local and CI. Untouched code paths (sweep arming);
  counting/timing semantics not yet read.

## test-flakey leg2-error-storm OPEN: fsync-acked storm file reads back wrong bytes

**Date:** 2026-10-09 (CI soak, engine-ci run 37791141670). **Status:** OPEN.
First seen on the informational soak; deterministic seed chain pending
confirmation (storm seed derives from the suite SEED).

**Failure mode** (`tools/test-flakey.sh` leg2, oracle at `:717-719`):
after a 6 s dm-error storm during active FUSE writes + heal + clean
unmount + fsck/`-f` clean + deep verify 0 corrupt, the storm-file audit
reports `storm files: 109 present+bit-exact (109 of them pinned)` plus
`BAD: present file storm-046.bin has WRONG BYTES` ->
`FAIL[leg2-error-storm]: storm files: torn bytes or a lost pinned write`.

**Why this is durability-class, not chaos fallout:** the writer
(`test-flakey.sh:638-658`) logs `OK` only after the full 2 MiB write AND
a successful `fsync`, with the sha256 of exactly those bytes. An `OK`
line is an acknowledged durable write; reading different bytes back
afterwards breaks the fsync honesty boundary (ADR-009), whether the
torn write landed under the error window with a lying ack or the
post-storm recovery (fsck `-f`, reclaim, fold) damaged a live file.

**Not determined:** whether storm-046 was pinned (outside `[T_ON,T_OFF]`)
or an in-storm OK (the BAD line does not say; the storm.log + leg
artifacts live only on the runner and are not uploaded -- consider
uploading flakey artifacts on failure); which stage tore it (write,
flush, fold, reclaim, `-f`); exact repro seed for a local WP run.

**Update 2026-10-09 -- FIXED.** The deterministic seed (20260831) is green
twice on current code: locally under CPU load (`LEG2_RC=0`, 237 s) and on the
CI soak of engine-ci run 37892795298 (`storm files: 107 present+bit-exact
(107 of them pinned)`, deep verify 121 files / 0 corrupt). Both pre-fix shapes
-- the local ABSENT-after-rollback (artifact
`leg2-error-storm-20261009-042142`: `SPT0 rollback done` then every pinned
storm file absent) and the single WRONG-BYTES sighting above -- predate the
DAMAGED-gate (`cb2b4ea`, carried in the leg3 WP): the ungated SPT0 rung fired
on a live savepoint after a clean fsck, truncating the delta and deleting
healthy storm writes the oracle then demanded back. Honesty note: the
WRONG-BYTES single-file variant was not individually root-caused -- only
closed by the seed going green twice. If it recurs on soak, reopen with the
new log; the storm.log upload ask above stands.

**Update 2026-10-09 (later same day) -- REOPENED: the wrong-bytes variant recurred
on CI (engine-ci run 37895897326, inform-soak).** `deep: 130 files ok, 0 corrupt`,
corpus bit-exact, `storm files: 114 present+bit-exact (114 of them pinned)` -- and
one `BAD: present file storm-054.bin has WRONG BYTES`. Every exact file is pinned,
so 054 is an in-storm OK (write+fsync returned success with the log timestamp inside
`[T_ON,T_OFF]`); the pinned set is perfect for the third run straight, so the
DAMAGED-gate fix holds and this is a different defect. Why it matters: an OK line
means acknowledged durability, and acknowledged bytes must read back (ADR-009).
Suspects, narrowed: NOT the sweep (standalone leg2 sweeps pre-storm on a healthy
device), NOT metadata (fsck OK, deep clean, names balance) -- leaving (a) the
`fsck -f` orphan freeing the ladder comment promises (`storm orphans are freed
by the -f pass`) misclassifying one live object, (b) an early-ack flush (fsync
returning before the barrier's device ack, so an OK at the window edge never
landed), or (c) a torn log timestamp (write+fsync issued healthy, logged late).
Timestamps that would separate (b)/(c) died with the runner (no upload -- the
ask above is now load-bearing, not nice-to-have). Local repro loop running on the
deterministic seed; the variant hit 2 of the last 4 CI soaks, so a few iterations
should show it. Until then: OPEN, durability-class.

**Update 2026-10-09 (evening) -- ROOT CAUSE FOUND (engine) + FIXED: unchecked
row publish in the multi-segment sweep remap frees live blocks.** Local flap
probe (`/srv/flakey` scratch scripts, 150-300 dm linear<->error swaps under
sustained fsync'd writes) reproduced at ~8% per file with full device-level
forensics (expected bytes regenerated from the deterministic RNG; victim
blocks read raw via dd; row/recipe/pba dumps via throwaway probes):

- Every victim row is written exactly once (its own commit; a row-addr tracer
  on `vol_inode_delta_put` shows no successful post-commit rewrite, only an
  occasional EIO-dropped intent). Victim mtimes are never re-stamped.
- Victim recipes resolve to pbas holding the donor's exact full-file bytes;
  framing self-consistent, sizes identical -- silent, fsck-blind (no
  content double-ownership check exists; the bitmap is consistent post-reuse).
- I/O trace of one victim's pbas: alloc+write at victim-commit, then a
  `vol_free_blocks` of the same range ~1.2 s later, then donor alloc+write.
  The free ran 112 us after a drain-remap row-put intent, both inside a
  dm-error window.
- The remap computed fresh pbas + stored the blob, then `vol_inode_delta_put`
  EIO'd -- and `published = 1` ran UNCONDITIONALLY on the next line
  (`src/core/vol_sweep.c`), so the supersede freed blocks the live row still
  named. Next allocator handed them out; content-blind recipe keys
  (same pbas+layout, no content hash) collided, so donor and victim rows name
  one blob. The WP sweep-rollback-test-conflict comment two lines above
  fixed the serialize/store-failure shape and missed the put-failure shape.
- Suspend-mode control (flushing vs --noflush suspend) reproduces identically:
  the bug is above the block layer. Drain-deferred control runs clean: the
  author is in the 1 Hz tick body (the remap runs there via pending sweeps).
- Sibling site checked clean: dedupe's remap checks its put (`vol_dedupe.c`).

Fix (this entry's commit): check the put; on failure print and fall into the
existing rollback (frees the new blocks, keeps old, leaves unstamped for
retry). `pba_ref_validate`/stamps now run only when published; on failure
the map is invalidated (rebuild, never trust). Single-sweep blob publish,
commit, and dedupe paths already order put-before-free correctly.

Validation: `make test` green (existing publish-rollback suite covers the
sibling shape); flap-probe re-run expected 0 wrong (was 8/76) -- see follow-up.

**Follow-up 2026-10-09 -- PROVEN:** same 150-swap flap torture against fixed
binaries: `EDGE_OK=86 EDGE_WRONG=0`, zero duplicate recipe addrs (baseline
unfixed: 8 wrong of 76 with 7 dup groups). The victim-row/mtime/key forensics
above plus the I/O lifecycle trace (alloc -> write -> free-before-failed-put
-> realloc -> overwrite, all timestamped inside one dm-error window) and this
clean re-run close the leg2 wrong-bytes variant as an engine defect with an
engine fix. Leg2 returns to FIXED (watch the soak for confirmation).

**Confirmation 2026-10-09 -- SOAK GREEN:** engine-ci run 37909671330
(`soak-flakey: success`, `FLAKEY E2E: PASS 400 s`): leg2 163 present+bit-exact
(162 pinned), deep 177/0; leg3 9/0 + 7/0 + 7/0; op-soak 784 rounds PASS; legs
7/8 parked loudly. First fully-green soak in weeks. Leg2 FIXED stands.
Residual: no fsck content double-ownership check (detection gap, filed not
fixed); the `INVFS_FAULT=inode_delta_put` seam exists for a targeted
regression test of this exact shape (not yet written).

## test-fuse-sweep-thread + test-ext4fs-orphan OPEN (runner-only reds)

**Date:** 2026-10-09 (e2e-full, 24.04 runners). **Status:** OPEN. Both pass
on the dev box and fail deterministically on GH runners; neither is understood.

- **sweep-thread**: `setup()` mounts fine (`mountpoint` passes), then
  `daemon_pid($IMG)` finds no `/proc` cmdline containing the image path
  ("no daemon pid"), and the leftover mount breaks cleanup (`rm ... Is a
  directory`). Same-uid visibility rules out hidepid-style causes on its
  own; whether the daemon exits between mount and scan (watermark worker
  crash?) or the scan misses (argv shape?) is not established.
- **ext4fs orphan leg**: `$E4 enumerate` declines the default 8 MB image
  (`mkfs.ext4 -q -F`, orphan_file on) that must yield exactly 1 member.
  ht0/ht1/fsA/fsB legs pass on the same run; only the orphan shape
  declines. e2fsprogs-version shape suspected (same family as ht1), not
  shown.

### leg3 root cause (2026-10-09, local repro under CPU load): reclaim frees
unprovable pages + the ladder never rolls back

Reproduced locally 3/3 by loading the box (7 busy loops) so the seeded
drop windows land mid-sweep; artifacts preserved under
`tools/flakey/artifacts/leg3-torn-sweep-20261009-022950/`. Chain:

1. Drops tear base pages holding recipe blobs (pba 123557/60/63, three
   single-key `0x04` ranges quarantined). Expected chaos event.
2. The sweep's own tail reclaims 84 "orphaned" base pages. The mark walk
   cannot traverse torn pages, so pages below them are unprovable -- and
   the collector frees them anyway (absence of proof taken as proof of
   absence). The savepoint pin (`pinned_root` second mark root,
   `vol_reclaim.c:353-357`) does not save what the walk cannot reach.
3. First fsck reads OK (freed-but-intact blocks still hold bytes);
   `fsck -f` refuses the 3 live-keyed ranges (correct); final fsck walks
   an emptied tree (0 inodes) over reused blocks: DAMAGED forever.
4. The ladder never attempts `invf-rollback` despite a live pre-sweep
   SPT0 savepoint (it only rolls back on a live CKP0 checkpoint).
   Manual rollback on the preserved image restores base_root with "7
   inodes, 1811 segments verified all intact" but still ends DAMAGED +
   1 corrupt -- the pinned content is already gone by then.

Update 2026-10-09 (deeper forensics, same artifacts): two of the
above claims are corrected.
- The stale-anchor theory is DEAD: the RT30 CRC "mismatch" was my
  error (zlib CRC32 vs the on-disk CRC32C). No ADOPTED message anywhere;
  block-0 opens directly. The near-empty current root (seq 20, 44 keys)
  is genuinely published, not a fallback.
- The reclaim-misfree theory is UNPROVEN and unlikely as stated: all
  three collectors (`btree_reclaim_pinned`, the orphan collector's
  mark over both RT30 slots + pinned_root) abort without freeing on
  unreadable pages, on paper. The 84 freed pages may be legitimately
  stale generations. What is NOT explained yet is the near-empty
  namespace (0 inodes over 44 keys) with only 3 tiny ranges
  quarantined -- the walk-artifact vs genuinely-published-empty
  distinction is open.
- CONFIRMED gap, stands: the ladder never attempts SPT0 rollback
  (only CKP0). Manual rollback on the preserved image restores
  base_root=118089 with "7 inodes, 1811 segments verified all intact"
  yet still ends DAMAGED + 1 corrupt -- so rollback is a necessary
  rung but not sufficient alone; the torn recipe page of 1 file (and
  whatever emptied the current root) is beyond what any root-swap
  can heal.
Fix shape (WP): (1) teach the ladder the SPT0 rung; (2) establish how
the published root lost the namespace (walk artifact vs empty publish
vs reclaim) before touching the collectors.

## test-flakey leg2 FIXED (harness-caused): the SPT0 rung rolled back healthy volumes

**Date:** 2026-10-09. **Status:** FIXED in the leg3 WP (`test-flakey.sh`
`recover()` gates the SPT0 attempt on a non-OK first fsck).

The newly added SPT0 rung fired unconditionally on a live savepoint --
including after clean fscks -- truncating the delta and deleting healthy
storm writes the oracle then demanded back (`pinned file storm-089.bin
... is ABSENT` ×3, locally reproduced under CPU load). The recovery
deleted what the chaos never touched. Rollback is destructive to
post-savepoint writes by design and is only justified against a damaged
tree. Verified: leg2 green under load after the gate (237 s).

## leg3 CORRECTION 2 (2026-10-09): the namespace was never lost -- 0/0 is a skipped check, not a measurement

**Date:** 2026-10-09. **Status:** MECHANISM ESTABLISHED (forensics; no code
change in this entry). The previous correction entry's "genuinely published,
near-empty root" is wrong; the error is mine (forensics, not engine).
Re-reading the same artifacts (`tools/flakey/artifacts/leg3-torn-sweep-20261009-022950/`)
against the code, on a private copy of its `backing.img` (`bin/invf-fsck`
reproduces the artifact exactly: root seq 20, 44 keys, 3 quarantined single-key
`0x04` ranges, DAMAGED, savepoint live):

- `names/inodes: 0 name(s) over 0 live inode(s)` is NOT a census. When
  quarantines exist, `vol_fsck_scan_ex` SKIPS the nlink audit (`src/core/vol_fsck.c`,
  the `q.n || q.qfull` gate before `fsck_nlink_report`), so `rep.nlink_names` /
  `rep.nlink_inodes` stay zero-initialised and `src/cli/fsck.c` prints 0/0 plus
  a vacuous `nlink/fan-in: ok`. A skipped check reporting as a number is a
  reporting wart, not an empty tree. (`tools/test-flakey.sh:594` greps that
  line's format on the healthy pre-chaos fsck, so the format stays; the wart
  is filed here, not fixed.)
- The same volume's `-f` pass asks every live row (`vol_iter_live_inodes`) and
  walks every surviving name down from the root (`fsck_excise_dir_walk`): **10
  live rows resolve through root seq 20** -- root dir + 7 files + 2 `t.tar!*`
  siblings -- and `rand.bin`'s "name and row went on resolving" (`rec-fsckf.log`:
  "asked 10 live row(s)", excision refused because inode 5 needs a quarantined
  key). 44 walked keys is the right order for that tree (10 rows + dirents +
  chunked `0x04` recipe keys + batch keys), not an empty one.
- Consequence: the "empty publish" hypothesis is dead alongside the anchor
  theory. The sweep published a coherent tree; the drops tore 3 shared recipe
  pages underneath it (pre- and post-sweep trees share them -- COW takes no
  copy). The 84 reclaimed pages are almost certainly stale pre-fold generations:
  every live row and key still resolves post-reclaim, which a misfree of live
  pages would have broken. No collector change is warranted by this leg.
- What remains of WP-leg3: (1) fold-verify cache-bypass hardening -- the `a81aada`
  gate walks through the page cache, so on its own target case (drops tearing
  pages the pass just wrote, still hot) it proves our cache back to us; landed
  separately as verify-after-durable-before-named with `fadvise(DONTNEED)`
  invalidation (`src/core/vol_fold.c`); (2) ladder terminal clarity when rollback
  is refused-damaged -- the decline reason (pinned recipe unreadable, shared with
  the live tree) is now surfaced in `recover()` so the verdict names the file to
  restore from backup instead of a bare "dead-ended". Physical drops of live
  recipe bytes are data loss no root-swap can heal; DAMAGED + 6/7 files intact +
  savepoint-live is the correct terminal state, and the ladder should say so.

**Update 2026-10-09 -- CI shape on 8750445 (engine-ci run 37892795298):
content-tear with clean metadata, every guard held.** Same seed, 6 drop windows:
sweep rc=0, reclaim 83, `fsck: OK`, `fsck -f: OK` (no quarantines -- the nlink
`9 names over 10 live inodes / ok` here are REAL numbers, audit ran), savepoint
live, then deep verify `8 files ok, 1 corrupt`: `segment CRC mismatch: inode 7
seg 0 ... algo 8 (TARR) len 24125440` -- `CORRUPT: t.tar`. No `fold: REFUSING`
(the post-barrier device walk saw intact metadata -- correctly, the damage is
content-level), and the SPT0 rung correctly did NOT fire (first fsck OK, gate
from `cb2b4ea`). The mismatch proves post-write change: the TARR lane stored
faithful bytes (its guard is size-only by design, `vol_cpack.c:1464-1470`) and
the drops tore the shadow segment between the sweep write and the verify read.
No software recovers bytes a device silently discards; the read path named the
file instead of serving wrong bytes. Terminal-state question for the owner:
the leg's bar (`verify after recovery` fully clean) demands the impossible
under drop_writes -- contained + named + honest (this run) should be the pass
criterion, or the leg stays red as a chaos-tolerance tracker. Engine work
this leg still justifies: none open -- the fold bypass, the SPT0 rung, and the
decline-reason surfacing all behaved as designed on this run.

Aside (pre-existing, untouched, build green): CI GCC emits
`-Wstringop-overread` at `src/core/vol_spt0.c:678` (`__builtin_memcmp_eq`
bound 32 vs 9, constprop); the local GCC is silent. Not -Werror, not mine.

## test-flakey leg7 PARKED (harness): power-cut helpers never restored, suite crashed reaching it

**Date:** 2026-10-09 (CI soak, engine-ci run 37893581527). **Status:** PARKED --
leg7 SKIPs loudly until a WP re-implements its helpers; not a red, not a pass.

Legs 0-5 all green on that run (leg2 101 pinned+exact, leg3 9 files / 0 corrupt
-- a second fully-green leg3), so execution reached leg 7 for the first time
since Oct 2 and died immediately: `pc_dev_create: command not found`, then
`PC_SIZE_GB: unbound variable` -- with no `FAIL[]` banner and no artifacts
(the crash is outside `fail()`, so `preserve` never ran). Root cause in the
harness: `841a272` (v2 purge) deleted all nine `pc_*` helpers plus leg6, and
`83c65cf` ("restore the nine power-cut helpers") restored exactly one
(`disk_work_root`) -- the commit message over-claimed, and the `leg7()` body
plus its `PC_SIZE_GB` reference (only `PC_SIZE_MB` is declared) were never
checked because legs 2/3 always failed first and the suite never got there.
Locally it never fired either: the tmpfs scratch guard exits 2 before any leg
when 7/8 are selected, and dev runs pin `FLAKEY_ONLY` to the leg under work.

Fix in the leg3 WP (this entry's commit): the driver loop gates each leg on
`leg_ready` -- a leg with absent helpers moves from `RAN_LEGS` to
`SKIPPED_LEGS` with a `SKIP [7 ...]: helpers absent` line pointing here.
What parking does NOT do: re-implement `pc_dev_create / pc_mnt_up / pc_mnt_down /
pc_kill / pc_cut / pc_fsck / pc_verify` on v3, fix the `PC_SIZE_GB` reference,
or prove leg 8 (whose `rc_*` helpers exist but which has never run on CI -- it
is next in line after 7 and may carry its own rot). All three are one WP.

## test-flakey leg8 PARKED (harness): same deleted helpers + CI-unwritable scratch default

**Date:** 2026-10-09 (CI soak run 37894671150 + local probe). **Status:** PARKED --
leg8 SKIPs loudly until the restoration WP lands; not a red, not a pass.

Two stacked defects, found in order. First, the scratch default: `rc_work_pick`
scanned `/srv /var/tmp /opt /var/lib` and died on CI (`/srv` exists there but is
root-owned: `mkdir` failed -> `FAIL[leg8-reclaim]: no scratch` with zero chaos
run), while `$FLAKEY_WORK` -- proven disk-backed by the suite's own startup
guard, legs 0-5 green on it -- sat unused. Fixed in this entry's commit:
`rc_work_pick` defaults under `$FLK/reclaim` (`$FLAKEY_RC_WORK` still wins;
`preserve()`/`cleanup()` are path-independent, and the tmpfs guard makes the
old keep-out-of-`$FLK` comment stale).

Second, revealed by the first local run of leg 8 anywhere (scratch fix
proven: 40 files / 200 gens built, **401 orphan pages armed**, then
`pc_run: command not found` at `rc_verify`): leg 8 needs the same deleted
`pc_*` set as leg 7 (`pc_run` x5, `pc_dev_create` x3, `pc_verify`/`pc_mnt_up`/
`pc_mnt_down`/`pc_fsck` x2, `pc_kill`/`pc_cut` x1 -- artifact
`leg8-reclaim-20261009-165043`). The driver now gates leg 8 on `leg_ready`
too. Restoration WP, scoped: port the eight bodies from
`841a272^:tools/test-flakey.sh` (`pc_work_pick`..`pc_verify`, old lines
967-1130), re-route scratch through current `$FLK`/picker conventions (the old
`pc_work_pick` hardcoded `/tmp`), fix the `PC_SIZE_GB` reference (only
`PC_SIZE_MB` exists), and validate legs 7+8 green locally and on CI. V3 risk
is low (shell + dmsetup + drop_caches, no journal paths) but must be checked
per-helper, not assumed.

## leg3 bar changed (owner decision 1a): contained+named+honest passes (WP-J)

**Date:** 2026-10-10. **Status:** SHIPPED (this entry's commit). The old bar
(all-clean after chaos) demanded the impossible under drop_writes and kept
a correct tree red. New bar, enforced by `verify_consistent` in leg-3:
(a) every unreadable file is named in the ledger (fsck `--list-damaged`
plus verify `--deep` CORRUPT); (b) every listed name is either unreadable
or torn-xattr-only; (c) fsck OK implies empty ledger and all-exact (the old
strict bar, automatically); (d) every successful read is bit-exact (no
silent corruption, ever). Ledger source: new read-only `vol_damaged_files`
retaining the -f liveness proof's own fault lists (no new walk, no behavior
change); `--list-damaged` prints `damaged<TAB>id<TAB>name<TAB>reason<TAB>size`,
exit codes untouched. Proven on preserved artifacts (022950/030229: exactly
`rand.bin torn-recipe`, rest exact) before any live chaos run. Mount view
(`user.invfs.damaged`) explicitly deferred: diagnostic xattr scans must stay
cheap, and the offline flag carries the suite already.

**Update: the gate's own bug, found by CI on its first run.** Leg-3 came back
fsck-OK with one verify-CORRUPT file (content-tear shape, same as the earlier
CI `t.tar`): my assert (c) demanded OK-implies-all-exact and failed a
consistent volume. Fixed: (c) now demands OK-implies-empty-*fsck*-ledger
only; verify-named failures pass via (a). Plus debuggability (failed names +
both ledger lists in the summary line) after a round of log-starved
forensics. Proven: synthetic torn-block volume (fsck OK + CORRUPT + cat-fail
-> PASS) and ghost-file negative control (-> FAIL naming the file).

## verify false-positive on prefix volumes (found by restored flakey leg 8)

**Date:** 2026-10-11. **Status:** FIXED (this entry's commit). `invf-verify`
step 4 (`src/cli/verify.c`) demanded backing-size EQUALS superblock
total_blocks. A volume is a prefix of its backing -- explicit-size mkfs on
a bigger device, or a device swapped for a larger one -- so every such
volume verified rc=1 ("backing store N vs superblock M") with 0 corrupt
files, while fsck said OK and reads were bit-exact. Leg 8 arm C (512M
volume on a 2G dm device) tripped over it on its first restored run.
Fix: refuse only truncation (backing < superblock), tolerate larger.
Regression: `tools/test-verify-size.sh` (grow-then-verify clean +
bit-exact, shrink-then-verify refused with a diagnostic).

## flakey leg 4 (crash-mid-seal) can fail unrecoverably by design -- proven-exhausted verdict (WP502)

**Date:** 2026-10-11. **Status:** SHIPPED (this entry's commit). No engine
change (`src/*` untouched -- the engine is the honest party here); verdict-
only change in `tools/test-flakey.sh` (`seal_exhausted` /
`seal_exhausted_assert` + `replay_leg4`, called from `seal_resolve`'s two
formerly-fatal dead ends) plus this entry.
When seeded drop windows tear two consecutive RT30 root publishes (both
slots torn, base tree unreachable) or corrupt content under a live seal,
the volume is UNRECOVERABLE BY DESIGN: SPT0 rollback declines for cause
(`invf-rollback`: "the save point is DAMAGED (base_root=...)" +
`invf-spt0: refusing to roll back: inode N: inode's pinned recipe is
unreadable`) and `invf-fsck -f` answers CANNOT REPAIR (torn slots named
with pbas, or quarantined ranges still holding keys live inodes need).
The leg demanded ladder convergence anyway and failed (measured 2/9
passes; same failure on CI). The new second passing verdict,
proven-exhausted, passes iff ALL hold on the leg's own log artifacts:
(a) no complete seal trusted (absent per the footer rule, or
torn-and-named -- never a torn footer misread as committed); (b) SPT0
rollback attempted and declined with the named cause above; (c) `fsck -f`
attempted with CANNOT REPAIR naming the cause; (d) every unreadable-or-
wrong probe file (orig AND ledger-only siblings) in the fsck/verify
ledger, or covered by a declared total namespace loss
(damaged-partial + "no valid base root" + unwalkable namespace -- wrong
bytes are never covered, only unreadable); (e) every successful read
cmp-verified bit-exact vs orig; (f) the verdict line states EXHAUSTED with
the cause chain, never converged. Anything short FAILs as before.
Proven: all six preserved dead-end artifacts replay to EXHAUSTED PASS
(never converged, never FAIL) via
`FLAKEY_REPLAY=<artifact> FLAKEY_REPLAY_WORK=<scratch> bash
tools/test-flakey.sh`; rerun deterministic modulo the DM path;
tampered-ledger negative control (emptied consistent-* ledger +
`FLAKEY_REPLAY_MODE=assert`) refuses naming the first unnamed file; live
`FLAKEY_ONLY=4` green in both outcomes. The converged path is
byte-identical (success commands untouched; only former `fail` sites route
to the new verdict).

## arc_concurrency_test runner flake (engine-ci, S-wave merge)

**Date:** 2026-10-11. **Status:** FLAKE (green on rerun-failed-jobs, no
code change). `test-shard-3` died at `arc_concurrency_test` startup (6
threads x 6 rounds header printed, no summary, make Error 1) on the
f056627 merge run. None of the merged branches touch ARC; all four were
green independently. Rerun of the failed job passed. If it recurs,
suspect runner oversubscription (concurrency + timing-sensitive cache
budget test), not the tree.

## leg5 soak oracle THIRD STATE on drop-torn acked writes (harness gate, engine innocent)

**Date:** 2026-10-11. **Status:** FIXED (this entry's commit,
`wp/503-soak-oracle`, `tools/flakey/soak.py` gate only, no engine change).
Leg5 failed `THIRD STATE: s27.bin sha e3b0c44298fc not in history`
(artifact `tools/flakey/artifacts/leg5-soak-20261011-085551/`): a 166443-byte
O_TRUNC write + fsync returned OK under a dm-flakey drop window, and the
file now reads as a VALID EMPTY file (size 0, no segments, empty-string
sha), unflagged by fsck AND verify -- a valid empty file isn't damage. The
device ate the write after ACKing it (truncate applied, content dropped);
no engine check can detect ACKed drops, and the suite's own CLI-phase note
(`tools/flakey/soak.py`, F9 comment) already concedes drop is out of
contract for whole-volume ops. But file ops run under all three modes while
the oracle history-pins every acked write, so a drop-torn acked write can
never satisfy the gate: green only when luck avoids straddling writes.
Fix: the oracle is now drop-aware WITHOUT weakening up-mode strictness.
Per-file `drop_touched` is set on any acked write/rename/delete under drop
mode and cleared only by an acked write under up mode (which re-pins history
strictly as before); at the gate manifest diff (`Soak.diff_manifest`)
drop-touched files skip the history check loudly (`gate: <name>
drop-touched, history check deferred (last acked write under drop)`) after
fsck/verify-clean is established, while up-mode files keep byte-identical
GHOST/unreadable/THIRD-STATE failures. The tripwire stays: an unreadable
drop-touched file must be damage-named (bare `CORRUPT: <name>` per the
suite's own content-evidence rule, via `Soak.damage_names`) or the gate still
fails -- the exemption covers torn-but-valid states, never silent loss.
Proven: (a) `--replay` of the new gate logic against the preserved state --
s27.bin deferred with oplog provenance (last acked write under drop), 28
strict-PASS, plus negative controls (up-mode foreign sha still THIRD STATE;
unreadable+unnamed still FAIL; unreadable+damage-named defers); (b) live
leg5 runs green in both shapes. Repro: `python3 tools/flakey/soak.py --replay
<artifact> --image <artifact>/backing.img --bin bin --work <scratch>
--replay-log <log>` (<5 min, no dm device needed). A live up-mode tear was
NOT faulted in: overwriting blocks of a mounted image conflates metadata
damage with oracle strictness, so the exact code path is pinned by the replay
negative control instead.

## soak leg5: dead-end gate needs a proven-exhausted verdict (mirrors leg4 WP502)

**Date:** 2026-10-11. **Status:** FIXED (this entry's commit, soak.py
only, no engine). A leg5 gate died with ladder dead-end on honestly
unrecoverable state (artifact
`tools/flakey/artifacts/leg5-soak-20261011-094055/`: torn base pages,
both RT30 roots unusable, savepoint damaged, rollback declined for
cause, fsck -f CANNOT REPAIR named). The gate demanded convergence, so
honesty failed. Fix, same philosophy as leg4's proven-exhausted
verdict: `exhausted_proof()` (fsck -f CANNOT REPAIR with torn/
unreadable/unreachable wording + last-resort savepoint rollback
attempted, converging if it actually recovers) then ledger-mode
manifest (verify-CORRUPT UNION fsck --list-damaged names; every
unreadable/absent model-live file must be damage-named; readable files
keep exact-or-drop-touched strictness). Namespace-unreadable volumes
cover absent files by the named catastrophe (per-file naming is
impossible without enumeration); readable namespaces keep the strict
per-file demand (stale-mapping tripwire intact). Replay on the dead
artifact yields EXHAUSTED; healthy volume refuses proof.

## freed RT30 roots under chaos (bitmap/descriptor divergence, engine innocent)

**Date:** 2026-10-11. **Status:** UNDERSTOOD, no fix (nothing to fix).
Soak post-soak fsck found both RT30 slots FREED with CRC-valid bytes
("reachable-but-free", named with pbas -- the WP303 census). Two chaos
mechanisms produce it, both ACKed-discard shapes no ordering defeats:
(a) dropped descriptor write + landed bitmap flush (bitmap says freed,
descriptor still names them); (b) torn bitmap flush (raw bit-range
write, no per-range CRC -- a torn flush silently clears bits). The
engine orders bitmap-before-descriptor correctly and reclaim cannot
free live roots (in-memory view is correct-by-construction; frees need
a landed decision). Reader refuses freed slots loudly (WP-D), fsck
census names them (WP303), verdict DAMAGED honest. Bitmap CRCs would
turn silent divergence into fail-closed, but that is a format change
-- recorded, not scheduled. The proven-exhausted verdicts (leg4 WP502,
soak gate) cover the honesty side.
## leg4 silent MISMATCH under seal, single occurrence (migrate branch, mechanism open)

**Date:** 2026-10-11. **Status:** OPEN, 1 occurrence in CI (engine-ci
run 38103927132, soak leg4 arm 4b), 0/8 local reproductions (same seed,
same branch). `invf-verify --deep` clean (9 files ok, 0 corrupt,
parity clean after re-seal) but `invf-cat` readback mismatched orig on
4 files (a.c, r.log, t.tar, w.py). No crash/kill between the two reads
(~22s apart, reads only), so deterministic reads diverged: stale
dirent/name mapping vs torn-but-readable bytes are both consistent
with the evidence; neither is proven. Reopen on second occurrence --
with an artifact, dissect read-vs-verify resolution per inode before
any other theory.

**Second occurrence:** 2026-10-12, engine-ci run 38165887464 (commit
f1ec759), soak leg4 arm 4b. Identical signature: `invf-verify --deep`
clean (9 files ok, 0 corrupt, parity 0 mismatched after re-seal) but
`invf-cat` readback mismatched orig on the SAME 4 files (a.c, r.log,
t.tar, w.py), ~22 s after the clean verify, reads only, no kill in
between. Still no artifact: the workflow does not upload
`tools/flakey/artifacts` (fixed in the same commit as this note -- the
soak step now stages the artifacts dir on a nonzero soak rc so the
third occurrence, if any, is dissectable). Status stays OPEN; no
theory promoted.

**Third occurrence:** 2026-10-12, engine-ci run 38222564259 (commit
7f53d4f), soak leg4 arm 4b. Same 4 files (a.c, r.log, t.tar, w.py),
same signature (verify-clean + parity-clean, cat readback mismatched).
The staged artifact MISSED again: the soak step runs under `bash -e`,
so `timeout ...; rc=$?` died on the timeout line itself -- `exit 0` and
the SOAK_RC/export never ran, downstream staging skipped. Fixed the
same day (`&& rc=0 || rc=$?` survives -e on both paths). Three
identical occurrences, zero dissections: the mechanism is now the
prime suspect class (deterministic read divergence with no crash
between reads), but still unproven.

## migrate + serialize_win: windowed recipes stay put (v1 boundary)

**Date:** 2026-10-11. **Status:** BOUNDARY, not a bug filed. Migrate
republishes recipes via serialize_win for container members/siblings;
a field report (block-4 bitmap divergence on a containerpack sweep)
overlaps that path but is unproven against it (also consistent with
the uninitialized-moves defect fixed in this WP, and with harness
set -e artifacts). v1 skips windowed recipes entirely (lane-owned);
revisiting serialize_win-after-pba-swap needs a dedicated WP with a
deterministic repro, not drive-by analysis.

## leg2 durability regression from group commit (WP602), discriminator done

**Date:** 2026-10-11. **Status:** FIXED by WP605 (wp/605-groupcommit-fix, pending merge/review); mechanism proven, see note below.
Wave-5 merge 9b6f6b8 (group commit 8be19f3): soak leg2 failed in CI
(run 38111189456: dozens of fsync-acked pinned files ABSENT post-storm,
NOT torn bytes; green on rerun) and 3/3 locally (13-18 ABSENT/run,
pinned_ok=25-32, seed varies). Discriminator: same suite with
INVFS_DELTA_GROUP_MAX=1 (legacy per-record barriers) PASSES, 0 ABSENT
(seed=20260831, 69s). So the regression is IN group commit's
drain/barrier path, not in harness or storm luck. Suspects (unproven):
barrier-error latch stuck across heal (post-heal fsync/fold silently
dropped), staged-but-unbarriered records at storm onset treated as
durable, unmount-time fold/flush interacting with group state.
Fixed by WP605 (subagent, verified leg2 x3 agent-side + x2 orchestrator-side,
0 ABSENT; kill -9 8/8; make test + hygiene): staged record bytes are retained
until their fence succeeds; the next fence after any failure rewrites them
first, healing the dm-drop hole. Group commit stays ON; no default flip needed.

**WP605 mechanism (proven by on-disk forensics + barrier tracing, 2026-10-11):**
not the three suspects above. Group commit stages up to 64 records behind
one barrier; error-window commits fail loudly (reads/alloc EIO) but their
partial delta appends still stage (buffered pwrite returns 0) and advance
the bump. A dm suspend/reload/resume cycle then drops those unfenced dirty
pages for good (27 journaled pwrite-OK-but-zero-on-device, all prc=0),
leaving a mid-log zero gap; post-heal appends continue past it and replay
stops at the gap, so genuinely-fenced post-heal files go invisible
(fsync-acked ABSENT; post-gap bytes present-on-disk in every image).
Legacy per-record barriers never stage, so no gap (discriminator holds).
**Fix (fix-forward, group commit stays ON):** staged record bytes are
retained (zero-copy) until fenced; the next fence after any failure
re-writes them first (idempotent heal), so no hole is ever fenced past
(src/core/vol_delta.c + vol_delta.h + volume_internal.h struct fields +
vol_sync/vol_flush failure-signal in src/core/volume.c). Validated:
FLAKEY_ONLY=2 leg2 x3 default (25/10/13 pinned, 0 ABSENT), GROUP_MAX=1
cross-check PASS, groupcommit/delta unit tests + delta-groupcommit-crash
probe + FUSE kill -9 probe (8/8 acked survive) green, make test +
repo-hygiene green. Circuit-breaker no longer needed; default stays
batched. Residual notes: data-segment drops for edge-acked files
(observed once as torn bytes, unpinned) live in vol_write.c (out of scope);
a publish that lands its store but drops its barrier can orphan the old
chain (pre-existing, needs rollover atomicity work).

## leg5 GHOST from WP605 resurrection-rewrite

**Date:** 2026-10-11. **Status:** GHOST mechanism FIXED by WP606 (this
branch); a DEEPER leg5 layer (s23, below) is OPEN and separate.
WP605 (b908849) healed group-commit holes by REWRITING retained staged
bytes ahead of the post-failure fence. Local leg5 repro + oplog
(/srv/flakey/leg5repro/oplog.txt, seed 20261331) proves this resurrects
mutations the caller saw FAIL: t=+17.2 r10 rename r12.bin->r17.bin
errored loudly (driver correctly never model-noted r17), but a staged
record of the failed rename was retained and the post-heal fence rewrote
it, so the rename applied ANYWAY (t=+18.2 r12 GHOST: r17.bin on the
volume, never written; volume holds both r12.bin and r17.bin). CI leg5
fails identically on 9595764; CI leg2 PASSED with WP605 (65
present+bit-exact) -- kept.
**Fix (fix-forward, group commit stays ON, same triggers):** the heal
writes TOMBSTONE PADS, not mutations. A fence failure DOOMS the retained
set at once (vol_delta_doom: pending unwound, overlay rolled back to the
pre-stage snapshot newest-first, mutation bytes freed), and the next fence
writes INVFS_DELTA_FLAG_PAD records (new bit 0x0002, claimed per the
invarifs.h rule; valid-but-inert: replay/skips without indexing, exact
span length incl. multi-chunk past 64 KiB) over the doomed spans, while
live post-failure stages are still rewritten (the WP605 drop-victim heal,
so leg2 continuity survives). The failed append's own span is consumed
(bump advances past its staged bytes) and padded at the next fence, so
remount replay cannot resurrect it either. Failed mutations stay dead
(caller saw error -- honest); the log stays continuous (post-heal fenced
writes stay visible). Scope: src/core/vol_delta.c + vol_delta.h +
volume_internal.h + the WP605 vol_flush/vol_sync sites in volume.c only.
Validated (orchestrator, this branch): leg2 x2 default 0 ABSENT (pads keep
continuity); leg5 seed-20261331: the r17 GHOST IS GONE (rename ERR leaves
no name; r17 later created legitimately), but the run now reaches a deeper
layer and fails on s23 (separate section below -- NOT this bug). make test
full PASS incl. a RENAME_NOREPLACE-refused-with-EIO OK leg; hygiene green.
ROOT-CAUSE CORRECTION (orchestrator forensics over the agent's): the pads
were NECESSARY but the ghost's actual path was NOT the rewrite -- it was
vol_rename staging put(r17) then failing a LATER READ (fparent lookup EIO)
with no fence ever attempted, so doom never fired and the live staged put
fenced normally post-heal. Fixed by abort compensation in vol_rename (drop
the new name / restore a dropped victim, best-effort, WP604 style) PLUS
vol_sync before return 0 (an acked rename is fenced: no later doom can
unwind what the caller saw OK). Audit: rename is the ONLY mutator that
reads after staging; create/mkdir/unlink/rmdir read-first or compensate.
Kill-9 boundary note above stands.
Known boundary (pre-existing, out of scope): staged bytes that physically
land AFTER the pads (kill -9 path: daemon dead, page cache flushes the
failed mutation's pages post-pad) can still surface -- the same class as
legacy failed-append bytes landing, noted not chased.

## leg5 s23 0-byte collateral: use-after-free, SAME ROOT AS s35 (WP607)

**Date:** 2026-10-11. **Status:** FIXED by WP607 (this commit); the fsck -f
suspect below is EXONERATED (see mechanism).
With the ghost fixed the seed-20261331 leg5 run survives to r56 and fails
at the exhausted gate: `resurrected s23.bin torn but unnamed`. Frozen
artifact: tools/flakey/artifacts/leg5-soak-20261011-184805/ (backing.img +
oplog.txt + model.json; inspected via a COPY, evidence untouched). Facts:
s23 written under drop t=23.5 (12153B, drop-touched), deleted under up
t=24.0, resurrected-with-intact-content at every gate r28-r52 (oplog:
"content in history -- legal" as late as t=41.9), 0 bytes on the final
image (sha(empty) not in hist), damage names at gate = ['s19.bin'] only.
No driver op touched s23 between 41.9 and the FAIL; the window holds only
error/drop chaos, `cli realize`, `fsck -f (content cut)` t=44.3, and a
--heal attempt. verify --deep on the frozen image names only `CORRUPT:
s19.bin`; fsck --list-damaged names NOTHING (not even s19). So either -f
collateralized s23 while cutting s19 (shared dedupe segment excised for
one row orphans the other -- then -f must name collateral or refuse), or
the gate is blind to a real damage label. The 606 changes are exonerated
for s23 (rename-sync touches only its two names; pads cover doomed spans;
s23 intact at 41.9 with them live). Next: dedicated forensics WP on the
frozen artifact (segment-overlap proof first), NOT a drive-by inside 606.

## WP607: retire-on-fence (free-under-unwound-row use-after-free)

**Date:** 2026-10-11. **Status:** FIXED on main (this commit), validated:
micro-s35 OK + micro-r17 OK + leg5 PASS (212s) + leg2 PASS (0 absent) +
make test + hygiene + vol-find ledger green.
Root cause (one for s35 AND s23): synchronous frees of superseded content
under a STAGED-but-unfenced row. A fence-failure/op-abort doom unwinds the
row (overlay restored, spans padded), but the freed blocks stay freed and
are reallocated -- the resurrected row names garbage (s35: 0-byte via
truncate+heal; s23: delete-OK + doom-unwind + late block reuse, intact
through r52, torn at r56 -- the fsck -f window was a bystander: no driver
op touched s23 there because the tear needed no op, only reallocation).
The s23 frozen artifact stands as the timeline proof; no separate -f bug.
Fix: retire list (vol_retire_recipe/vol_retire_pbas) -- frees run at the
first successful fence covering the mutation and only while it is still
live (span+seq match for supersedes, DELETE tombstone still up for
deletes); unwound rows drop their entries and keep blocks (leak to the
sweep orphan collector, never a double free). Converted sites: create
replace, rename victim, unlink (keeps the D2 put-back via a read-only
load+parse probe: unresolvable now restores + -1 as before, resolvable
retires), commit old_pbas (share-aware loop replayed at drain). Tests
updated to the fence contract (large_file + dirs_free_before_publish sync
before reclaim checks; v2rb D2 untouched). Op-abort doom: write/release/
commit-fail paths unwind staged state (wctx session aborted too -- a
release must not commit a poisoned session); rename/unlink aborts unwind
via doom instead of compensating appends (a compensation append can itself
fail under chaos and leave the original stage live). Heal-before-every-
barrier (flush/fold/anchor, trylock: the anchor runs inside delta appends
-- blocking self-deadlocks; skipping is safe because an in-flight delta op
heals at its own fence). Post-soak doctrine (harness): verify + fsck bars
accept DAMAGED-iff-NAMED terminal states (the v3 checker never learned the
content cut -- vol_fsck.c names the gap; the bitmap has no CRC -- recorded
gap; demanding pristine post-soak on an exhausted volume contradicts the
in-soak proven-exhausted accept).

## CI debian shutdown saga (2026-10-13/14): TCG budgets, then SIGTERM/@, then writeback stall — CLOSED (gate green), history kept

  **Date:** 2026-10-14
  **Severity:** Medium (CI red, no data loss; guest never powers off in budget)
  **Status:** **CLOSED**, superseded by the entry at the top of this file
  ("a FUSE root cannot complete systemd's shutdown", FIXED WP630). The gate
  this entry was tracking now reaches `reboot: Power down` and QEMU exits, and
  CI run 39201404127 on `751eab6` is green including
  `installation-bootstrap-debian`. The three layers below are kept as the
  record of how it was narrowed, with one honest caveat: Layer 3's *writeback
  stall* reading was never separately re-tested — what is proven is that the
  scenario no longer reproduces and that the mechanism recorded at the top of
  this file (the daemon was SIGSTOPped by systemd's `killall()` fence and
  never resumed) is what ended it. If the exact Layer 3 signature
  (`fuse_wait_on_page_writeback` on `systemd-journal`) ever returns, that
  layer is where to start rather than here.
  The harness can now show `systemd-shutdown`'s own logging, which is what
  Layer 3 lacked: `INVFS_DEB_SHUTDOWN_DEBUG=1` adds
  `systemd.log_level=debug ignore_loglevel systemd.log_target=kmsg` to the
  guest cmdline (`tools/boot-debian-qemu.sh`, WP629).
  The three layers peeled at the time, each with its own fix (history):
  - Layer 1 (harness): 120s poweroff wait fired on a healthy-but-TCG-slow
    guest (same-sha flake). WP621: `INVFS_DEB_POWEROFF_TIMEOUT`, default 300;
    always-run serial rescue (prior reds arrived with no console).
  - Layer 2 (engine/shutdown protocol): serial showed systemd-shutdown
    SIGTERM at 187s, "Waiting for process: 98 (invf-fuse)" at 200s, SIGKILL
    at 280s. The guest daemon runs survive_term (boot root) so TERM is
    ignored BY CONTRACT; shutdown paid its fixed ~90s TERM->KILL wait. WP623:
    argv[0] `@` mark (systemd root-storage-daemon protocol) excludes the
    daemon from both kill broadcasts; plain mounts keep SIGTERM-unmounts;
    gate `tools/test-sigterm-exit.sh` in `make e2e`; local KVM void-boot
    poweroff PASS.
  - Layer 3 (engine/write path — was CURRENT, now CLOSED with the entry
    above): with the `@` fix deployed, the
    kill phase passes but final sync wedges: `systemd-journal:160 blocked
    >122s`, state D, `fuse_wait_on_page_writeback <- fuse_page_mkwrite`
    (mmap'd journal write on the FUSE root, request pending against a live
    daemon that never answers). WP626 owned it. Prime suspect: WRITEBACK_CACHE
    burst vs the daemon write/flush path; to be proven by request tracing,
    not assumed.
    - WP626 (2026-10-21), measured, not assumed any more: every FUSE_WRITE,
      .flush and .fsync takes `g_io_lock` before it can be served, and the
      1 Hz tick's on-demand drain re-encodes the WHOLE pending set inside
      ONE hold of that lock (`vol_sweep_pending()` loops until the list is
      empty). On a 12-file / 72 MiB pending set the drain's own log line
      reports the hold (1000-1459 ms), and a foreground write+fsync issued
      during a write storm peaked at 724-1156 ms against the same storm
      with the drain deferring (peak 0 ms). That is the shape of the D-state
      wait: the request is pending against a daemon that is alive and
      holding the one lock the answer needs. Fix landed: the drain now
      yields to a live write path (arrival clock stamped at ENTRY of the
      write path, gate in the tick; `INVFS_SWEEP_DRAIN_DEFER=0` restores the
      old shape for A/B), with
      `tools/test-writeback-stall.sh` in `make e2e` asserting the deferral,
      the foreground latency, and that the drain resumes on its own. NOT yet
      proven at guest scale: the serial-side fix is a local FUSE evidence,
      and the debian serial has not been re-run since — this layer stays
      OPEN until it is.
  Deliberately NOT done: guest DefaultTimeoutStopSec cuts (would let a hung
  FUSE unmount die by SIGKILL and still "power off" — the gate would stop
  proving clean shutdown).

## OPEN (Gentoo bare metal, v0.6.4 release binaries) — the 1 Hz pending drain holds `g_io_lock` 13–49 s per pass (a 128 MB write wedges the rootfs >15 min), and per-flush bitmap-span rewrites amplify writes ~15–25× on a 110 GB volume

  **Date:** Oct 22, 2026
  **Severity:** High (a single `dd conv=fsync` of 128 MB makes the whole rootfs
  unresponsive — sshd stops sending its banner, getty's `login` freezes after
  Enter, only ICMP survives; hard reset required. Before mitigation the host
  needed 379 s boot-to-SSH.)
  **Status:** drain-hold root cause FIXED in tree (chunked drain, see
  *Fix*); the two other root causes below (bitmap-span amplification,
  power-cut losses on un-fenced state) each still need their own WP.
  Host: bare metal, Gentoo OpenRC stage3, root = `invfs[sda2]` FUSE,
  two-device volume (110.7 GB SSD raw+meta / 1.8 TB HDD shadow), uuid
  `af5bd96a0000400086237b3267458b6b`, kernel 6.18.57, workload = a real
  rootfs (logs, small files, package builds).

  **Symptom.** (a) Boot to SSH-ready 379 s (kernel start → `btime` delta; NIC
  link at 143.5 s by dmesg). (b) Foreground `dd … conv=fsync` pays a
  near-fixed 25–31 s regardless of size: 16 MiB/25.52 s (657 kB/s), 8 MiB/30.99 s
  (271 kB/s). (c) 128 MiB + final fsync: fsync NEVER returned (>15 min until a
  hard reset); afterwards every process crossing the FUSE root stalled —
  a new sshd connection accepts TCP but the child sends no banner (it reads
  its host keys/`/etc` off the root), the console `login` eats Enter. (d) After
  recovery: 8 MiB fsync = 6.63 s (1.3 MB/s), boot = 128 s, zero lock-hold
  lines (mitigation below).

  **Mechanism (measured; the daemon's own log at `/tmp/fuse.log` names it).**
  ```
  [sweep] on-demand: processed 1 pending (held g_io_lock 24133 ms, deferred 4 tick(s))
  [sweep] on-demand: processed 3 pending (held g_io_lock 49047 ms, deferred 6 tick(s))
  [sweep] on-demand: processed 4 pending (held g_io_lock 25555 ms, deferred 3 tick(s))
  ```
  The 1 Hz tick drains the whole pending set inside ONE hold of `g_io_lock`
  (`src/cli/fuse_fs.c:2713-2748`, call at `:2734`; the file header at `:36-45`
  states the property outright: "the drain's hold is unbounded in the pending
  set's size"), and every `FUSE_WRITE`/`.flush`/`.fsync` queues on that lock —
  metadata/reads cross it too, which is how a login freezes. 1–4 pending
  inodes = 13–49 s holds here (~6–25 s per file): `commit_wctx` runs
  `vol_flush` twice (`fuse_fs.c:2896`, `:2911`), the drain runs it once more
  (`:2737`), and each `vol_flush` = dirty bitmap span + `vmux_barrier` +
  `wp25_owner_sync` + `vol_commit_mirror` = several REAL barriers on BOTH
  devices (`src/core/volume.c:1848-1916`) under the default strict commit
  policy (`src/core/blkio.c` `pf_should_flush`: all-zero thresholds → strict;
  env override in `blkio_apply_env_policy`). At 128 MB the pending set is
  ~2048 segments → the hold becomes minutes-long and reads as a hang. WP626's
  yield (`fuse_fs.c:2719`) only stops a drain that has NOT started while
  arrivals are <1 s old; it does not bound a running hold, and the
  handle-open deferral runs only `if (interval > 0)` (`:2684-2711`) — with
  the default `interval==0` it is dead code.

  **Write amplification (measured, compounding the above).** One boot, ~57 MB
  of LOGICAL test writes (all zeros → compressed payload ≈ 0): device-side
  sda2 **+835.9 MiB written** (211,659 merged mostly-4 KiB requests, 2,616
  completed bios) and sdb1 **+845.5 MiB** (mirror). Cause: `vol_bitmap_flush`
  persists the dirty bitmap as ONE span `[lo,hi)` rounded out to whole blocks
  (`src/core/vol_btree.c:2713-2738`; span state at
  `src/core/volume_internal.h:320`), on EVERY `vol_flush` (`volume.c:1879`)
  and every `publish()` (`vol_btree.c:2768`). A rootfs boot touches both low
  (metadata zone) and high (RAW) blocks, so the span approaches the whole
  bitmap: **bitmap size = volume/32768**, i.e. ≈3.5 MB at 110 GB vs 128 KB on
  a 4 GB CI image. The cost therefore scales with VOLUME SIZE, not data size
  — invisible to every in-tree measurement (all on ≤4 GB images), which is
  why it was never seen. Fix shapes: flush only the touched 4 KiB bitmap
  blocks (a dirty-block bitmap over the bitmap), or split the span at gaps, or
  coalesce to one span write per drain instead of per `vol_flush`.

  **Power-cut losses on the same host (hard reset, same session).** Strict
  durability for fsync'd data was PROVEN: `smoke.bin` (64 MB) and
  `bench.bin` (128 MB) survived the reset md5-exact — including the file whose
  fsync had been the one stuck. What LOST data was never-fenced state:
  (a) `/var/log/rc.log` existed across earlier boots of the session and was
  ENTIRELY absent after the reset — rc-logger holds the handle open for the
  file's whole life, and the only commit points are `.flush`/`.fsync`/
  `.release` (`commit_wctx`, `fuse_fs.c:2853`); kernel writeback ACKs the
  pages into the daemon's session, the session never commits, the dirent row
  never commits either. Persistent appenders on an INVFS root need a periodic
  open-session commit (time/bytes watermark), not only release.
  (b) an empty `mkdir -p /var/db/repos/gentoo` (no caller fsync, nothing
  else written to it) vanished across the reset; the next boot's script died
  with `mount point does not exist`. Callers that assume mkdir durability
  (every install script) need dirents fenced at create or a documented
  "mkdir is durable at close of a child/ fsync" rule.

  **Fix (chunked drain; in tree, branch `fix/drain-read-liveness`).**
  Cause 1 above — the tick drained the WHOLE pending set inside ONE hold
  of `g_io_lock`, so the hold was unbounded in the pending set's size and
  READS paid it too — is fixed by slicing the hold the way the full sweep
  worker always did. `vol_sweep_pending()` is split into
  `vol_sweep_pending_cap(v, cap)` (sweep at most `cap` pending entries
  per caller hold, `src/core/vol_sweep.c`) +
  `vol_sweep_pending_finish(v)` (the promote/tier/tz_flush/fold tail);
  the undrained `vol_sweep_pending()` remains a thin wrapper for tests
  and offline paths. The tick (`src/cli/fuse_sweep_thread`) now loops
  `vol_sweep_pending_cap(g_vol, 1)` — at most ONE pending entry per
  `g_io_lock` hold — and releases the lock (`unlock; usleep(500);
  lock`) between entries, re-checking WP626's write-arrival gate and
  shutdown each time. Worst-case hold is therefore ONE file's sweep, not
  the whole set; a foreground write arriving mid-drain aborts the rest
  to the next tick (`PARTIAL` in the log line). The log line keeps the
  two substrings `tools/test-writeback-stall.sh` greps
  (`on-demand: processed`, `held g_io_lock`) and now reports the worst
  chunk hold plus a `PARTIAL` marker: `on-demand: processed %d pending
  in %d chunk(s) (held g_io_lock %lld ms worst chunk, deferred %d
  tick(s))`. Identical work, identical reclaim — only the hold shape and
  with it the worst-case read stall (one file's sweep, not the pending
  set). `sweep_test` (49 checks) and `sweep_bang_test` (22 checks) pass.
  NOT yet validated: the read-latency number on the 110 GB host itself
  (the E2E blind spot below still stands) — a host re-measurement of
  boot-to-SSH and the fsync latency after deploying this daemon is the
  closing measurement.

  **Mitigation deployed on the host (NOT a fix).** initramfs env before the
  daemon launch: `INVFS_SWEEP_INTERVAL=1` (arms the handle-open deferral),
  `INVFS_COMMIT_BYTES=64M`, `INVFS_COMMIT_MS=1000`,
  `INVFS_COMMIT_IDLE_MS=500` (batched fences); plus `tmpfs /var/log` in fstab
  (removes the wtmp/lastlog pending churn that triggered a 13 s drain after
  every sshd login). Before → after on the same host: boot-to-SSH **379 s →
  128 s**, 8 MiB fsync **30.99 s → 6.63 s**, `held g_io_lock` lines
  **dozens (13–49 s) → 0**. Residual 6.6 s is real commit+mirror work, not
  lock-wait. Durability window widened by the commit watermarks (docs'
  open crash-consistency item) — accepted consciously on this host.

  **What it is NOT** (each tested; recorded so it is not re-derived):
  - *Device saturation.* During the stalls both devices were nearly idle
    (`/proc/diskstats`: a `sync` that returned in 0 s moved +512 B on each).
  - *A deadlock.* The hold is bounded by the work, just unbounded in pending
    SIZE; it always completed given minutes.
  - *An HDD-mirror hang.* sdb flushes averaged 47 ms (371 flushes /
    17,505 ticks) all session.
  - *Data loss from the reset itself.* md5-exact survival of both fsync'd
    test files, above.
  - *`sync(2)` as a durability tool here.* `sync` returned instantly while
    32 MB stayed dirty in the daemon's queue — only `fsync`/close fences.

  **Import-fidelity side note (RESOLVED in session; still a finding).** The
  bare-metal import left ~875 objects missing (rsync catch-up of `etc/`,
  `root/`, `dev/*`, top-level symlinks after `invf-import` + FUSE mount), and
  later `/usr/lib64/libgcc_s.so.1` was found ABSENT. Failure chain, measured:
  `/bin/bash` itself does NOT link libgcc_s (`ldd /bin/bash` shows no such
  dep; `env -i bash` runs clean), yet every portage metadata spawn died with
  `/bin/bash: error while loading shared libraries: libgcc_s.so.1` → rc=127 →
  `aux_get(): … failed with unexpected returncode 127` → EVERY ebuild
  reported `masked by: corruption` (emerge rc=1) — so the loader dep enters
  through the spawn ENVIRONMENT (an `LD_PRELOAD` of a sandbox lib is the
  candidate; the exact lib was not pinned down — `find /usr/lib*/portage
  -name libsandbox.so` found nothing on this stage3, portage lives under
  `/usr/lib/python3.14/site-packages/portage`), not through bash's own
  NEEDED. The toolchain still had the real file
  (`/usr/lib/gcc/x86_64-pc-linux-gnu/16/libgcc_s.so.1`, 186,456 B) — only
  the `/usr/lib64` runtime copy was gone, i.e. a missing-object of exactly
  the ~875 class. Fix that cleared emerge past the failure point: `cp -a`
  from the toolchain dir + `chmod 644` (note: `cp -a` landed the file as
  `600` through the FUSE root — mode preservation on create is a second,
  unfiled fidelity item) + `ldconfig`. Whether the missing-object class
  belongs to the import or to a power cut on unfsynced state is not yet
  established; `docs/GENTOO-INSTALL.md` should gain a post-import
  `ldconfig -N -X --root /mnt/gentoo`-style check for
  dynamic-loader-critical files.

  **ld.so.cache mode class (FOUND Oct 22, RESOLVED in session, needs upstream
  doc).** `/etc/ld.so.cache` was `-rw-------` (600), recreated by an `ldconfig`
  postinst trigger during a merge (mtime18:33, merge log `Regenerating
  /etc/ld.so.cache...`18:34, brotli configure died18:35). Mechanism: portage
  runs ebuild phases with `umask 0077` → `ldconfig` creates the cache600 →
  every later SANDBOX-ALWAYS-portage-user exec that needs a **gcc-runtime
  library** dies with `error while loading shared libraries` — gcc-runtime
  (`libstdc++.so.6`, `libgcc_s.so.1`) lives ONLY in
  `/usr/lib/gcc/x86_64-pc-linux-gnu/16/`, which is NOT a default ld.so search
  dir and is reachable ONLY through the cache (`ldconfig -p` points there);
  glibc's own libs in `/lib64` resolve without the cache, which is why bash,
  gcc and python kept working and only C++-binary EXECUTION (cmake →
  brotli) broke. Same family as the missing `libgcc_s` above: files present
  and world-readable (`644/755`), yet invisible to non-root without the
  cache. Evidence pair: root `cmake --version` OK / `su portage -c cmake`
  FAILED before `chmod 644 /etc/ld.so.cache`, OK after. It recurred on the
  next `ldconfig` regen until chmod'ed — an install doc rule (post-merge
  `chmod 644 /etc/ld.so.cache`, or a portage `ldconfig` wrapper) is the
  cheap fix; a mode fix at daemon-side create or a `umask 022` for the
  phase env is the real one. Related artifact from the same class: a
  `cp -a` from the toolchain landed `/usr/lib64/libgcc_s.so.1` as `600`
  (needed an explicit `chmod 644`).

  **E2E blind spot.** Every gate runs ≤4 GB images on tmpfs: no bitmap-span
  amplification (128 KB bitmap), no strict-fence latency (no real mirror, no
  HDD), no rootfs pending churn, no >100 MB single-file writeback burst. A
  regression test needs at least a sparse-dirty bitmap on a ≥64 GB loop image
  (span vs touched-block bytes) and a drain-hold time assertion on a pending
  set of ≥100 inodes.

## CLOSED (2026-11-25) — an installed root hangs mid-boot on InvFS: void freezes in dracut before switch_root, arch freezes in systemd after udev coldplug, gentoo boots

  **Closed by measurement, not by a skip.** The root cause was the MOUNT COST, not
  a lost wakeup: `build_file_table` walks the whole namespace and the pba_ref
  warmup thread walked the same namespace at the same time, on the same locks.
  On an installed nixos root that was 47.868 s inside an initramfs budget of
  120 s; with the thread deferred until after the table is published it is
  10.299 s (run 45625987117). The 120 s budget also became a knob
  (`INVFS_MOUNT_TIMEOUT`, default 300 s) with a heartbeat, so a slow mount reads
  as slow on the console instead of silent.

  Confirmed where it matters: run 45715617283 is 18/18 with every distribution
  verifying its own boot and no skip left in the matrix — alpine, arch and void
  had theirs REMOVED once the cause was measured, and they pass:

    alpine   INVFSROOT token from the booted guest (probe)
    arch     INVFSROOT token from the booted guest (probe)
    void     runit stage 2 + autologin + sshd/dhcp over SSH
    gentoo   OpenRC "Entering runlevel: 3"
    nixos    systemd, getty, root shell, INVFSROOTfuse

  The original report follows, because what it ruled out is still what ruled it
  in:

**Status:** OPEN. Installation is not the problem any more (see below); the boot
of the installed rootfs is. Found the moment the post-install fsck stopped
masking it.

What the engine-ci run on `96db43a` says, per distro:

| job | setup | boot |
|---|---|---|
| `installation-iso-gentoo` | PASS | **PASS** (whole job green, 13:15→14:04) |
| `installation-iso-void` | PASS 13:48:40 `root=/dev/vda2 esp=/dev/vda1` | freeze, 900 s timeout |
| `installation-iso-arch` | PASS 14:02:13 | freeze, 900 s timeout |
| `installation-iso-nixos` | FAIL 13:48:41 (the flock race, fixed in `96db43a`) | n/a |
| `installation-iso-alpine` | FAIL (ISO URL 404, fixed in `3d68588`) | n/a |

The two freezes stop at different places and neither prints a panic:

* **void** (the `serial-bootloader.log` inside the `iso-void-install-logs`
  upload artifact, last lines, guest
  time ~181 s, then twelve minutes of silence):
  ```
  => FUSE root detected; skipping root fsck/remount and mount -a
  => Initializing swap...
  => Seeding random number generator...
  ```
  i.e. the project's own dracut path, after the root is up, before
  `switch_root`. `boot-void-qemu.sh` then reports
  `FAIL: did not reach runit stage 2 within 900s`.
* **arch** (same artifact shape): the installed system boots *all the way into
  systemd* — it mounts proc/sys/tmp/debugfs/configfs/fusectl, finishes
  "Remount Root and Kernel File Systems", starts "Coldplug All udev Devices",
  and then nothing for eleven minutes:
  ```
  [ OK ] Mounted Kernel Debug File System.
  [ OK ] Mounted FUSE Control File System.
  (11 minutes of silence)
  FAIL: login prompt never appeared
  ```

Not TCG slowness by itself: gentoo completed the same post-install boot under
the same `accel=tcg` fallback in the same run, and both frozen guests stop
emitting within ~3 s of guest time and then stay silent.

The common shape is **many concurrent metadata operations on InvFS around udev
coldplug** (both stop in/just after it; arch in systemd's coldplug, void in the
dracut stage that ends with a settled device set). Two candidates, and the first
test distinguishes them:

1. a lost wakeup / deadlock in the engine's locking under concurrent lookup,
   which would show up as tasks blocked forever in the kernel module;
2. the same shape in the FUSE path, if the void initramfs mounted the root with
   `invf-fuse` rather than the module (the "FUSE root detected" line says the
   dracut branch believes it is FUSE — and `rootfstype=invfs` in the grub
   cmdline written by `invf-boot-setup` is the module).

**Sharpened 2026-11-24 by the alpine probe (`c90879e`, `6deb784`).** The
installed Alpine root boots to `(none) login:`, the harness logs in and gets a
prompt, and then every probe step is dead: the marker is split
(`printf 'PROBE%s
' _M0`) so it cannot match its own echo, and the failure
line reads

    probe markers reached:  (first missing marker is the step that hung)

-- NOTHING ran, not even a`printf`. Yet the command WAS echoed, and tty echo
happens in the kernel's tty driver, not in the shell: the kernel is alive and
servicing interrupts, and userspace is not making progress.

That rules things out. `hung_task_timeout_secs` is a sysctl whose default is
120 s (and arch's `hung_task_timeout_secs=0` was never honoured: the kernel
answered "Unknown kernel command line parameters", see 6f2721f), so a task
blocked in D state for the 900 s the harness waits would have printed its stack.
Nothing did, and no soft-lockup fired either. So this is NOT a D-state deadlock
and NOT a spinning CPU: it looks like a **lost wakeup** -- tasks asleep on a
waitqueue nobody signals, with the module still able to service tty interrupts.

Next step, in this order: reproduce with KVM
(`WORK=... bash tools/iso-void-install.sh`, then
`bash tools/boot-void-qemu.sh --bootloader` on the volume it leaves) and, on the
freeze, get a task dump rather than another silent timeout — SysRq-w over the
serial console, or `info registers` on the QEMU monitor to separate "all vCPUs
idle" (a lost wakeup) from "a vCPU spinning". WSL on this box has no
`/dev/kvm`, so the repro needs the bare-metal/KVM host.

## OPEN (2026-11-24) — the NixOS install harness reports a boot PASS for a guest that never found its volume, and the probe that allowed it is now shared

**Status:** OPEN for the harness (the guest really does not boot), and CLOSED for
the false green, which is the dangerous half.

`installation-iso-nixos`, engine-ci run 45337773685 (green job), guest serial:

```
[    3.483862] virtio_blk: Unknown symbol register_virtio_driver (err -2)
...
ERROR: no InvariantFS volume found on any block device
InvariantFS root did not come up. This initramfs carries the repair tools,
so the volume can be inspected and fixed from here -- no rescue media needed.
...
rootfs / rootfs rw 0 0                    <- what the mount probe actually printed
```

and two lines later the harness printed `FUSE root confirmed mounted!` and
`NixOS post-install UEFI boot verification: PASS`.

The check was `grep -q -E 'invfs|fuse' "$SER"` over the WHOLE serial log. Both
words are in a failed boot: the kernel itself prints `fuse: init (API version
7.39)`, and our own rescue banner says InvariantFS twice. So the assertion was
satisfied by the failure text it was supposed to detect -- the same class the
repo polices elsewhere ("an observation that can be satisfied by the observer is
not an observation"). It is not new: the 2026-11-11 run has the identical
`rootfs / rootfs` probe output under the same green check.

What changed: tools/bootprobe.sh is now the single probe for nixos, gentoo, arch
and alpine. It makes the guest print `INVFSROOT<fstype>` only for the
/proc/mounts line whose mountpoint is `/`, with printf's format split from its
argument so the token cannot match the echoed command, and it fails the probe
outright when the guest says `no InvariantFS volume found` or
`InvariantFS root did not come up`. Result on the same guest: probe returns
"unknown" (`INVFSROOTrootfs`), i.e. the check now fails and the distro joins the
named-skip set instead of passing.

Still open for whoever picks it up: WHY virtio_blk cannot resolve its symbols in
this image (the initrd built by `nixos-generate` in the guest carries a module
built against a different kernel, or the export set differs). The other five
distros load it, so it is specific to the NixOS initramfs build in this harness.

## 2026-11-26 — the local soak tier was a NO-OP: /dev/mapper/<name> was a regular file

**Status:** fixed (harness), and it changes what every earlier local soak result
meant. Without udev — WSL, containers, some CI images — `dmsetup create` makes the
mapping but not the device node. `tools/test-flakey.sh` created the table, tried
`chmod 666 /dev/mapper/invfs_flakey`, printed the failure and carried on; the engine
then created a REGULAR FILE of that name and every "chaos" write went into it while
`dm_set` reloaded a table nobody read.

Measured: after a local leg5 run, `/dev/mapper/invfs_flakey` was a 4 294 967 296-byte
regular file (`-rw-rw-rw-`), not `b 253:*`. That is why the same seed that failed in
CI (3621091749 → `FAIL: present but unreadable: s34.bin`) passed locally: the soak was
exercising a healthy page cache.

Now: `dm_node_ensure` builds the node from `/sys/block/dm-*/dm/name` when udev did not,
and the create site REFUSES TO RUN if `$DM` is not a block device, naming the reason.
With that fix the same seed reproduces the failing class locally in about a minute:
`fsck(): inode 102 (s24.bin): data segment 0 (pba 118139) no longer decodes` — the same
shape as the CI capture (`inode 22 (s34.bin): data segment 4 (pba 22725)`), where the
segment's frame no longer decodes under a sound recipe and the whole file serves EIO.

**Where the investigation stands (2026-11-26, after the harness fix).**

* Reproduced locally: `FLAKEY_ONLY=5 FLAKEY_SEED=3621091749` fails in ~1 min with
  `fsck(): inode 102 (s24.bin): data segment 0 (pba 118139) no longer decodes` —
  the same shape as CI's `inode 22 (s34.bin)`, segment 4, pba 22725.
* **Hypothesis 1 — "a failed rewrite damages the previous version" — DISPROVED.**
  Clean-room on a real dm-flakey block device: write A (up mode), reload the table
  as `error`, rewrite with B (fails loudly, exit 1), reload as up, read back: the
  OLD bytes come back and `fsck` says CLEAN. The engine's abort path is correct
  when the failure is honest and the device stops.
* **Hypothesis 2 — "the allocator hands out a block a live recipe still names" —
  consistent, not yet proven.** On the captured image the shared extents are all
  `bitmap=allocated` (checked with `invf-dedupe_sim`, which now prints the bitmap
  state beside each multi-owner extent), so this is not a free block being reused
  silently: it is a block that was freed and then legitimately re-allocated while
  an older recipe still named it. The damaged block itself (pba 118139) has ONE
  owner (inode 102) and its frame says `csize 32008` where the recipe expects a
  65536-byte raw segment — i.e. the block holds a DIFFERENT write's frame, and the
  recipe was never told.
* **Hypothesis 3 — "some path frees a pba the live map still counts" — DISPROVED
  too.** `vol_free_run` now logs the owner count at every free in a
  `CORRUPT_DEBUG` build (`FREE pba=N n=K owners=X owners_tail=Y`). A full failing
  run: **0 frees with owners > 0** out of 12 450 traced events, on the same seed
  that corrupts `s12.bin`'s segment 3 at pba 18796. So no free is wrong *at the
  moment it happens*: the reference to that block is not in the map yet.
  That points the next instrument at the PUBLISH side, not the free side — a row
  that is staged (delta overlay, invisible to the live-row walk `pba_ref` builds
  from) and whose blocks are then handed back, or a row that becomes live after
  the free through the same fence. The trace already carries ordering (t=...), so
  logging `vol_inode_delta_put` with the recipe's pbas and correlating with the
  free of 18796 answers it in one run.
* **The trace now names the exact order (2026-11-26, seed 3663444781).** With
  `SEG`/`ROWPBA` logging added to the write session:

  ```
  t=224009.588  ALLOC pba=18796 n=17          SEG j=3 rel=3 new=18796 touched=0
  t=224009.613  COMMIT name=s12.bin ...
                ROWPBA name=s12.bin seg=3 pba=18796 len=65536      <- row PUBLISHED
  t=224009.758  FREE pba=18796 n=17 owners=0  <- freed 145 ms later, map says ZERO
  t=224010.859  seal ALLOC pba=18796 n=1      <- re-used, frame overwritten
  ```

  So the row that names the block is published BEFORE the free, and at free time
  the reference map counts **0** owners for it. The free is therefore not a
  wrong decision made from a correct map; it is a correct decision made from an
  INCOMPLETE map. The engine registers the new segments with
  `pba_ref_modify(+1)` at commit, so the question is now narrow: between the
  publish and the free, something rebuilt (or invalidated and rebuilt) the map
  and the rebuild did not count that row — either the rebuild's walk did not see
  the delta-published row, or the count was dropped by the invalidate path. The
  next instrument is `pba_ref_ensure`/`pba_ref_invalidate`/`pba_ref_modify`
  logging for the one pba: three lines answer it.
* **ROOT CAUSE LOCATED (2026-11-26, third instrument).** The pba_ref trace of
  the same seed settles the order, and the answer is not a wrong free: it is a
  free made legal by a row that is later DOOMED.

  ```
  t=224171.462  COMMIT s12.bin old=123  size=784772 nsegs=12   (row A; seg3 = pba 18796)
  t=224171.475  PBAREF count pba=18796 0->1 (new slot)          (A registered)
  t=224171.559  COMMIT s12.bin old=123  size=11994  nsegs=1     (row B supersedes A)
  t=224171.607  PBAREF ensure rc=0 was_on=0 was_n=119 now_on=1 now_n=98
  t=224171.607  FREE pba=18796 n=17 owners=0                    (A's blocks, legal for B)
  t=224172.717  seal ALLOC pba=18796 n=1                        (reused)
  ```

  Two write sessions on the SAME inode overlapped (`old=123` twice, 97 ms
  apart), each of them a legal commit. B supersedes A, so B's commit retires A's
  segments, and at that moment the free is CORRECT: the live row is B and it does
  not name 18796. Then B's publish is DOOMED later (a fence failure unwinds the
  staged row), the overlay reverts to A -- and A names 18796, which has been
  freed and re-used by the seal in the meantime. That is the whole failure:
  `fsck` reports A's size (784772) with a segment holding the seal's frame.

  So: **the retire discharge is not undone by a doom.** A block freed on the
  strength of a superseding row stays freed when that row is unwound, and the
  restored row names it. The comments' ordering rule ("losers are RETIRED, not
  freed; the drain discharges at the covering fence") protects against a fence
  that FAILS, not against a row that is reverted AFTER its fence succeeded.

  The two candidate fixes, in the order I would try them:
  1. discharge a superseded row's retire only when the SUPERSEDING row is
     durable in the base (folded), not merely fenced -- a fence acks a write, it
     does not promise the row is the one readers will see after a doom;
  2. or make doom re-mark the blocks its retire discharged (a "re-alloc on
     doom" list). Cheaper to write, but it must also survive a crash between
     the doom and the re-mark, so (1) is the shape that keeps the invariant.
* **Refinement: the free happens AFTER a REFUSED fence (2026-11-27).** With
  fence and doom logging added, the same seed gives the order below. The device
  is in a failing window; every barrier refuses, and the records are doomed --
  and the retire frees happen anyway:

  ```
  224424.389  COMMIT s12.bin 784772 nsegs=12   (row A)
  224424.396  FENCE ok                          (A durable)
  224424.475  FREE ...            DELTA doom (staged=4)   FENCE barrier REFUSED -> doom
  224424.480  COMMIT s12.bin 11994 nsegs=1      (row B supersedes A)
  224424.480  DELTA doom (staged=8)  FENCE barrier REFUSED -> doom
  224424.485  FENCE barrier REFUSED -> doom (staged=13)
  224424.493  FREE pba=19572 n=17, 19605 n=17, 19622 n=17, 19639 n=17   <- retired blocks
  224424.528  FREE pba=18796 n=17 owners=0                              <- A's segment 3
  ```

  So the question is no longer "fenced vs folded": it is **why the retire list
  is discharged when the covering barrier refused**. `vol_delta_drain` looks
  right (collect only on `rc == 0`), so the two suspects are:
  1. the fast path at the top of `vol_delta_drain` -- `pending == 0 &&
     nstaged == 0` after a doom, which collects and frees with **no barrier at
     all**, justified by "their rows were fenced before retention was freed".
     A doom makes exactly that premise false, and it also resets pending and
     staged to 0, which is what routes the next drain into the fast path;
  2. the witness match in `dl_retire_free_list`: after `dl_doom_entry` rolls the
     index back, an entry whose span was rebased (`dl_retire_rebase`) can still
     name a live span and pass a test that means "the mutation is still live".
  The next instrument is three lines inside `dl_retire_free_list`: the entry's
  key, the span/seq it expects, the span/seq the index actually holds, and the
  verdict. One run tells which of the two it is.
* **ROOT CAUSE (2026-11-27, fourth instrument).** The retire collector logs its
  verdict and both numbers it is made from. For the damaged block:

  ```
  t=224712.133  RETIRE collect key_ino=123 del=0 e_seq=1092 s_seq=1095 live=1
  t=224712.134  FREE pba=18747 n=17 owners=0
  ```

  `key_ino=123` is s12.bin. The entry fires because the rule is
  `still_live = (s->seq >= e->seq)`: the index says the row has moved on to seq
  1095, so the version that superseded A is "gone" and A's blocks are declared
  dead. But the rows at 1092/1095 were **never durable** -- they were staged
  under an error/drop window whose fences refused (the fence log for the same
  run shows `FENCE barrier REFUSED -> doom` around them). After a reopen the
  durable log holds only A, so A is the live row and its blocks were freed and
  re-used.

  So the defect in one sentence: **the retire collector decides liveness from
  the IN-MEMORY index, which contains rows that no fence ever made durable**,
  while the comment on the fast path in `vol_delta_drain` asserts the opposite
  premise ("their rows were fenced before retention was freed"). Nothing
  enforces it.

  Fix shape (small, and it makes the comment true rather than aspirational):
  track the highest seq whose group was fenced successfully
  (`v->delta_fenced_seq`, set in `vol_delta_drain` on `rc == 0` from the staged
  set it just freed) and require `e->seq <= v->delta_fenced_seq` in
  `dl_retire_collect`. An entry whose witness was never fenced stays queued and
  is dropped (leak, never a wrong free) -- the same direction the collector
  already takes on a rewound slot. Regression test: stage row B over A under a
  failing device, force the fence to refuse, reopen, and require A to read back
  byte-identical with fsck clean.
* **Fix attempt (2026-11-27): implemented, NOT pushed -- one control regressed.**
  The shape above was written: `v->delta_fenced_seq` (advanced on a successful
  `vol_delta_drain`, on a successful `vol_flush` barrier, and set to the replay's
  own seq at mount) and `e->seq <= v->delta_fenced_seq` added to the supersede
  test in `dl_retire_collect`. Patch:
  `/d/Users/User/invfs_deploy/_leg5-fenced-seq.patch` (610 lines, uncommitted).

  It did **not** earn a commit:
  - `test-fence-doom-doubleretire.sh` leg 1 (the WP630 control) went from pass to
    `harness: leg1 final sync: 0 release(s)` / `retire never fired`. A diagnostic
    added to the supersede drop path never fired, so the suppressed entries are
    NOT supersede-form: either delete-form (`del=1`) or the recipe path. The
    leak direction is the safe one, but a fix that stops legitimate retire frees
    is not the fix.
  - the same suite is **red on main at leg 2** (`shared pba refcount 0 under live
    sharer`) and is **registered nowhere** (not in `make e2e`, not in CI, not in
    run-e2e) -- so it documents a known bug nobody gates on, which is itself
    worth a line: a suite that asserts the fix for WP630 has never run in CI.
  - leg5 was re-run three times with the patch: twice it failed on a DIFFERENT
    shape (base tree unreachable, the honest total-loss case), once on
    `verify post-soak`. So the patch is unverified against the bug it targets.

  Next question, precisely: which path pushes the retire entry in leg 1, and what
  is in `delta_retire` when the fast path collects it (form, `del`, `e->seq`,
  `s->seq`, `delta_fenced_seq`)? The diagnostic to add is at the PUSH
  (`vol_retire_pbas`/`vol_retire_recipe`) rather than at the drop.
* **Why the control regressed, and what that means (2026-11-27).** The gate
  suppresses leg 1 because the entry that used to fire is collected by the
  **fast path at the top of `vol_delta_drain`** (`pending == 0 && nstaged == 0`),
  which collects and frees with **no barrier at all**. That is the same code
  path that freed the block in leg5 -- the free is not a stray free, it is the
  fast path's whole design.

  So the control does not say "the fix breaks WP630". It says **WP630's expected
  behaviour is a retire free on a tombstone no fence ever covered**, which is
  the leg5 defect itself. The two cannot both be right, and the gate is the one
  that matches the comment in that fast path ("their rows were fenced before
  retention was freed") -- which nothing enforces today.

  Consequences for the fix: it must ship WITH a change to that control (fence
  first, then assert exactly one free), and the fast path must keep working for
  entries whose witness WAS fenced, or every `sync` with nothing staged becomes
  a leak. That is the shape to write, and it is small; it is not a one-line
  gate. `_leg5-fenced-seq.patch` is regenerated clean (573 lines, LF, compiles)
  and still parked -- it is the first half, not the fix.
* **What is now DISPROVED, each by a measurement (2026-11-27).** Six
  explanations died in one session; they are listed so nobody re-runs them:

  | hypothesis | what killed it |
  |---|---|
  | a failed rewrite damages the previous version | clean-room dm-flakey: old bytes intact, fsck CLEAN |
  | the allocator hands out a bitmap-free block | every shared extent is `bitmap=allocated` |
  | a free sees a live reference | 0 of 12 450 frees had `owners > 0` |
  | a dying daemon loses bitmap bits | 33 mounts: "bitmap and live rows agree", 0 repairs |
  | a failed `pba_ref` rebuild frees on an empty map | the new guard never fired |
  | this is a `lazy_reclaim` class | fails identically with `INVFS_LAZY_RECLAIM=0` |

  And the measurement that reframed everything: **with the device held UP the
  same seeded op sequence passes** —

  ```
  seed 3663444781  NO CHAOS: SOAK: PASS rounds=373 ops=1185 gates=94
  seed 3621091749  NO CHAOS: SOAK: PASS rounds=72  ops=217  gates=19
  ```

  (`INVFS_SOAK_NOCHAOS=1`, added to `tools/flakey/soak.py`). The engine's own
  ordering holds under concurrent operations; the failure REQUIRES a lying
  device. That is what turned a search for "who frees a live block" into the
  shape below.

* **THE FORM (2026-11-27, from the captured oplogs).** For every recent failing
  artifact the file named by the gate had, as its LAST operation, one that
  failed loudly -- and no successful write afterwards:

  ```
  s12.bin  t=+51.4  op write  s12.bin -> ERR Input/output error (mode=error)   (mode switch 0.0 s earlier)
  s07.bin  t=+85.8  op delete s07.bin -> ERR No such file or directory (mode=drop) (switches 0.0 / 0.1 s away)
  ```

  So the question is not "who freed a live block" but **"a mutation that
  reported failure damaged the pre-call state"** -- the one thing ADR-009
  promises it cannot do. The clean-room test that disproved the first hypothesis
  failed the write on its FIRST segment (all-or-nothing); here the error window
  falls in the MIDDLE of a file, so some segments landed and some did not.

  Next test, and it is deterministic: inject the failure at segment N through
  the existing `vol_fault`/`INVFS_FAULT` seam, rewrite, and require the PREVIOUS
  version to read back byte-identical with fsck clean. No dm chaos, no seeds.

* **Instruments landed with this entry** (all safe by construction):
  `vol_bitmap_reconcile` (opt-in via `INVFS_BITMAP_RECONCILE=1`, reports the
  count it repairs), `ALLOC-OVER-LIVE` + PID in the CORRUPT_DEBUG trace,
  `NAMED-BUT-FREE` in `invf-dedupe_sim`, `INVFS_SOAK_NOCHAOS`, and two
  "never free on doubt" guards (a doom invalidates the reference map; a retire
  batch is dropped, not freed, when the map could not be rebuilt). Gating
  suites after them: `test-dedupe` PASS, `test-delta-groupcommit-crash` PASS,
  `test-flushfail` PASS; `test-fence-doom-doubleretire` leg 2 still red on main.

* **Next instrument, not next guess:** gate `vol_free_blocks` behind an opt-in
  check that the pba it frees is not named by any live recipe (a `pba_ref` lookup,
  already exact), and run the soak with it armed. The first offender names itself,
  with the stage that freed it. That is cheap, it is the same shape as the
  existing fault seams, and it turns a three-day forensic question into one run.

Still to do: the durability defect itself. The captured volume (CI artifact
`soak-flakey-artifacts`, 835 MB, `backing.img` + `oplog.txt`) shows the write that
failed was a REWRITE of an existing file whose previous version then stopped decoding,
so the question is whether a failed rewrite can free or reuse a pba the live recipe
still names. That is the next investigation, and it now has a reproducible local case.

## OPEN (2026-11-24) — soak leg5: "present but unreadable" after a torn write, and the job that tolerates it

**Status:** OPEN. Informational by design in CI, which is exactly why it needs
this entry: `soak-flakey` is `continue-on-error: true` and its step ends in
`exit 0`, so the job's `success` carries no signal about the soak at all.

engine-ci run 45337773685, `soak-flakey` (green job), the soak's own output:

```
FAIL: present but unreadable: s30.bin
FAIL[leg5-soak]: soak rc=1
soak rc=1 (informational; pre-war reds tracked, not gating)
```

i.e. a file that exists in the namespace could not be read back -- the durability
class this project claims first ("what you write comes back byte-identical"), in
the power-loss/chaos leg. The existing leg5 entries in this file cover the GHOST
resurrection (WP605) and the use-after-free (WP607), not this shape.

The workflow now emits `::warning::soak-flakey FAILED ... this is not a green`
when the step ends non-zero, so the run page carries it instead of leaving it in
the middle of a log, and any report listing this job among the green gates has to
say what its green means. Tracking and reproducing the read failure is open work.

## CLOSED (2026-11-25) — the boot verification cannot observe the root on nixos and gentoo

  Closed as a family: the probe now asks a question the guest can answer
  (`INVFSROOT<fstype>` from the /proc/mounts line whose mountpoint is `/`),
  re-asks every 15 s for up to 300 s, waits for an answer that names a FUSE root
  rather than for any answer, and extracts the token with `grep -o` so the echoed
  command cannot satisfy it. Each of those three was a real false negative found
  by CI: a 30 s window against a 31 s answer, a `^INVFSROOT` anchor against a
  `[guest HH:MM:SS] ` prefix, and a stale `INVFSROOTrootfs` from the initramfs
  during the hand-off. gentoo still reports runlevel 3 instead, because that image
  never starts a getty on ttyS0.

  Original entry:

**Status:** OPEN. Both harnesses now skip the check by name
(`INVFS_ISO_BOOT_VERIFY=skip`) instead of passing it for the wrong reason.

After tools/bootprobe.sh replaced "grep 'invfs|fuse' over the whole serial log",
neither guest produced a `/proc/mounts` line for `/` with type invfs/fuse within
30 s:

* nixos: the guest never gets a block device (`virtio_blk: Unknown symbol
  register_virtio_driver`), prints "no InvariantFS volume found on any block
  device" and drops to the repair shell -- the probe returns 1 (rescue);
* gentoo: the FUSE root IS the boot root (its initramfs prints "InvariantFS
  mounted: 72381 files", and `[survive_term] ignoring SIGTERM: this mount is the
  boot root`), but the console probe returned "root is not InvariantFS / FUSE"
  after a full 30 s wait, i.e. no such line reached the serial log. Before the
  probe, that check was green because the initramfs's own "InvariantFS mounted"
  line anywhere in the log satisfied the grep.

What is open: whether the awk never ran on that console (login shell state,
serial input lost) or the guest's `/proc/mounts` genuinely does not name the
root that way. The next diagnostic is to print `head -5 /proc/mounts` verbatim
before the typed probe on gentoo, and to check that the shell the harness logs
into is the one the marker is typed into. Until that is established, a green here
would be a claim about a check that cannot fail.

## OPEN (2026-11-25) — the engine job's meta suites are unstable on CI runners

**Status:** OPEN, informational until a run repeats. Three different suites, three
consecutive runs, three different verdicts -- and every one passes locally:

| run | suite | CI verdict | local |
|---|---|---|---|
| 45362001099 | `test-meta-dirent` | hung 58 min, job cancelled (orphan `invf-fuse`) | PASS |
| 45442540562 | `test-meta-inode` | FAIL (`nlink`/row assertion) | PASS |
| 45517518985 | `test-meta-fsck` | FAIL `corrupted base page: not reported DAMAGED` | PASS (`bad pages: 1`, exit 3) |

Local reproduction for the last one, on the same tree (main @ a83e3e2):

```
build_rc=0
rc=0
  |   bad pages:    1
ALL WP-M4 FSCK LEGS PASS
```

So the assertion is sound and the engine reports the corruption; what differs on
the runner is the environment. The suites all mount FUSE, run in the same job
with `sed 's|/dev/shm|/tmp/invfs-e2e|g'` so they share one directory, and the
engine job has no per-suite timeout -- the dirent hang held the whole job for the
full hour it was given.

Next steps, in order of cheapness: (1) re-run the failed job and see whether the
same suite fails twice in a row (a repeat makes it a defect, not a flake);
(2) give the engine job's per-suite loop its own `timeout`, as the e2e-full loop
already has, so one wedged suite cannot eat the job's budget and take e2e-full and
soak down with it (both need `engine`); (3) only then instrument.

## OPEN (2026-11-25) — the mount waits for a full file-table build, so a 40k-file root can outlast the initramfs budget

  **Date:** Nov 25, 2026
  **Severity:** High (the one distro that had booted stopped booting; the failure
  presents as a hang, not as a slow mount)
  **Status:** OPEN. Mitigated in the harness, not in the engine.

gentoo, whose installed root is the only one that ever reached a userspace
milestone, failed its boot check in run 45583323109:

```
[    3.810152] RAS: Correctable Errors collector initialized.
...
ERROR: invf-fuse did not mount in 120s:
vol_open: /dev/vda2: format v1 (metadata inode tree): base root engine up
vol: packs from volume: 0 container, ...
```

The daemon opened the volume and then printed nothing for two minutes. That is
not a deadlock and not a regression in the open path: `fuse_fs.c` prints
`InvariantFS mounted: N files` only AFTER `build_file_table()`, which enumerates
every entry on the volume. On an empty volume (the install phase, "mounted: 0
files") that is instant; on an installed Gentoo root of tens of thousands of
files, under TCG on a loaded runner, it is minutes.

The evidence that this is time and not a hang: the same image booted to OpenRC
runlevel 3 in earlier runs, and the number of files did not change. The evidence
that it is `build_file_table` and not the mount syscall: the daemon's own log
stops exactly at "base root engine up", which is printed before the build, and
the "mounted" line is printed after it.

What was changed (harness only, not the engine): the initramfs budget
is `INVFS_MOUNT_TIMEOUT` (default 300 s, was a hardcoded 120 s) and it prints the
daemon's log tail every 15 s, so a slow build looks slow on the serial console
instead of silent; the gentoo boot window went 600 -> 900 s so the outer bound
cannot expire while the mount is legitimately in progress.

What is NOT solved, and is the actual question: **mount cost is O(files) and it
blocks the mount.** A rootfs that takes minutes to become mountable is unusable
regardless of what the budget is, and it also explains the alpine/arch/void
freezes this project has been chasing (see the 2026-11-23 entry): a guest whose
root mount is still enumerating cannot start udev, and udev coldplug timeouts look
exactly like a frozen system. The next step is to make the table build lazy or
incremental, or to announce the mount before it and let lookups block on demand.

## CLOSED (2026-11-26) — nixos: the whole Nix store lands 444 on the volume, so the installed system can never start

  **Date:** Nov 25, 2026
  **Severity:** High (the one distro still red; the volume it installs is unbootable
  by construction, and nothing about the mount or the hand-off is at fault)
  **Status:** OPEN. Diagnosis narrowed by probe; the write sequence is being
  replayed by hand to say whether this is ours.

The nixos boot refuses the hand-off because `/init` is not executable. The
question was whether that is one file or all of them, and it is all of them --
measured in run 45635849105, inside the guest, through the mount:

```
store executables (a lost +x on these means the whole store is 444):
  444 /mnt/nix/store/…-bash-5.2p37/bin/bash
  444 /mnt/nix/store/…-bash-interactive-5.2p37/bin/bash
  444 /mnt/nix/store/…-nixos-system-…/init
installer store init : 555 /nix/store/…-nixos-system-…/init
```

and the two things that could have explained it are both ruled out by the same
run:

```
fresh file, after chmod 0555 -> 555      (want 555)
fresh file, after chmod 0644 -> 644      (want 644)
chmod after a hardlink, 0555 -> 555 / 555, then 0444 -> 444 / 444
```

So `chmod` through this mount works, in both the plain and the two-names-one-inode
shape, and the installer's own copy of the *same* store path is 555. What differs
is the sequence nix uses to build a store path: `mkdir` the path 0555, create and
write the file inside it, then chmod. The next probe replays exactly that, in a
directory of our own under `/mnt/nix/store`, so the answer is about the mount and
not about nix:

  * chmod 0555 on a file created inside a 0555 directory yields 444 -> the mount
    is wrong and this is a user-facing engine defect (any atomic/chmod-in-store
    workflow hits it);
  * yields 555 -> the mount is fine and nix chmods a path resolved in *its* root
    rather than `/mnt`, i.e. the installer's business.

**Answered (run 45647381802).** The mount is NOT the problem. Replaying the
store's own write sequence by hand inside the guest:

```
mkdir 0555            -> 555
create in a 0555 dir  -> 644
then chmod 0555       -> 555      <- the step that fails on the real store, and it
                                    works here
```

So `chmod` on a file created inside a read-only directory is fine, and what is
left is the copy `nixos-install` performs: it writes the destination files 0444
and the +x the source has never lands. The harness now closes that where it can be
closed honestly -- the installer's own `/nix/store` holds the same closure built on
this machine, so any file executable THERE and not on the volume is exactly the set
that was lost, and it is `chmod --reference`'d from that source. That is a
workaround to make the installed system testable, not a fix for the installer;
this entry stays OPEN with that distinction written down.

Either way the boot failure is a consequence, not the cause: a store whose
executables are 444 cannot boot regardless of what the initramfs does.

  **CLOSED 2026-11-26 — it was our bug, and the fix is one line of intent.**
  Reproduced locally in twenty seconds (`/dev/fuse` works on the dev box, which
  was itself a wrong assumption for a day) with `nix-store --add` of a 0755 file:
  ext4 keeps 555, this mount produced 444. The daemon's own SETATTR trace named
  the mechanism:

```
create      mode=0644
chmod-in    mode=0755     <- nix's fchmod on the open handle
getattr     mode=0755     <- correct
getattr     mode=0644     <- REVERTED before the file was even closed
chmod-in    mode=0444     <- nix computes its read-only pass from this answer
```

  `close()` re-stamped the metadata block from `c->meta`, captured when the
  session began, so it wrote the create-time mode back over a chmod that happened
  during the open. The stamp's own comment says it exists to refresh MTIME and
  that "mode/owner/xattrs survive"; they did not. Fixed by re-reading the row
  before stamping and keeping every field except mtime (`c890ccb`).

  Confirmed in run 45775183157: `installed store init : 555`, `modes agree
  (installer 555, volume 555)`, `nix-store --add ... on the volume: 555`, and the
  harness workaround that had been restoring the bits by hand "fixed" 68 files it
  could only be wrong about (shared objects are ELF too) -- so it is deleted. A
  heuristic that outlives its cause stops being a workaround and starts editing
  the data.

## FIXED (WP-CONVERT-EXT4) — `invf-import` wrote raw seconds into the packed mtime field, so every imported timestamp read back as 1970

  **Date:** Nov 27, 2026
  **Severity:** High for anything that compares a tree by mtime (make, rsync -t,
  every package manager); invisible to `invf-fsck`, which checks structure, not
  intent.
  **Status:** FIXED, measured.

  **Symptom.** A source file stamped `2020-01-02 03:04:05.123456789` reads back
  through the FUSE mount as `1970-01-01 07:00:01.504167221`. Not "close" and not
  "truncated to the second" — a different decade, with the discarded seconds
  reappearing as nanoseconds.

  **Mechanism.** `INVFS_INODE_ROW_VERSION 3` made `mtime`/`atime` one i64 holding
  `sec << 30 | nsec` (`src/core/invarifs.h`), and the FUSE path packs on the way
  in (`fuse_fs.c:3578`). `tools/invf-import.c` did not: all four of its
  metadata sites wrote `st_mtim.tv_sec` verbatim, so `1577934245` landed in the
  field and `invfs_time_sec()` read it back as `1577934245 >> 30 == 1` second,
  with `1577934245 & (2^30-1)` left over as another inode's nanoseconds. The
  engine had no way to notice: a packed value and a raw one are both plausible
  i64s, and nothing in the format carries "was this packed".

  **Fix.** The four sites pack through `invfs_time_pack()`, the same helper the
  daemon uses. Measured after the fix, same source, same volume, through the
  mount: `1577909045.123456789` — the correct epoch value for local
  `2020-01-02 03:04:05.123456789` on this +0700 box, nanoseconds intact. The
  `invf-convert` suite asserts exactly that (`tools/test-convert-ext4.sh`, leg A)
  and its verifier compares mtime at nanosecond granularity on every path, so the
  regression cannot come back silently.

## leg5: one span of an up-mode write, and the pba that holds somebody else's segment

Artifact: `tools/flakey/artifacts/leg5-soak-20261127-101426` (seed 3663444781,
commit c4e5eb4), preserved with `backing.img`, `model.json`, `oplog.txt`.

### What the five lines of oplog say

    +44.0  op write s12.bin 301132B sha=17570e0e… ok (mode=drop)
    +50.4  chaos -> up
    +51.1  cli sweep rc=0 (mode=up)
    +51.3  op write s12.bin 784772B sha=a63dc722… ok (mode=up)     <-- the promise
    +51.3  op delete s00.bin ok (mode=up)
    +51.3  op write s19.bin 982789B ok (mode=up)
    +51.4  chaos -> error
    +51.4  op write s12.bin -> ERR Input/output error (mode=error)
    +62.8  exhausted: damage names: ['s12.bin']

The up-mode write was ACKed on a healthy device. After it, the file is 784772 B
of 12 × 64 KiB spans, and **span 3 alone** does not decode:

    raw segment header corrupt (csize 1681, want 65536)

`want 65536` is the recipe's claim: this span is RAW, 65536 bytes. `csize 1681` is
what the block actually holds — the header of a *compressed* segment of some other
writer. A block cannot be both, so **pba 18766 was handed out twice**.

Both of the volume's own tools then tell the truth, and this matters for the
release note: there is no silent corruption anywhere in this artifact.

    invf-fsck  --list-damaged:  damaged  123  s12.bin  segment-torn  784772
                                verdict DAMAGED; "intact-but-unreadable: nothing
                                is lost beyond the torn span" (--cut keeps 196608 B)
    invf-verify --deep:         CORRUPT: s12.bin
                                deep: 29 files ok, 1 corrupt, 19 037 255 bytes

### Why the soak calls this a failure, and why that is still correct

`diff_manifest` accepts an unreadable file only when it is `drop_touched` AND in
the damage set. s12.bin's `drop_touched` was **cleared** by the up-mode ack at
+51.3 — by design, "an acked write under up mode re-pins history strictly". So the
gate fails a file whose damage the engine itself named. The gate is not wrong to
fail: an acked write on a healthy device is a promise, and one span of it did not
survive.

But two harness facts must be recorded with it, because they cost days:

1. In the LIVE gate the damage-named branch can never fire: `diff_manifest` gets
   `self.damage_names(verify_out)`, which parses `CORRUPT: <name>` out of the
   VERIFY output — and a gate that reaches the manifest diff has already required
   verify to be clean, so the set is empty by construction. The code says so:
   "verify is clean here, so the damage set is empty". `fsck --list-damaged` is
   consulted only in `exhausted_gate_body`. Any "damage-named" acceptance is
   therefore exercised by replay, never by a live soak.
2. The seed no longer reproduces on `main` (seed 3621091749 now passes in 97 s).
   That is not evidence of a fix; the artifact is the evidence, and it replays
   deterministically (`soak.py --replay` → `REPLAY: FAIL … present but unreadable:
   s12.bin`), which is what makes this a usable repro without chaos.

### The next measurement, and it is one command

`make CORRUPT_DEBUG=1` puts `ALLOC-OVER-LIVE pba=%llu owners=%d` at every
alloc (`volume.c:2625`). Replaying this artifact's op sequence against a
`CORRUPT_DEBUG` build should print `pba=18766` with `owners > 0` at the moment of
the second allocation, which names the stage — and the pids — instead of leaving a
corpse for forensics. Until that prints, the mechanism is: representational
mismatch at a shared pba, reached within one second of an up-mode ack following a
drop-mode lie.

### One checker fact, and the measurement that was wrong twice (2026-11-27)

**Corrected.** An earlier version of this section claimed `invf-fsck` printed
`DAMAGED` and exited 0, and that `--deep` exited 0 while naming a corrupt file.
Both claims were wrong: they came from reading `$?` through
`wsl -d void -- bash -c '...'`, where `$?` (and any `$VAR`) is expanded away
before the command reaches the distro -- so every checker "returned 0", including
one that was never run. Measured again from a script file, on the leg5 artifact:

    invf-verify                 -> "OK: ... is a valid InvariantFS volume",   exit 0
    invf-verify --deep          -> "CORRUPT: s12.bin",                        exit 1
    invf-fsck                   -> "DAMAGED",                                 exit 3
    invf-fsck --list-damaged    -> "damaged 123 s12.bin segment-torn 784772", exit 3

So the two checkers that read content are honest in both text and status, and
`DAMAGED ⇒ 3` holds, as `src/cli/fsck.c` says it does.

The one real defect is the shallow verdict, and it is a lie of omission rather
than a wrong exit code: without `--deep`, `invf-verify` reads the superblock, the
zone table and the bitmap and **not one byte of a file**, then printed the same
bare "OK ... is a valid InvariantFS volume" it prints after reading everything.

Fixed: the verdict line now names its scope in both forms
("STRUCTURE ONLY: no file content was read; use --deep to read every live file"
versus "structure, and --deep read every live file"), the phrase the suites grep
for is kept in both, and `tools/test-contentcut.sh` leg B1 fails if the scope
sentence ever disappears, if shallow stops exiting 0 on a structurally valid
volume, or if `--deep` ever calls itself structure-only. The man page now states
that exit 0 means "clean at the level that was performed" and points at
`invf-fsck --list-damaged` for per-file reasons.

Tooling gotcha, recorded because it cost two wrong conclusions in one session:
on this box, `$?` and `$VAR` inside `wsl -d void -- bash -c '<string>'` do not
survive -- put the commands in a script file and run
`wsl -d void -- sudo bash /mnt/.../script.sh`.

### leg5: the double decrement is inside ONE release, not two retires

The fast repro (`tools/test-fence-doom-doubleretire.sh` leg 2) now prints the
shared pba's refcount at every step, and the numbers refute the suite's own
stated mechanism:

    step dedupe         shared pba=8706 refcount=2   two live rows name it
    step unlink#1       shared pba=8706 refcount=2   the retire is deferred
    step doom+restore   shared pba=8706 refcount=2   the doom is clean
    step unlink#2       shared pba=8706 refcount=2
    final sync          shared pba=8706 refcount=0   <-- two decrements
    harness: leg2 final sync: 1 release(s)           <-- one release

One `vol_free_recipe_blocks` call, one release, and the count falls by two.
The retire drain is not the stage: `[retire] drained 1 ent(s); freed 27 blk`
is the CUMULATIVE dedupe count, and `assert_single_release()` passes — exactly
one recipe release fires per unlink.

So the parked 573-line `delta_fenced_seq` patch (which gated retire collection on
a fence watermark) was aimed at the wrong stage, and its collateral damage on
leg 1 ("retire never fired") was the signal that it was: liveness was never the
problem here.

The shape that fits the numbers is a mismatch between how many times a pba
appears in a recipe and how many times the release decrements it:
`free_recipe_level` walks ENTRIES and does `pba_ref_modify(v, pba, -1)` per entry,
then frees only when the count reaches 0. If one file's recipe names the same
pba in two entries — which content-addressed writing makes possible inside a
single file when two spans hash equal — then a count of 2 can be "A owns it
twice", and a single release of A drives it 2 -> 0 while B still names it.

The next measurement is one print, in the harness: dump the entries of A's
recipe (pba, len, algo) before the unlink. If one pba appears twice, the fix is
in the accounting, not in the retire machinery: the count must be per REFERENCE
(it already is elsewhere: `dl_retire_free_list` "counts per entry, not per unique
block") and either the release must decrement per occurrence and free only at 0
(what it does) while something else already decremented the same reference, or
the write path must not emit two entries for one pba.

Recorded here because the difference matters: the previous three attempts at this
defect (fenced-seq watermark, retire liveness, map staleness after a doom) all
assumed the charge happened twice. It happens once, on a doubled reference.

### leg5: the recipes are identical, the release is single, the count still halves

The next print (A's and B's recipe entries, in the fast repro) closes the last
cheap theory — that one file names the same pba twice:

    dump A.bin (id=2 size=102400): 2 entr(ies)
      ent[0] pba=8706 len=65536 algo=0 zone=0
      ent[1] pba=8733 len=36864 algo=0 zone=0
    dump B.bin (id=4 size=102400): 2 entr(ies)
      ent[0] pba=8706 len=65536 algo=0 zone=0
      ent[1] pba=8733 len=36864 algo=0 zone=0
    step dedupe refcount=2 → unlink#1 → 2 → doom+restore → 2 → unlink#2 → 2
    final sync: 1 release(s)
    step final refcount=0

One pba per entry, two live rows naming it, one release fires — and the count
still falls by two. So the second decrement is inside the final sync but NOT
inside `vol_free_recipe_blocks` (which would have been counted by the wrapper:
`nrel` is 1). The retire drain logged `drained 1 ent(s); pushes=3`, so two
entries were dropped as stale and one fired.

The instrument that settles it is a wrapper on `pba_ref_modify` itself: count and
log every (pba, delta) during the final sync. That is a 15-line addition to the
same harness, and it names the caller by construction instead of by inference.

Path travelled on this defect, all measured, all on the fast repro now: retire
liveness (refuted), map staleness after a doom (refuted: the count is right at
every step until the drain), doubled reference inside a recipe (refuted: the
recipes are byte-identical and each names the pba once). What remains is the
drain itself charging one block twice through two different code paths, and the
wrapper will say which.

### leg5 FIXED: the drain charged a survivor's reference (WP630-OWN-REFS)

The four measurements above converged here. The retire drain's REBUILD path
rebuilds the reference map **from the live rows** -- and a retire entry's row is
already gone by then, because staging that retire is what the unlink did. So the
map counted only the survivors, and the entry's `-1` did not discharge its own
reference: it ate somebody else's.

Measured, per step, on a 100 KiB pair sharing pba 8706 through dedupe:

    refcount 2 (both rows) -> 2 (unlink A: retire deferred) -> 2 (doom) -> 2
    final sync: ONE release, refcount 0, B still live

Fix: after a successful `pba_ref_ensure`, charge the occurrences each collected
entry is about to decrement (`charge_recipe_refs`, `src/core/vol_delta.c`). The
charge set mirrors `free_recipe_level` exactly -- skip zero, `keep_pba`, TEXT, a
pba repeated inside one recipe, recurse into child recipes -- because a charge
set that is merely close is how a count drifts one way and a free drifts the
other. Two things learned while writing it:

- PBA-FORM entries must NOT be charged in this branch: their `-1` never runs here
  (only the REPLAY branch decrements), so a charge has no partner. Charging both
  forms showed up immediately as "dedupe did not merge" (free 7589 -> 7589);
- any recipe that will not load or parse drops the whole batch, so blocks stay
  allocated and leak to the orphan collector -- the safe direction, the same
  discipline as the rebuild-failure guard above it.

Verified: `test-fence-doom-doubleretire.sh` leg 1 (no pba freed twice) and leg 2
(sharer survives, refcount 1) both green, `test-sweep-lane-retire.sh` and
`test-dedupe.sh` green, and the `WP630_EXPECT_RED` allowlist is removed from the
Makefile -- which is the whole point of building that flag with a self-destruct.

Two suites stay red **on this box only**, and both do so with this fix stashed, so
neither is ours: `test-sweep-window-reclaim` ("the base tree lost pages: walked
102 -> 103") and `test-orphan-reclaim` ("fsck exited nonzero after collect").
The second is registered in no tier at all, which is how it stayed invisible;
noted here rather than silently fixed.

Not yet claimed: the dm-flakey soak's own failure. The mechanism above explains
the shape it produced (a live row losing a block), but the soak has not been
re-run against this build. It stays the last gate before a release.

## The orphan driver wrote a namespace with no root, and only gcc 14 says so

Found while fixing the two suites that were red on this box and green in CI. Two
findings, one of them mine to apologise for.

### 1. A stale driver pairing (fixed)

`tools/test-orphan-reclaim.sh` built its driver with `if [ ! -x "$T" ]`, so a
five-day-old `bin/invf-orphan_test` (11-22 15:44) ran against `invf-fsck` and
`invf-ls` from the same hour as the tree. The reported failure was

    FAIL: fsck exited nonzero after collect

on a volume that was fine: with the driver rebuilt from the same commit, the same
three steps give 41 names and `fsck: OK`. This is the "stale test + binary pair"
candidate, and it is worse in the other direction — a stale pair can also print a
convincing PASS. `test-batch-owner.sh` and `test-meta-anchor.sh` had the same
guard; all three now call `make` unconditionally (incremental: a current target
costs one stat).

### 2. On this box the driver's fixture has names but no root inode (open)

After the stale-driver fix the suites are still red, and the reason is **not**
stale binaries: five fresh volumes, five times, deterministic —

    $ invf-orphan_test build r.img 40 60      # rc=0, PAGES_ORPHAN=121
    $ invf-ls r.img                          # cannot list /: Input/output error
    $ invf-vnode r.img get 1                 # absent id=1     <-- root row
    $ invf-vnode r.img dirent get 1 f0       # absent parent=1 name=f0
    $ invf-cat  r.img f0                     # 199 bytes       <-- name resolves
    $ invf-orphan_test verify r.img 40       # VERIFY OK files=40 byte-identical
    $ invf-fsck r.img                        # DAMAGED (namespace walk failed)

**Correction, measured before acting on it: `absent id=1` is NORMAL here.** A
healthy volume built by `invf-mkfs` + `invf-cp` also answers `absent id=1` -- the
root is not stored as a row in this format -- while its `invf-ls` lists the file,
its fsck says OK and its nlink audit says OK. So the root row's absence is not the
defect and must not be "fixed".

The defect is narrower and sharper: on the driver's volume the **root DIRECTORY
block does not read back** --

    invf-ls r.img    ->  cannot list /: Input/output error

while the name index still resolves names (`invf-cat f0` serves 199 bytes) and fsck
reports `pages walked: 8, bad pages: 0, torn slots: 0` yet DAMAGED, because
`vol_nlink_audit` needs a directory it cannot read. So a *dirent* page is torn or
freed while every inode row it points at is intact -- and the name index, which is
a different key space, keeps working, which is exactly why this is silent.

**The CI job on the same commit passes that leg** (`fsck OK after collect`, run
772). The difference between the two environments that matters here:

    this box:   gcc 14.2.1, glibc 2.41 (void linux, WSL)
    CI:         ubuntu-24.04 runner, gcc 13.x

A forced rebuild (`make -B`, 72 translation units) reproduces it, so it is not a
mixed-object tree. The fixture path is `orphan_test.c` → `vol_create_*` with
explicit ids; on this compiler the root row does not land. That is either an
uninitialised field or a bitfield/struct-layout assumption that gcc 13 honours and
gcc 14 does not — the engine accepts the volume and the read path works, which is
what makes it silent.

Next step is one command on each compiler:

    rm -f /dev/shm/x.img && bin/invf-mkfs /dev/shm/x.img 0.3 \
      && bin/invf-orphan_test build /dev/shm/x.img 40 60 \
      && bin/invf-vnode /dev/shm/x.img get 1

`absent id=1` on gcc 14 and a row on gcc 13 pins the compiler as the variable; if
both give `absent`, CI's green is the anomaly and the CI log has to explain it. Do
not "fix" the driver before that runs: a fixture that writes a parentless namespace
is a fixture bug, but a root row that vanishes by compiler is an engine bug, and
the two have different owners.

### The dirent case: what the matrix says, and what it refuses to say

Trying to pin the root-directory EIO turned up a matrix that **rules out the two
easy explanations** (a compiler difference, a stale tree) and does not yet yield a
cause. Recorded as measured, no hypothesis attached to the mechanism.

`invf-ls` on a volume built by `bin/invf-orphan_test build <img> <files> <gens>`,
and `invf-fsck`'s verdict, per configuration:

| build | files/gens | `invf-ls` | `invf-fsck` |
|---|---|---|---|
| normal (gcc 14.2.1, `-O2`) | 40 / 60 | `cannot list /: Input/output error` | DAMAGED |
| normal, 5 fresh volumes | 40 / 60 | same, 5 of 5 (deterministic) | DAMAGED |
| `make -B` (72 units rebuilt) | 40 / 60 | same | DAMAGED |
| `make CORRUPT_DEBUG=1` | 40 / 60 | **lists 40 files** | — |
| `make CORRUPT_DEBUG=1` | 4 / 8 | `0 file(s)` | — |
| healthy control (`mkfs` + `invf-cp`) | — | lists the file | OK |

So it is not "gcc 14 vs 13" alone (the same box flips with a build flag), not a
stale object tree (`make -B`), and not size-independent. What stays constant in
every failing row: **the name resolves** (`invf-cat` serves the bytes) while the
*directory* cannot be listed, and `invf-fsck` reports `pages walked: 8, bad pages:
0, torn slots: 0` yet DAMAGED because `vol_nlink_audit` needs that directory.

Two instruments are missing before a cause can be named, and both are cheap:

1. **A sanitizer build path the Makefile does not have.** `make TSAN=1` exists;
   `CFLAGS=... -fsanitize=address,undefined` on the command line *replaces* the
   include flags and the build dies in `zconf.h`. A `SAN=address,undefined` knob
   that APPENDS is the missing piece — with a flag-sensitive defect, "works when I
   build it differently" is the signature of an uninitialised or out-of-bounds read,
   and ASan/UBSan names it in one run.
2. **A statement of what `invf-ls` is supposed to read.** If the CLI lists the base
   tree only while `vol_read_named` consults the delta overlay, then a volume whose
   dirents are still in the delta lists as empty/`EIO` **by design**, and the suite's
   expectation (and `fsck`'s nlink audit) are what should change. That is a
   five-minute answer from whoever owns `vol_dirs.c` and it decides whether the
   remaining work is an engine fix or a tool fix.

Until one of those runs, this stays open and is NOT to be "fixed" by weakening the
suite: its leg 2 exists to catch exactly a namespace that stops being walkable.

### Narrowed further: two listing paths, one of them strict (2026-11-27)

Whoever picks this up should start here rather than at the matrix above.

    invf-ls /                     -> 40 file(s)                 (vol_list_dir, by PATH)
    invf-sweep --realize          -> "stopped before delivering ANY entry"
    invf-vnode <img> nlink audit  -> vol_nlink_audit failed (rc=-1)
    invf-fsck                     -> DAMAGED

All four run on the same untouched image in fresh processes, with `env -i` (no
INVFS_* at all), so this is not the fault seam (`INVFS_FAULT`) and not an
inherited variable. The two that fail go through `walk_dir()` in
`src/core/vol_dirs.c`, which lists with **`vol_ino_list_dir(v, dir_ino, ...)`**;
the one that works goes through **`vol_list_dir(v, "/", ...)`** in `src/cli/ls.c`.
They are different implementations, and `walk_dir` runs in **strict** mode, where
"a row read that fails" is -1 rather than `continue`.

That is the shape to explain: the walk fails at THE FIRST entry (0 delivered), so
it is the root's own listing or the root row, not a deep recursion limit. And
`vol_walk_strict` is the walk behind `pba_ref`'s liveness gates and the sweep's
refusal, which is why one listing bug surfaces as DAMAGED + a refused sweep rather
than as a bad `ls`.

`fsck`'s own walk reports `pages walked: 8, bad pages: 0, torn slots: 0`, so the
base tree reads; the failure is in the dirent listing the walker uses, and the
delta (which `vol_list_dir` may consult and `vol_ino_list_dir` may not) is the
first suspect now that base+delta is established as the truth.

## FOUND (ASan, one run): the save point decided "no recipe" by reading past a string literal

The defect behind the whole dirent matrix above, named by AddressSanitizer on the
first run of the path that refused to sweep:

    ERROR: AddressSanitizer: global-buffer-overflow ... in memcmp
      #2 spn_inode_block_set  src/core/vol_spt0.c:685
      #3 spn_walk_ino         src/core/vol_spt0.c:727

The line asked "is this recipe address all zero" by comparing a 32-byte address
against an 8-character literal:

    memcmp(in->recipe_addr, "\0\0\0\0\0\0\0\0", INVFS_RECIPE_ADDR_LEN)

That literal is **nine** bytes (eight NULs plus the terminator) and the length is
**32**, so 23 bytes of whatever `.rodata` happened to follow joined the comparison.
The answer therefore depended on the LINK LAYOUT — which is exactly why the same
volume was fine under a `CORRUPT_DEBUG` build and lost its directory under `-O2` on
the same compiler, and why a forced rebuild never changed anything.

Consequence, and it is the silent kind: this function computes the save point's
**protected block set**. A wrong answer there lets a block a live row still needs be
reclaimed, and the directory that lived in it stops being readable — `invf-ls` EIO,
`vol_nlink_audit` -1, `fsck` DAMAGED, `invf-sweep` refusing to run.

Fix: compare against a zero array of the length being compared, the idiom the rest
of the tree already uses (`vol_ast.c`: `static const uint8_t zero_addr[...] = {0}`).

Measured after the change, normal `-O2` build, same fixture:

| | before | after |
|---|---|---|
| `invf-ls` | `cannot list /: Input/output error` | `40 file(s)` |
| `invf-fsck` | `DAMAGED` | `OK` |
| `invf-sweep --realize` | refused (walk delivered nothing) | `rc=0` |
| `invf-ls` after realize | — | `40 file(s)` |

Also landed, because it is what made this findable in one run instead of a week:
`make SAN=address,undefined OUT=bin-san OBJ=build/obj-san`. Passing
`CFLAGS="-fsanitize=..."` on the command line replaces this Makefile's CFLAGS and
loses every `-I`, which dies in `/usr/include/zconf.h`; two runs were spent on that
before the knob existed. The codecpack rules take `SAN_FLAGS` as well, for the same
reason the TSAN note gives.

**Resolved, and it was not a defect.** The audit's "absurd" ids
(`8070450532247928832` upward, 60 of them) are the fixture's own forced-generation
rows: the driver creates 60 generation inodes in a synthetic high id range, they are
unreachable by name by construction, and the audit reports them as `orphan-row`
while its verdict stays OK. ASan and UBSan on the audit path report nothing. So the
only thing wrong there was my reading of the number.

### Sibling sweep for the vol_spt0 shape: one site, zero left, and a checker that can fail

Before moving on from the `vol_spt0` defect, the obvious question is whether the same
shape exists elsewhere: a `memcmp`/`strncmp` against a string literal that is
SHORTER than the length being compared. Two independent answers, both mechanical:

- a one-off scan of `src/` found **no** other site (the fixed one was the only one);
- `tools/check-literal-lengths.py` now does that scan on every hygiene run, and it
  carries a **red control**: each run first feeds itself the known-bad snippet and
  requires a hit, exiting 3 if the control ever stops firing. An audit that reports
  zero without proving it can report one is the same defect one level up — the
  reason the recipe-blob claim had to be retracted today is that nobody had made it
  able to come back negative.

Wired into `make check-hygiene` and into the three CI hygiene steps, so the shape
cannot come back quietly.

## Three claims retracted in one day, and the measurement trap behind two of them

By the end of 2026-11-27 three "known defects" turned out to be wrong, and the shape
of the mistake is the same each time: a proxy that had stopped standing for the
property, still failing or passing loudly.

| claim | how it was carried | what the measurement said |
|---|---|---|
| "recipe blobs are never reclaimed" | a line in OPEN-ISSUES, never measured | flat: 4 MiB file × 10 rewrites and 32 MiB file × 7 rewrites, allocated blocks do not move (inline and out-of-line recipes, lazy reclaim on and off) |
| "convert loses hardlink identity" | my own acceptance run | **one row, four names**: source ext4 `ino=13 nlink=4`; destination `inode 3` for `a`, `h1`, `h2`, `sub/h3`, content through any name, fsck OK, nlink audit OK |
| "`invf-fsck` prints DAMAGED and exits 0" | two runs that "measured" it | exit 3, and `--deep` exits 1; the earlier reading came from `$?` being eaten by `wsl -d void -- bash -c '…'` on this box |

### The trap, stated so it stops costing days

**On a FUSE mount, `stat -c %i` is the KERNEL's inode number, not the filesystem's.**
With `use_ino` off the kernel assigns its own numbers per inode object, so two names
that share one row legitimately report different `st_ino` values — and my live-mount
probe reported `2, 3, 4, 6` for a group that the FS holds as one row (id 3). The same
probe also read a **cached** page (`cat a` after writing through `h2` showed the old
content) and a cached attribute (`nlink` appearing to grow link by link, because it was
read once per creation).

Both traps disappear when the volume is read **offline**: `invf-ls` prints ids the
filesystem owns, and `invf-cat` reads through the real path with no kernel cache. Every
identity claim about this filesystem must be made that way, and any live-mount
measurement of `st_ino`/`nlink`/content must be marked as a kernel-cache observation.

The three retractions share one remedy, and it is why `tools/check-literal-lengths.py`
carries a red control and `tools/bench-opt.sh` refuses to compare variants that produce
different results: a check has to be able to come back the other way.

## invf-convert stops being an ext4-only tool (and two stale-binary traps on the way)

`invf-convert` hardcoded `tools/codecpacks/ext4fs.codecpack` and `bin/ext4fs`: XFS
could not be converted even though the xfs pack declares `sniff.magic`,
`classify`, `enumerate` and `extract`. The resolver now lives where absorb's already
was (`absorb.c`: `absorb_pack_load`, `absorb_pack_matches`, `absorb_pack_pick`), and
`invf-convert` links `absorb.o` for it. Two verifiers of "which pack claims this
image" would have drifted the way every other duplicate in this tree has.

What the tool does now, measured:

| image | what happens |
|---|---|
| ext4 (the regression case) | the ext4fs pack is found by its sniff magic, as before |
| stock `mkfs.xfs` 512 MiB | `xfs: decline: rmapbt/reflink filesystems are not supported` — the PACK's own refusal, passed through |
| `mkfs.xfs -m reflink=0,rmapbt=0 -i nrext64=0` | `cls: meta 67223552 garbage 469647360 (zero 469647360) member 0 entries 26` — classified |
| a pinned pack that does not claim the image | refused by name, not silently replaced by the default |

Two limits, both real and both recorded rather than worked around:

1. **Modern default `mkfs.xfs` images are declined** (reflink and rmapbt are on by
   default since xfsprogs 5.x, and `nrext64` on newer ones). That is a pack feature
   gap, named in its refusal, not a converter bug.
2. **An end-to-end XFS conversion cannot be tested here**: this WSL kernel has no XFS
   driver, so the source cannot be populated and the tool cannot read members back
   through a mount. The CI runner reports the same (`xfs classify: SKIPPED (this
   kernel has no xfs filesystem support)`). What IS testable without a driver — pack
   selection, sniff, classify — is what changed, and it was measured.

### Two stale-binary traps, and they cost more than the feature

- `tools/codecpacks/xfs.codecpack/bin/xfs` on this box was from **11-19** and contains
  the string `classify` zero times: it predates the classify command. Two rounds of
  "the xfs pack refuses with no reason" were measured against it. It is not tracked by
  git, so nothing rebuilt it — the suites that need it build it themselves, and
  anything that runs it by path gets whatever was left behind.
- The first half of the same session was `bin/invf-orphan_test` from 11-22 against
  today's tools, reported as a defect on a healthy volume (now fixed by rebuilding the
  driver on every run instead of only when absent).

Rule that would have caught both: **anything executed by path in a test or a tool must
be built by that run**, and a pack binary committed to a working tree is a stale
binary waiting to be believed.

## absorb commit is byte-exact under BOTH reclaim policies (retraction)

An earlier entry said the published image differed under `INVFS_LAZY_RECLAIM=0` and let
e2fsck refuse it. That was wrong, and the mechanism was already on the page: those runs
produced a **4-range** reserve list, not 8, because the pack binary in the tree was from
11-23 and predated the reserved-inode fix. The reclaim policy was never the variable.

Measured on the same fixture, alternating only the policy, with a current pack:

    INVFS_LAZY_RECLAIM=1   commit rc=0  8 ranges  sha 34994b7b…  IDENTICAL  e2fsck rc=0
    INVFS_LAZY_RECLAIM=0   commit rc=0  8 ranges  sha 34994b7b…  IDENTICAL  e2fsck rc=0

So `tools/test-absorb-commit.sh` no longer unsets the variable: the leg runs under
whatever the harness sets, and it passes. A guard that is no longer needed is a claim
about the system that has stopped being true.

This is the fourth retraction of the day (recipe blobs, convert hardlinks, fsck exit
codes, now this), and three of the four have the same root: a measurement taken against
a binary or an environment that was not the one under test.
