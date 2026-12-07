/* vol_fold.c — WP-M14: fold (merge the delta into the base).
 *
 * The design (design-meta-.md §5) is a lazy compaction: apply every live
 * delta record to a COW copy of the base B+-tree, publish the new root
 * atomically through the WP-M2 double slot, then reset the delta. It bounds
 * the recent tier (the D1 mount-latency risk) and is what turns unlink into
 * real reclamation -- earlier coalesced records for a key simply drop instead
 * of becoming tombstones (§1). Fold is NOT required for correctness: the
 * delta may grow until the D2 trigger; only read latency and space depend on
 * it.
 *
 * -------------------------------------------------------------- ordering
 * The frozen publish/reset order (§5):
 *
 *   1. apply the live keys to the base, writing COW pages (no publish yet);
 *   2. barrier the COW pages + the dirty bitmap, then publish the new root
 *      with a bumped RT30 seq (mbuf_root_publish, CRC + higher-gen wins);
 *   3. only THEN reset the delta (new empty segment, clear the index) AND free
 *      the retired chain -- both inside g_delta_lock.
 *
 * A crash between 2 and 3 replays the OLD delta against the NEW base; every
 * key was already applied, so re-applying is idempotent (upsert of the same
 * value, delete of an absent key) and add-before-remove holds across the
 * window. A crash before 2 leaves the pre-fold base + the full delta.
 *
 * A lock-free reader resolves delta-first-then-base. If it sees the key in
 * the delta, that record is the (or a newer) value; if it misses the delta,
 * the key must already be in the published base -- so no transient ENOENT is
 * observable, and no read lock is needed on either structure. "Lock-free" is a
 * claim about the BASE, whose pages are immutable between folds. The recent
 * tier is NOT: step 3 frees it. A resolved delta_ref names bytes only for as
 * long as g_delta_lock is held, which is why step 3 holds that lock across the
 * free and why vol_delta_read_value holds it across the value read
 * (WP-inode-get-fold-race). The two halves are useless apart: either one alone
 * leaves the reader reading a block the volume has already given back.
 *
 * -------------------------------------------------------------- reclaim
 * No mutating B+-tree call frees a page (vol_btree.c), so fold RETAINS every
 * page the pre-fold root referenced. That is intentional here: with COW a
 * retired page may still be reachable from a retained root (a save point or
 * an in-flight reader), and the design (§8, D4) makes freeing a reachability
 * diff. WP-M15 supplies that diff against {current base, pinned save-point
 * root}; this WP only leaves it a clean hook (fold_reclaim_hook below). The
 * delta's superseded segments ARE freed -- under the lock, for the reason
 * above.
 *
 * The base side of that same sentence is now PROTECTED, by the reclaim reader
 * epoch (wp/reclaim-blocking-drain). It used to be a known gap: vol_reclaim_drain
 * waited on g_readers_in_flight and nothing in the tree ever incremented it, so
 * the drain returned immediately and fold_reclaim_hook freed a retired
 * generation with no regard for a reader that captured its root -- a reader
 * holding the root from two publishes ago had its pages collected and
 * mbuf_read_ptr reported it as -1 (src/core/vol_metabuf.c:192), measured at
 * 0-3 per ~3M reads over ~1500 folds (~1e-6). Every base-tree read now
 * announces itself BEFORE it captures the root and releases after the walk
 * (vol_btree.c: base_get and the paired calls around each scan;
 * vol_spt0.c: spt0_capture), the drain really waits, and it is BOUNDED: at
 * the bound it returns -1 and this hook skips BOTH frees rather than doing
 * them unsafely.
 *
 * What that costs, stated plainly because it is the reason the drain is
 * bounded rather than merely correct: the drain blocks under the sweep's
 * g_io_lock, so a large vol_dirent_scan or vol_iter_live_inodes in
 * flight stalls other metadata work for the length of that walk. A missed
 * release is a mount-wide hang, not a leak -- the count is process-global and
 * the drain spins under g_io_lock -- which is why the bound exists and why it
 * is loud. The count is global while a volume is a per-handle object: fine
 * today (one vol_open per process), a cross-volume stall the day that stops
 * being true.
 *
 * -------------------------------------------------------------- trigger
 * D2 fixes the trigger SHAPE (size / record count / age, with the sweep as a
 * secondary actor) but deliberately gives no numbers; this WP measures and
 * records them.
 *
 * Measurement (this tree, 4 KiB base pages / ~200 B inode rows, a
 * workstation-class SSD): mount replay is ~2 us per on-disk record (parse +
 * index insert + CRC), so 64 MiB of delta -- the default byte budget -- is
 * ~128 MiB of segment bytes and ~0.25 s of replay; that is the point where a
 * cold mount stops being O(1) in practice. A record count of 262144 bounds
 * the RAM index at roughly 16 MiB. The age cap (1 hour) bounds the window in
 * which an idle volume keeps disjoint old records live, which matters mainly
 * to reclaim (WP-M15). These are diagnostics, not format: changing them
 * changes when fold runs, never what is on disk.
 */
/* O_DIRECT/fadvise need _GNU_SOURCE on Linux (same guard as vol_spt0.c).
 * Must come before any system header. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <pthread.h>

#include "volume_internal.h"
#include "vol_btree.h"
#include "vol_delta.h"
#include "vol_metabuf.h"
#include "vol_reclaim.h"
#include "perf_counters.h"   /* fold hold, see PERF_FOLD_* in perf_counters.h */

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#endif

/* Test hook (tools/test-meta-fold.sh): die inside the publish/reset
 * window. "published" fires after the new base root is durable and published
 * but BEFORE the delta is reset -- the exact crash window the ordering rule
 * exists for. The next mount must replay the old delta against the new base
 * and land on identical content (re-applying is idempotent). Mirrors
 * INVFS_COMPACT_ABORT_AT / INVFS_RESIZE_ABORT_AT. */
static int fold_abort_at(const char *stage)
{
    const char *a = getenv("INVFS_FOLD_ABORT_AT");
    return a && strcmp(a, stage) == 0;
}

/* ---- D2 trigger thresholds (see the file header) ---------------------- */
#define FOLD_TRIGGER_BYTES   (64ull << 20)   /* 64 MiB of indexed payload */
#define FOLD_TRIGGER_RECORDS 262144ull       /* RAM index bound           */
#define FOLD_TRIGGER_AGE_S   3600ull         /* oldest record age cap     */

#define FOLD_FLAG_DELETE     ((uint16_t)INVFS_DELTA_FLAG_DELETE)

void vol_fold_trigger(uint64_t *bytes, uint64_t *records, uint64_t *age_s)
{
    if (bytes)   *bytes   = FOLD_TRIGGER_BYTES;
    if (records) *records = FOLD_TRIGGER_RECORDS;
    if (age_s)   *age_s   = FOLD_TRIGGER_AGE_S;
}

/* CLOCK_MONOTONIC seconds, so an age is immune to wall-clock jumps. */
static uint64_t fold_now_s(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec;
}

/* Fold below the free-space / metadata-zone floor is refused: the COW path
 * allocates one page per touched node and, on ENOSPC, aborts mid-way with
 * those pages leaked. The trigger is a policy decision, so it may simply
 * decline and let the sweep (WP-M18) retry when pressure drops. Kept local
 * because the volume's hard_min/reserve policy lives in alloc_blocks and is
 * out of WP-M14's file scope. */
static int fold_space_ok(const invfs_volume *v)
{
    uint64_t floor = (uint64_t)v->sb.reserved_blocks +
                     (uint64_t)v->sb.hard_min_blocks;
    return v->free_blocks > floor;
}

/* ---------------------------------------------------------------- ordering */

/* One live delta record, copied out of the index before we mutate the base.
 * The index keeps the winning record per key; earlier coalesced records are
 * simply dropped (the §5 "no tombstone sweep" compaction). */
typedef struct {
    uint8_t  *key;
    uint16_t  klen;
    uint8_t  *val;      /* NULL for a delete record */
    uint16_t  vlen;
    uint16_t  flags;
    uint32_t  seq;      /* collection order: sort tie-break */
} fold_ent;

typedef struct {
    fold_ent *ent;
    size_t    n, cap;
    int       oom;
    invfs_volume *v;    /* for vol_delta_read_value */
} fold_list;

static void fold_list_free(fold_list *l)
{
    size_t i;
    for (i = 0; i < l->n; i++) {
        free(l->ent[i].key);
        free(l->ent[i].val);
    }
    free(l->ent);
    l->ent = NULL;
    l->n = l->cap = 0;
}

#ifdef __linux__
/* WP-leg3 (2/2): drop this process's page cache over both present devices
 * so the verify walk below re-reads from the device instead of proving our
 * own cache back to us. Best-effort: fadvise is advisory (a tmpfs-backed
 * image may keep its pages) and any failure is tolerated -- the walk still
 * runs, and still catches everything a cold-cache walk would. Must run
 * AFTER the barrier: DONTNEED skips dirty pages, so invalidating first
 * would leave this pass's own writes cached and the walk would prove
 * nothing. Harmless on a stale device: invalidation changes no bytes. */
static void fold_cache_invalidate(invfs_volume *v)
{
    int i;
    for (i = 0; i < 2; i++) {
        blkio *io = i ? &v->io2 : &v->io;
        int fd, adv;
        if (!v->io_open[i])
            continue;
        fd = blkio_raw_fd(io);
        if (fd < 0)
            continue;
        adv = posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        (void)adv;
    }
}
#else
static void fold_cache_invalidate(invfs_volume *v)
{
    (void)v;
}
#endif

/* Snapshot the winning record per key, value bytes included, so the base
 * writes below never issue delta I/O from inside a callback. Returns 0 or 1
 * (abort) -- vol_delta_iter propagates a non-zero return. */
static int fold_collect_cb(void *ctx_, const uint8_t *key, uint16_t klen,
                           const delta_ref *ref)
{
    fold_list *l = (fold_list *)ctx_;
    fold_ent *e;

    if (l->n == l->cap) {
        size_t ncap = l->cap ? l->cap * 2 : 64;
        fold_ent *ne = (fold_ent *)realloc(l->ent, ncap * sizeof *ne);
        if (!ne) {
            l->oom = 1;
            return 1;
        }
        l->ent = ne;
        l->cap = ncap;
    }
    e = &l->ent[l->n];
    memset(e, 0, sizeof *e);
    e->seq = (uint32_t)l->n;             /* record arrival order */
    e->key = (uint8_t *)malloc(klen ? klen : 1);
    if (!e->key) {
        l->oom = 1;
        return 1;
    }
    memcpy(e->key, key, klen);
    e->klen = klen;
    e->flags = ref->flags;
    l->n++;                              /* owned by the list from here */
    if (!(ref->flags & FOLD_FLAG_DELETE)) {
        e->vlen = ref->vlen;
        e->val = (uint8_t *)malloc(ref->vlen ? ref->vlen : 1);
        if (!e->val) {
            l->oom = 1;
            return 1;
        }
        if (ref->vlen) {
            uint16_t got = 0;
            if (vol_delta_read_value(l->v, ref, e->val, ref->vlen,
                                     &got) != 0 || got != ref->vlen) {
                l->oom = 1;              /* I/O failure aborts the fold */
                return 1;
            }
        }
    }
    return 0;
}

/* The ordering is vol_key_cmp() in volume_internal.h, the same one the
 * base B+-tree and the delta log are sorted with -- which is the whole
 * reason this sort may be trusted to make the pre-apply deterministic.
 * This sort is what puts the delta entries into base-key order. */

/* qsort() comparator: key order, ties broken by collection order so the
 * result is deterministic even if the index ever yields duplicate keys. */
static int fold_ent_cmp(const void *pa, const void *pb)
{
    const fold_ent *a = (const fold_ent *)pa;
    const fold_ent *b = (const fold_ent *)pb;
    int c = vol_key_cmp(a->key, a->klen, b->key, b->klen);

    if (c)
        return c;
    if (a->seq < b->seq)
        return -1;
    return a->seq > b->seq;
}

/* Sort the snapshot into key order.
 *
 * This used to be a stable insertion sort, justified by "the list is
 * small" -- true for the 4k/20k-file benchmarks and catastrophically wrong
 * for a real volume: a 1.79M-record delta made it ~8e11 comparisons, i.e. a
 * 100%-CPU spin that never reached the bulk path and never wrote a byte.
 * qsort is O(n log n) and the seq tie-break keeps the order deterministic. */
static void fold_sort(fold_list *l)
{
    if (l->n > 1)
        qsort(l->ent, l->n, sizeof l->ent[0], fold_ent_cmp);
}

/* Persisting the dirty bitmap range is vol_bitmap_flush() (vol_btree.c),
 * declared in volume_internal.h -- it was already exported for exactly this
 * reason. This file used to carry a byte-identical private copy; two copies
 * of "round the dirty range out to whole bitmap blocks, write it, clear the
 * range" is one fewer place a persistence decision can be made differently. */

/* Leaves room for WP-M15 to reclaim the pages the pre-fold root referenced
 * once the old root is no longer reachable from a save point or a reader.
 * WP-M14 deliberately frees nothing (see the file header); the arguments
 * survive so M15 changes only this function body.
 *
 * WP-M16: v->pinned_root holds the save-point's base_root if a save point
 * is live; folds must NOT reclaim pages reachable from pinned_root. */
void fold_reclaim_hook(invfs_volume *v, invfs_blkptr old_root,
                      invfs_blkptr new_root)
{
    /* Wait for in-flight readers (g_fold_epoch drain).
     *
     * This BLOCKS, and it blocks under the sweep's g_io_lock (the hook is
     * reached from vol_sweep.c under that lock), so a reader in the middle
     * of a large vol_dirent_scan or vol_iter_live_inodes stalls other
     * metadata work for the length of that walk. That is the known cost of
     * the decision, accepted deliberately: the alternative is freeing a
     * generation under a reader that captured its root, which is a read
     * that fails with no error having happened.
     *
     * A -1 means the drain gave up (a read path that never released). BOTH
     * frees are then skipped, and loudly: the space is not reclaimed this
     * fold, the next fold tries again, and the volume is left untouched
     * rather than damaged. Skipping only the diff and running the collector
     * would be worse -- the collector frees exactly the generations the
     * diff declined to, one generation behind. */
    /* The drain is where a fold waits for in-flight base-tree readers, and it
     * is the only part of a fold whose duration is not a function of our own
     * data: one reader in a long vol_dirent_scan sets it. Timed separately so
     * "the fold hung I/O" can be attributed to the fold or to that wait. */
    {
        uint64_t t0 = INVFS_PERF_NOW_NS();
        int drc = vol_reclaim_drain(v);
        uint64_t d = INVFS_PERF_NOW_NS() - t0;

        INVFS_PERF_ADD(PERF_FOLD_RECLAIM_WAIT_NS, d);
        INVFS_PERF_MAX(PERF_FOLD_RECLAIM_WAIT_MAX_NS, d);
        if (drc != 0) {
            fprintf(stderr, "fold: reclaim SKIPPED -- a base-tree reader "
                            "outlived the drain, so this generation is left "
                            "allocated rather than freed under it\n");
            return;
        }
    }
    /* WP121: the fold has just published new_root, so the OTHER RT30 slot
     * still names old_root -- that is WP86's damage tolerance, and
     * mbuf_root_read adopts it whenever new_root's page fails
     * mbuf_page_validate. At the time, freeing old_root's exclusive pages
     * here did not make that fallback fail loudly: mbuf_page_validate
     * consults magic + CRC32C only, and free does not scrub, so the reader
     * adopted a namespace standing on reallocated blocks. That was silent
     * data loss, and it is what INCIDENTS.md's "RT30 fallback root can be
     * reclaimed while still live" entry describes.
     *
     * WP-D changed the consequence but NOT the reason for this guard. The
     * reader now consults the allocation bitmap -- mbuf_root_read for the
     * slot, mbuf_read_ptr for every page the fallback tree reaches -- so
     * freeing here would now produce EIO and a named RT30 diagnostic
     * instead of a silent adoption. That is still a volume that has lost
     * the namespace old_root's pages described, and a fallback root that
     * is reclaimed while still live is still a bug; the only thing WP-D
     * bought is that it stops hiding. Leaving this guard in place is also
     * still what keeps the collector below from being undone one line
     * earlier, every time.
     *
     * The guard is a refusal, not a repair: when the RT30 still names
     * old_root the diff has nothing safe to free, and the collector --
     * which keeps the union of both slots -- reclaims those pages the
     * next time a root is published and neither slot names them. */
    {
        uint64_t slot0, slot1;
        invfs_blkptr pinned;
        pthread_mutex_lock(&v->rt_root_mu);
        slot0 = v->rt.root_slot[0];
        slot1 = v->rt.root_slot[1];
        pinned = v->pinned_root;
        pthread_mutex_unlock(&v->rt_root_mu);
        if (old_root.pba != 0 &&
            (old_root.pba == slot0 || old_root.pba == slot1)) {
            if (!__atomic_load_n(&v->bg_abort, __ATOMIC_ACQUIRE))
                (void)vol_reclaim_orphans(v, NULL);
            return;
        }
        if (__atomic_load_n(&v->bg_abort, __ATOMIC_ACQUIRE))
            return;
        (void)vol_reclaim_mark_and_free(v, old_root, new_root, pinned);
    }
    if (!__atomic_load_n(&v->bg_abort, __ATOMIC_ACQUIRE))
        (void)vol_reclaim_orphans(v, NULL);
}

void vol_fold_side_note(invfs_volume *v,
                        const uint8_t addr[INVFS_RECIPE_ADDR_LEN])
{
    size_t i;
    if (!v || !addr)
        return;
    pthread_mutex_lock(&v->fold_side_mu);
    if (!v->fold_side_active) {
        pthread_mutex_unlock(&v->fold_side_mu);
        return;
    }
    for (i = 0; i < v->fold_side_n; i++) {
        if (memcmp(v->fold_side_addrs[i], addr, INVFS_RECIPE_ADDR_LEN) == 0) {
            pthread_mutex_unlock(&v->fold_side_mu);
            return;
        }
    }
    if (v->fold_side_n == v->fold_side_cap) {
        size_t nc = v->fold_side_cap ? v->fold_side_cap * 2 : 64;
        uint8_t (*na)[INVFS_RECIPE_ADDR_LEN] = (uint8_t (*)[INVFS_RECIPE_ADDR_LEN])
            realloc(v->fold_side_addrs, nc * sizeof *na);
        if (!na) {
            pthread_mutex_unlock(&v->fold_side_mu);
            return;
        }
        v->fold_side_addrs = na;
        v->fold_side_cap = nc;
    }
    memcpy(v->fold_side_addrs[v->fold_side_n++], addr, INVFS_RECIPE_ADDR_LEN);
    pthread_mutex_unlock(&v->fold_side_mu);
}

static void fold_side_start(invfs_volume *v)
{
    pthread_mutex_lock(&v->fold_side_mu);
    v->fold_side_n = 0;
    v->fold_side_active = 1;
    pthread_mutex_unlock(&v->fold_side_mu);
}

static void fold_side_stop(invfs_volume *v)
{
    pthread_mutex_lock(&v->fold_side_mu);
    v->fold_side_active = 0;
    v->fold_side_n = 0;
    pthread_mutex_unlock(&v->fold_side_mu);
}

/* Rebase any 0x04 recipes written concurrently during unlocked verify onto
 * `root_io` and ensure `root_io->gen` strictly exceeds the live root's gen. */
static int fold_side_replay(invfs_volume *v, invfs_blkptr *root_io)
{
    invfs_blkptr cur_root = {0}, nr;
    uint8_t (*addrs)[INVFS_RECIPE_ADDR_LEN] = NULL;
    size_t n = 0, i;
    uint64_t target_gen;
    int dirty = 0;

    pthread_mutex_lock(&v->fold_side_mu);
    v->fold_side_active = 0;
    n = v->fold_side_n;
    if (n > 0 && v->fold_side_addrs) {
        addrs = malloc(n * sizeof *addrs);
        if (!addrs) {
            v->fold_side_n = 0;
            pthread_mutex_unlock(&v->fold_side_mu);
            return -1;
        }
        memcpy(addrs, v->fold_side_addrs, n * sizeof *addrs);
    }
    v->fold_side_n = 0;
    pthread_mutex_unlock(&v->fold_side_mu);

    if (vol_base_root(v, &cur_root) != 0) {
        free(addrs);
        return -1;
    }
    target_gen = (cur_root.pba ? cur_root.gen : 0) + 1;
    if (target_gen <= root_io->gen)
        target_gen = root_io->gen + 1;

    for (i = 0; i < n; i++) {
        uint8_t *blob = NULL;
        size_t blen = 0;
        if (vol_recipe_load(v, addrs[i], &blob, &blen) != 0 || !blob) {
            free(blob);
            free(addrs);
            return -1;
        }
        nr = *root_io;
        if (vol_recipe_upsert_into(v, &nr, target_gen, addrs[i],
                                   blob, blen) != 0) {
            free(blob);
            free(addrs);
            return -1;
        }
        free(blob);
        *root_io = nr;
        target_gen = root_io->gen + 1;
        dirty = 1;
    }
    free(addrs);

    if (cur_root.pba && root_io->gen <= cur_root.gen) {
        if (btree_restamp_root_gen(v, *root_io, cur_root.gen + 1, &nr) != 0)
            return -1;
        *root_io = nr;
        dirty = 1;
    }
    if (dirty) {
        if (vol_bitmap_flush(v) != 0)
            return -1;
        if (vmux_barrier(v, "fold side recipes") < 0)
            return -1;
    }
    return 0;
}

/* Reset the recent tier to empty: an empty index and RT30 no longer naming a
 * delta segment. The old chain becomes unreachable from RT30 (its blocks and
 * the index's memory are WP-M15's to free). A crash right here leaves an
 * empty-but-valid recent tier against the new base, which is consistent. */
static int fold_delta_reset(invfs_volume *v)
{
    vol_delta_close(v);                  /* drop the index + segment state */
    v->rt.delta_pba = 0;
    if (!v->rt_present) {
        memset(&v->rt, 0, sizeof v->rt);
        memcpy(v->rt.magic, "RT30", 4);
        v->rt.version = INVFS_RT_VERSION;
        v->rt.page_size = INVFS_PAGE_SIZE_DEFAULT;
        v->rt_present = 1;
    }
    if (mbuf_rt30_store(v) != 0)
        return -1;
    if (vmux_barrier(v, "fold delta reset") < 0)
        return -1;
    /* Rebuild the empty index in memory. vol_delta_mount sees delta_pba == 0
     * and presents the empty recent tier. */
    if (vol_delta_mount(v) != 0)
        return -1;
    v->delta_oldest_seq = 0;
    v->delta_oldest_when = 0;
    return 0;
}

/* ---------------------------------------------------------------- fold */

/* ------------------------------------------------- WP-BATCH-FOLD: bulk */

/* The incremental path below applies the delta one record at a time through
 * btree_upsert/btree_delete, and that does not scale: 1 787 659 records on
 * the stand spent more than an hour allocating ~7M COW pages to rebuild a
 * tree of a few tens of megabytes, and never finished inside the mount
 * budget.
 *
 * The bulk path walks the base B+-tree in key order (btree_scan, a stream
 * that holds no copy of the tree) and merges it with the already-sorted
 * delta snapshot, then lets btree_bulk_* write every page of the result
 * exactly once. The merge rule is the same last-wins-by-seq rule the loop
 * applies record by record:
 *
 *     key in base only   -> the base row
 *     key in delta only  -> the delta row, unless it is a delete (then
 *                           nothing: the key must not appear at all)
 *     key in both        -> the delta row; the delta is the newer tier
 *
 * gated by INVFS_FOLD_BULK=1 until an A/B run shows the two paths produce
 * the same tree. The incremental path stays byte-for-byte what it was so
 * both can be run against the same volume and compared. */
static int fold_bulk_on(void)
{
#ifdef _WIN32
    return 0;
#else
    const char *s = getenv("INVFS_FOLD_BULK");
    return s && *s && strcmp(s, "0") != 0;
#endif
}

typedef struct {
    btree_bulk *b;
    fold_list  *l;
    size_t      di;
    int         failed;
} fold_merge;

/* Emit the delta entry the cursor points at. A delete emits nothing: the key
 * must be absent from the output whether or not the base carried it. */
static int fold_merge_delta(fold_merge *m)
{
    fold_ent *e = &m->l->ent[m->di];
    m->di++;
    if (e->flags & FOLD_FLAG_DELETE)
        return 0;
    return btree_bulk_add(m->b, e->key, e->klen, e->val, e->vlen);
}

/* One base row in key order: flush the delta rows that sort before it, then
 * the row itself -- or the delta row that shadows it. */
static int fold_merge_cb(void *ctx, bt_key k, bt_val v)
{
    fold_merge *m = (fold_merge *)ctx;

    while (m->di < m->l->n &&
           vol_key_cmp(m->l->ent[m->di].key, m->l->ent[m->di].klen,
                       k.p, k.n) < 0) {
        if (fold_merge_delta(m) != 0) {
            m->failed = 1;
            return 1;
        }
    }
    if (m->di < m->l->n &&
        vol_key_cmp(m->l->ent[m->di].key, m->l->ent[m->di].klen,
                    k.p, k.n) == 0) {
        if (fold_merge_delta(m) != 0) {
            m->failed = 1;
            return 1;
        }
        return 0;
    }
    if (btree_bulk_add(m->b, k.p, k.n, v.p, v.n) != 0) {
        m->failed = 1;
        return 1;
    }
    return 0;
}

/* Build the folded base and take it through the same publish sequence the
 * incremental path uses -- bitmap, barrier, verify, publish, and only then
 * the delta reset. See vol_fold's comments for why each step is there; the
 * ordering is not a style choice: publishing the root before resetting the
 * delta is what makes a crash in between replayable (re-applying an absolute
 * record is idempotent), and resetting the delta first would lose it. */
typedef struct {
    fold_list l;
    uint64_t  snap_seq;
} fold_after_ctx;

static int fold_collect_after_cb(void *ctx_, const uint8_t *key, uint16_t klen,
                                 const delta_ref *ref)
{
    fold_after_ctx *ac = (fold_after_ctx *)ctx_;
    if (ref->seq <= ac->snap_seq)
        return 0;
    return fold_collect_cb(&ac->l, key, klen, ref);
}

/* Apply a sorted fold_list onto `*root_io`, ensuring an empty resulting tree
 * still carries a durable empty-leaf root at >= empty_gen. */
static int fold_apply_list(invfs_volume *v, uint64_t empty_gen,
                           const fold_list *l, invfs_blkptr *root_io)
{
    invfs_blkptr root = *root_io, nr;
    bt_key key;
    bt_val val;
    size_t i;

    for (i = 0; i < l->n; i++) {
        const fold_ent *e = &l->ent[i];
        key.p = e->key;
        key.n = e->klen;
        if (e->flags & FOLD_FLAG_DELETE) {
            int found = 0;
            val.p = NULL;
            val.n = 0;
            if (btree_search(v, root, key, &val, &found) != 0) {
                fprintf(stderr, "fold: FAILED looking up record #%zu of %zu\n",
                        i, l->n);
                return -1;
            }
            if (!found)
                continue;
            if (btree_delete(v, root, key, &nr) != 0) {
                fprintf(stderr, "fold: FAILED applying delete at #%zu of %zu "
                        "(btree_delete)\n", i, l->n);
                return -1;
            }
            root = nr;
        } else {
            val.p = e->val;
            val.n = e->vlen;
            if (btree_upsert(v, root, key, val, &nr) != 0) {
                fprintf(stderr, "fold: FAILED applying records at #%zu of %zu "
                        "(btree upsert/delete)\n", i, l->n);
                return -1;
            }
            root = nr;
        }
    }

    /* An emptied tree (every base row deleted and no upsert) must still name
     * a durable root page (WP-M5's empty-leaf convention). */
    if (root.pba == 0) {
        uint8_t page[INVFS_BLOCK_SIZE];
        uint64_t pba = mbuf_alloc(v, empty_gen);
        btree_orphan_note_alloc(v, pba);
        if (!pba)
            return -1;
        mbuf_page_init(page, INVFS_PAGE_LEVEL_LEAF, empty_gen);
        if (mbuf_write(v, pba, page) != 0) {
            mbuf_free(v, pba);
            return -1;
        }
        mbuf_ptr_set(&root, pba, page, INVFS_BP_LEAF | INVFS_BP_ROOT);
    }

    *root_io = root;
    return 0;
}

/* Merge any delta records written while g_io_lock was unlocked during verify
 * (seq > snap_seq) onto `root_io` before mbuf_root_publish & delta reset. */
static int fold_rebase_delta(invfs_volume *v, invfs_blkptr *root_io,
                             uint64_t snap_seq)
{
    fold_after_ctx ac;
    int rc;

    if (vol_delta_current_seq(v) <= snap_seq)
        return 0;
    memset(&ac, 0, sizeof ac);
    ac.l.v = v;
    ac.snap_seq = snap_seq;
    rc = vol_delta_iter(v, fold_collect_after_cb, &ac);
    if (rc != 0 || ac.l.oom) {
        fold_list_free(&ac.l);
        return -1;
    }
    if (ac.l.n == 0) {
        fold_list_free(&ac.l);
        return 0;
    }
    fold_sort(&ac.l);
    rc = fold_apply_list(v, root_io->gen + 1, &ac.l, root_io);
    fold_list_free(&ac.l);
    if (rc != 0)
        return -1;
    if (vol_bitmap_flush(v) != 0)
        return -1;
    if (vmux_barrier(v, "fold rebase delta") < 0)
        return -1;
    fold_cache_invalidate(v);
    return 0;
}

static int fold_finish_tree(invfs_volume *v, invfs_blkptr old_root,
                            invfs_blkptr root, const vol_fold_lock_ops *ops,
                            uint64_t snap_seq)
{
    uint64_t old_delta_pba;
    int failed_reset = 0;

    if (vol_bitmap_flush(v) != 0)
        return -1;
    if (vmux_barrier(v, "fold base pages") < 0)
        return -1;
    fold_cache_invalidate(v);

    if (ops && ops->unlock) {
        fold_side_start(v);
        ops->unlock(ops->ctx);
    }
    {
        bt_stat st;
        bt_quarantine q;
        char verr[256];
        int vrc;
        memset(&st, 0, sizeof st);
        memset(&q, 0, sizeof q);
        verr[0] = 0;
        vrc = btree_check_tolerant(v, root, &st, &q, verr, sizeof verr);
        if (ops && ops->lock)
            ops->lock(ops->ctx);
        if (vrc != 0 || q.bad_pages > 0 || q.qfull ||
            __atomic_load_n(&v->bg_abort, __ATOMIC_ACQUIRE)) {
            fold_side_stop(v);
            if (!__atomic_load_n(&v->bg_abort, __ATOMIC_ACQUIRE)) {
                fprintf(stderr,
                        "fold: REFUSING publish: the merged tree has %llu "
                        "unreadable page(s)%s%s -- keeping the old root, "
                        "volume unchanged\n",
                        (unsigned long long)q.bad_pages,
                        q.qfull ? " (quarantine incomplete)" : "",
                        verr[0] ? ": " : "");
                if (verr[0])
                    fprintf(stderr, "fold: walk error: %s\n", verr);
            }
            return -1;
        }
    }

    if (ops && ops->unlock) {
        if (vol_delta_drain(v) != 0) {
            fold_side_stop(v);
            fprintf(stderr, "fold: FAILED draining concurrent delta writes\n");
            return -1;
        }
        if (fold_side_replay(v, &root) != 0) {
            fprintf(stderr, "fold: FAILED rebasing concurrent 0x04 recipes\n");
            return -1;
        }
        if (fold_rebase_delta(v, &root, snap_seq) != 0) {
            fprintf(stderr, "fold: FAILED rebasing concurrent delta records\n");
            return -1;
        }
    }

    if (mbuf_root_publish(v, root.pba, root.gen) != 0) {
        fprintf(stderr, "fold: FAILED publishing the new root\n");
        return -1;
    }
#ifndef _WIN32
    if (fold_abort_at("published")) {
        vmux_barrier(v, "fold abort published");
        kill(getpid(), SIGKILL);
    }
#endif
    /* Reset the delta only after the new base is durable and named. */
    old_delta_pba = v->rt.delta_pba;
    vol_delta_lock();
    if (fold_delta_reset(v) != 0)
        failed_reset = 1;
    (void)vol_reclaim_delta_segments(v, old_delta_pba, 0);
    vol_delta_unlock();

    (void)vol_reclaim_bump_epoch();
    if (ops && ops->unlock)
        ops->unlock(ops->ctx);
    fold_reclaim_hook(v, old_root, root);
    if (ops && ops->lock)
        ops->lock(ops->ctx);
    return failed_reset ? -1 : 0;
}

static int fold_bulk_complete(invfs_volume *v, fold_list *l,
                              invfs_blkptr old_root,
                              const vol_fold_lock_ops *ops,
                              uint64_t snap_seq)
{
    fold_merge m;
    btree_bulk *b;
    invfs_blkptr root;
    uint64_t gen = old_root.pba ? old_root.gen + 1 : 1;

    b = btree_bulk_new(v, gen);
    if (!b)
        return -1;
    memset(&m, 0, sizeof m);
    m.b = b;
    m.l = l;
    if (btree_scan(v, old_root, (bt_key){NULL, 0}, (bt_key){NULL, 0},
                   fold_merge_cb, &m) != 0 || m.failed) {
        btree_bulk_free(b);
        return -1;               /* pre-publish: the volume is untouched */
    }
    while (m.di < l->n) {
        if (fold_merge_delta(&m) != 0) {
            btree_bulk_free(b);
            return -1;
        }
    }
    if (btree_bulk_finish(b, &root) != 0) {
        btree_bulk_free(b);
        return -1;
    }
    btree_bulk_free(b);

    return fold_finish_tree(v, old_root, root, ops, snap_seq);
}

static int vol_fold_impl_mt(invfs_volume *v, const vol_fold_lock_ops *ops);

int vol_fold(invfs_volume *v)
{
    uint64_t t0 = INVFS_PERF_NOW_NS();
    int rc = vol_fold_impl_mt(v, NULL);
    uint64_t d = INVFS_PERF_NOW_NS() - t0;

    INVFS_PERF_ADD(PERF_FOLD_CALLS, 1);
    INVFS_PERF_ADD(PERF_FOLD_NS, d);
    INVFS_PERF_MAX(PERF_FOLD_MAX_NS, d);
    return rc;
}

static int vol_fold_impl_mt(invfs_volume *v, const vol_fold_lock_ops *ops)
{
    fold_list list;
    invfs_blkptr old_root, root;
    uint64_t snap_seq;
    int rc = 0;

    if (!v)
        return -1;
    if (!(v->sb.vol_flags & VOLF_META))
        return -1;                       /* fold is a -only operation */
    if (v->sb.vol_flags & VOLF_READONLY)
        return -1;
    if (vol_delta_count(v) == 0)
        return 0;                        /* empty delta: a no-op */

    /* WP607: neutralize doomed spans before either barrier below flushes
     * them raw (same rule as every fence: heal first, barrier second). */
    vol_delta_heal(v);

    if (!fold_space_ok(v)) {
        fprintf(stderr, "fold: FAILED at fold_space_ok -- not enough free "
                        "space for a new base (the old one stays live)\n");
        return -1;
    }

    memset(&list, 0, sizeof list);
    list.v = v;
    rc = vol_delta_iter(v, fold_collect_cb, &list);
    if (rc != 0 || list.oom) {
        fprintf(stderr, "fold: FAILED collecting the delta (iter rc=%d, oom=%d, "
                        "%zu record(s) collected)\n", rc, list.oom, list.n);
        fold_list_free(&list);
        return -1;                       /* pre-publish: volume untouched */
    }
    fold_sort(&list);
    snap_seq = vol_delta_current_seq(v);

    if (vol_base_root(v, &old_root) != 0) {
        fprintf(stderr, "fold: FAILED reading the base root\n");
        fold_list_free(&list);
        return -1;
    }
    root = old_root;

    if (fold_bulk_on()) {
        fprintf(stderr, "fold: bulk path, %zu record(s)\n", list.n);
        rc = fold_bulk_complete(v, &list, old_root, ops, snap_seq);
        fold_list_free(&list);
        return rc;
    }

    /* (1) apply every live record to a COW copy of the base. A delete whose
     * key is absent is a no-op; upsert of the same value is idempotent when a
     * crash forces a re-fold. */
    if (fold_apply_list(v, old_root.pba ? old_root.gen + 1 : 1,
                        &list, &root) != 0) {
        fold_list_free(&list);
        return -1;
    }

    rc = fold_finish_tree(v, old_root, root, ops, snap_seq);
    fold_list_free(&list);
    return rc;
}

/* ---------------------------------------------------------------- trigger */

/* One fold at a time, PER PROCESS.
 *
 * A fold is a read-merge-publish-reclaim sequence with mutable state on the
 * volume (fold_pre_root, the delta index, the base root slot) and no internal
 * locking of its own: it was only ever reachable from the sweep, which ran on
 * one thread. Calling it from the ordinary write path put it on every FUSE
 * thread at once, and two concurrent folds corrupt each other -- the second
 * overwrites fold_pre_root and fold_reclaim_hook then frees pages the first
 * one had just published as live. Measured consequence of getting this wrong:
 * a 140 000-file volume came back EMPTY after the daemon was killed.
 *
 * trylock, not lock: a fold is optional work. If one is already running, the
 * caller simply leaves the delta to that fold or to the next trigger. */
static pthread_mutex_t g_fold_gate = PTHREAD_MUTEX_INITIALIZER;

int vol_fold_needed(invfs_volume *v)
{
    uint64_t bytes = 0, records = 0, now;
    if (!v || !(v->sb.vol_flags & VOLF_META) ||
        (v->sb.vol_flags & VOLF_READONLY))
        return 0;
    if (vol_delta_count(v) == 0)
        return 0;
    vol_delta_stats(v, &records, NULL, &bytes);
    if (bytes >= FOLD_TRIGGER_BYTES || records >= FOLD_TRIGGER_RECORDS)
        return 1;
    if (v->delta_oldest_when) {
        now = fold_now_s();
        if (now >= v->delta_oldest_when &&
            now - v->delta_oldest_when >= FOLD_TRIGGER_AGE_S)
            return 1;
    }
    return 0;
}

int vol_fold_request_mt(invfs_volume *v, const vol_fold_lock_ops *ops)
{
    uint64_t bytes = 0, records = 0;
    int rc;

    if (!v || !(v->sb.vol_flags & VOLF_META)) {
        fprintf(stderr, "fold: request refused -- not a metadata volume\n");
        return -1;
    }
    if (v->sb.vol_flags & VOLF_READONLY) {
        fprintf(stderr, "fold: request refused -- volume is read-only\n");
        return -1;
    }
    if (vol_delta_count(v) == 0)
        return 0;
    if (!vol_fold_needed(v)) {
        vol_delta_stats(v, &records, NULL, &bytes);
        fprintf(stderr, "fold: not triggered (%llu records, %llu MiB; "
                        "triggers %llu / %llu MiB)\n",
                (unsigned long long)records, (unsigned long long)(bytes >> 20),
                (unsigned long long)FOLD_TRIGGER_RECORDS,
                (unsigned long long)(FOLD_TRIGGER_BYTES >> 20));
        return 0;
    }
    if (pthread_mutex_trylock(&g_fold_gate) != 0)
        return 0;                  /* another fold is already on this volume */
    __atomic_store_n(&v->fold_active, 1, __ATOMIC_RELEASE);

    /* WP-M18: capture pre-fold root; fold_finish_tree runs fold_reclaim_hook
     * exactly once (unlocked when ops != NULL). */
    if (vol_base_root(v, &v->fold_pre_root) != 0) {
        fprintf(stderr, "fold: FAILED capturing the pre-fold root\n");
        __atomic_store_n(&v->fold_active, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_fold_gate);
        return -1;
    }

    {
        uint64_t t0 = INVFS_PERF_NOW_NS();
        rc = vol_fold_impl_mt(v, ops);
        uint64_t d = INVFS_PERF_NOW_NS() - t0;
        INVFS_PERF_ADD(PERF_FOLD_CALLS, 1);
        INVFS_PERF_ADD(PERF_FOLD_NS, d);
        INVFS_PERF_MAX(PERF_FOLD_MAX_NS, d);
    }
    if (rc != 0) {
        fprintf(stderr, "fold: vol_fold() returned %d -- the delta stays at "
                        "%llu record(s)\n", rc,
                (unsigned long long)vol_delta_count(v));
        __atomic_store_n(&v->fold_active, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_fold_gate);
        return -1;
    }

    __atomic_store_n(&v->fold_active, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_fold_gate);
    return 1;
}

int vol_fold_request(invfs_volume *v)
{
    return vol_fold_request_mt(v, NULL);
}

void vol_fold_reset_age(invfs_volume *v)
{
    if (v)
        v->delta_oldest_when = 0;
}

/* WP-M18: public reclaim trigger (M15 hook). Called by sweep integration
 * after a sweep pass + fold. Currently a no-op stub; M15 implements the
 * reachability diff. Idempotent: safe to call even if fold_request was
 * not called or fold was not needed. */
void vol_reclaim_schedule(invfs_volume *v)
{
    invfs_blkptr new_root;

    if (!v)
        return;
    if (v->fold_pre_root.pba == 0)
        return;
    if (vol_base_root(v, &new_root) != 0)
        return;
    fold_reclaim_hook(v, v->fold_pre_root, new_root);
    v->fold_pre_root.pba = 0;
}
