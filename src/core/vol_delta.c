/* vol_delta.c — WP-M10:  delta log (append, in-memory index, replay).
 *
 * See vol_delta.h for the contract. File order:
 *   1. record + segment wire codecs (the frozen invarifs.h format),
 *   2. the coalescing open-addressing index,
 *   3. segment allocation / rollover,
 *   4. append, lookup, value read, iteration,
 *   5. mount replay + torn-tail truncation.
 *
 * The design doc is silent on the index implementation and the stripe size;
 * both are recorded here (D1 chose append log + in-memory index; the stripe
 * is 32 blocks / 128 KiB — see invarifs.h). Where the doc is silent on a
 * corruption policy this file chooses conservatively and marks a TODO.
 */

#include "volume_internal.h"
#include "vol_delta.h"
#include "vol_metabuf.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* WP-M20: delta append lock — guards the only writer critical section.
 *
 * IT ALSO GUARDS THE READ OF A RECORD'S BYTES, which the comment above used
 * to deny. "Delta reads are lock-free (index published atomically after record\n * bytes written)" describes the APPEND's ordering; it says nothing about how
 * long the bytes a resolved ref names stay allocated, and the answer was "one\n * fold". A reader resolved a ref under this lock and then re-read the record
 * with two bare preads AFTER releasing it, while the fold's tail frees the
 * whole retired chain the moment the index is dropped (vol_fold ->
 * vol_reclaim_delta_segments). The reader then decoded the recycled block --
 * measured at ~1e-5 of all reads, an -1 for a key that was present and whose
 * row was intact. So the index lookup and the value read are now ONE critical
 * section, and the free moved inside the fold's. See vol_delta_read_value. */
static pthread_mutex_t g_delta_lock = PTHREAD_MUTEX_INITIALIZER;

/* Test seam: called from inside vol_delta_read_value's critical section, with
 * the ref the caller resolved. Weak, so the definition here is what links
 * unless a test provides its own -- production pays one predicted call and no
 * state. It exists so the fold/read interleave can be FORCED instead of raced
 * for (src/cli/fold_delta_read_test.c). */
__attribute__((weak)) void invfs_test_delta_read_hook(const void *ref)
{
    (void)ref;
}


/* WP602: group-commit caps, parsed once per mount from the environment.
 * Unset / 0 / malformed -> the default; an explicit 1 on the count cap is
 * the legacy per-record barrier (the no-op flag: proves the batching is the
 * only delta). The byte cap honours an optional K/M/G suffix (bare = bytes).
 * A handle that never reaches here keeps 0 caps, and 0 caps barrier every
 * append -- an unparsed handle can never skip. */
#define VOL_DELTA_GROUP_MAX_DEFAULT   64u
#define VOL_DELTA_GROUP_BYTES_DEFAULT (256u * 1024u)

static uint64_t dl_group_bytes(const char *v, uint64_t dflt)
{
    char *end = NULL;
    unsigned long long n;

    if (!v || !*v)
        return dflt;
    n = strtoull(v, &end, 10);
    if (end == v)
        return dflt;
    while (*end == ' ')
        end++;
    if (*end == 'K' || *end == 'k')
        n *= 1024ULL;
    else if (*end == 'M' || *end == 'm')
        n *= 1024ULL * 1024ULL;
    else if (*end == 'G' || *end == 'g')
        n *= 1024ULL * 1024ULL * 1024ULL;
    if (n == 0)
        return dflt;
    return (uint64_t)n;
}

static uint64_t dl_group_max(const char *v)
{
    char *end = NULL;
    unsigned long long n;

    if (!v || !*v)
        return VOL_DELTA_GROUP_MAX_DEFAULT;
    n = strtoull(v, &end, 10);
    if (end == v || n == 0)
        return VOL_DELTA_GROUP_MAX_DEFAULT;
    return (uint64_t)n;
}

static void dl_group_parse(invfs_volume *v)
{
    v->delta_group_max = dl_group_max(getenv("INVFS_DELTA_GROUP_MAX"));
    v->delta_group_bytes = dl_group_bytes(getenv("INVFS_DELTA_GROUP_BYTES"),
                                           VOL_DELTA_GROUP_BYTES_DEFAULT);
    v->delta_pending = 0;
    v->delta_pending_bytes = 0;
    v->delta_rewrite_needed = 0;
}

/* WP605/WP606: staged-byte retention helpers. Every caller holds
 * g_delta_lock. Retention is the unfenced set: live staged entries (counted
 * in delta_pending) plus doomed ones (the leading delta_doomed entries,
 * already subtracted from pending, overlay rolled back, bytes freed).
 * Freed on every successful fence and on close. */
static void dl_staged_free(invfs_volume *v)
{
    size_t i;
    if (!v || !v->delta_staged)
        return;
    for (i = 0; i < v->delta_nstaged; i++)
        free(v->delta_staged[i].bytes);   /* NULL once doomed: safe */
    free(v->delta_staged);
    v->delta_staged = NULL;
    v->delta_nstaged = 0;
    v->delta_cstaged = 0;
    v->delta_doomed = 0;
}

/* Retain a just-staged record (takes ownership of rec). Snapshots the index
 * ref the coming di_put will shadow (or its absence) so a later doom
 * restores exactly the pre-stage overlay. Best-effort: on OOM the record
 * keeps its pre-WP605 fate (fenced-or-lost with the group) and only the
 * heal loses coverage for it. Returns 0 when retained. Defined after the
 * coalescing index (§2); every caller holds g_delta_lock. */
static int dl_staged_keep(invfs_volume *v, uint64_t off,
                          uint8_t *rec, size_t rl,
                          const uint8_t *key, uint16_t klen);

/* Encode tombstone pad(s) over exactly `len` bytes at `out` (body after
 * the wire codecs, §1, for dl_wr16be/invfs_crc32c). */
size_t vol_delta_pad_build(uint8_t *out, size_t len);

/* Write tombstone pad(s) over one doomed span (body beside pad_build). */
static int dl_pad_span(invfs_volume *v, uint64_t off, size_t len);

/* Heal retained staged bytes in append order ahead of a fence that follows
 * a failure. WP606: doomed spans (failed mutations, caller saw FAIL) get
 * tombstone pads -- never the original bytes, so nothing resurrects --
 * while live post-failure stages are still rewritten (drop-victim heal:
 * the WP605 leg2 fix; bytes that landed are rewritten identically).
 * Best-effort: the barrier below still decides the ack. Body beside
 * pad_build. */
static void dl_staged_heal(invfs_volume *v);

void vol_delta_lock(void)
{
    pthread_mutex_lock(&g_delta_lock);
}

void vol_delta_unlock(void)
{
    pthread_mutex_unlock(&g_delta_lock);
}

/* Chain walk guard: a corrupt prev_pba cycle must not loop forever. A log
 * this long (128 GiB) is far past any fold trigger the design intends. */
/* DELTA_MAX_SEGMENTS is now in vol_delta.h */

/* WP-M14: the oldest-live-record age is the third D2 fold trigger component.
 * It is a handle clock (CLOCK_MONOTONIC seconds), not a wall clock, so a
 * system time change can neither fire nor suppress a fold. Replayed records
 * get the mount time; a live session gets the append time. */
static uint64_t dl_now_s(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec;
}

/* ------------------------------------------------------------------ */
/* 1. record + segment wire codecs                                    */
/* ------------------------------------------------------------------ */

static uint16_t dl_rd16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static void dl_wr16be(uint8_t *p, uint16_t x)
{
    p[0] = (uint8_t)(x >> 8);
    p[1] = (uint8_t)(x & 0xFF);
}
static uint32_t dl_rd32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}
static void dl_wr32be(uint8_t *p, uint32_t x)
{
    p[0] = (uint8_t)(x >> 24); p[1] = (uint8_t)(x >> 16);
    p[2] = (uint8_t)(x >> 8);  p[3] = (uint8_t)x;
}
static uint64_t dl_rd64be(const uint8_t *p)
{
    return ((uint64_t)dl_rd32be(p) << 32) | dl_rd32be(p + 4);
}
static void dl_wr64be(uint8_t *p, uint64_t x)
{
    dl_wr32be(p, (uint32_t)(x >> 32));
    dl_wr32be(p + 4, (uint32_t)x);
}
/* CRC follows the RT30/page convention: native u32, not byte-swapped. */
static uint32_t dl_rd32(const uint8_t *p)
{
    uint32_t x;
    memcpy(&x, p, sizeof x);
    return x;
}

int vol_delta_rec_parse(const uint8_t *buf, size_t len, size_t off,
                        uint16_t *klen, uint16_t *vlen, uint16_t *flags,
                        size_t *rec_len)
{
    uint16_t kl, vl, fl;
    uint32_t crc;
    size_t total;
    const uint8_t *p;

    if (!buf)
        return -1;
    if (off > len || off + INVFS_DELTA_REC_HDR_LEN > len)
        return 0;   /* not enough room for a header: clean end / short tail */
    p = buf + off;
    /* All-zero header: the zeroed padding after the last live record. This
     * has to be tested before the CRC (an all-zero header would otherwise
     * look like a zero-length key at offset 0). */
    {
        static const uint8_t zero[INVFS_DELTA_REC_HDR_LEN] = {0};
        if (memcmp(p, zero, INVFS_DELTA_REC_HDR_LEN) == 0)
            return 0;
    }
    kl = dl_rd16be(p);
    vl = dl_rd16be(p + 2);
    fl = dl_rd16be(p + 4);
    crc = dl_rd32(p + 6);
    if (kl == 0)
        return -1;                       /* an empty key is never valid */
    if (fl & (uint16_t)~(INVFS_DELTA_FLAG_DELETE | INVFS_DELTA_FLAG_PAD))
        return -1;                       /* reserved flags must be 0 */
    if ((fl & INVFS_DELTA_FLAG_DELETE) && vl != 0)
        return -1;                       /* delete records carry no value */
    /* WP606 tombstone pads are valid but inert (replay skips them): they
     * carry no value, never DELETE, and a zero filler sized to the span. */
    if (fl & INVFS_DELTA_FLAG_PAD) {
        if (vl != 0 || (fl & INVFS_DELTA_FLAG_DELETE))
            return -1;                   /* pads are content-free */
    }
    total = (size_t)INVFS_DELTA_REC_HDR_LEN + (size_t)kl + (size_t)vl;
    if (total > len - off)
        return -1;                       /* truncated record body */
    if (invfs_crc32c(p + INVFS_DELTA_REC_HDR_LEN, (size_t)kl + vl) != crc)
        return -1;                       /* torn / corrupt record */
    if (klen)    *klen = kl;
    if (vlen)    *vlen = vl;
    if (flags)   *flags = fl;
    if (rec_len) *rec_len = total;
    return 1;
}

size_t vol_delta_scan_valid(const uint8_t *buf, size_t len,
                            uint64_t *nrec, int *saw_bad)
{
    size_t off = 0, last = 0;
    uint64_t n = 0;
    int bad = 0;

    while (off < len) {
        uint16_t kl, vl, fl;
        size_t rl;
        int rc = vol_delta_rec_parse(buf, len, off, &kl, &vl, &fl, &rl);
        if (rc == 0)
            break;                       /* clean end */
        if (rc < 0) {
            bad = 1;
            break;
        }
        off += rl;
        last = off;
        n++;
    }
    if (nrec)
        *nrec = n;
    if (saw_bad)
        *saw_bad = bad;
    return last;
}

static int delta_hdr_decode(const uint8_t *raw, size_t len,
                            invfs_delta_seg_hdr *out)
{
    uint8_t tmp[INVFS_DELTA_SEG_HDR_LEN];
    uint32_t crc;

    if (len < INVFS_DELTA_SEG_HDR_LEN ||
        memcmp(raw, INVFS_DELTA_SEG_MAGIC, 4) != 0)
        return -1;
    if (dl_rd32be(raw + 4) != INVFS_DELTA_SEG_VERSION)
        return -1;
    if (dl_rd32be(raw + 8) != INVFS_DELTA_SEG_HDR_LEN)
        return -1;
    if (dl_rd32be(raw + 12) != INVFS_DELTA_SEG_BLOCKS)
        return -1;
    crc = dl_rd32(raw + 40);
    memcpy(tmp, raw, INVFS_DELTA_SEG_HDR_LEN);
    memset(tmp + 40, 0, 4);
    if (invfs_crc32c(tmp, INVFS_DELTA_SEG_HDR_LEN) != crc)
        return -1;
    if (out) {
        out->version    = INVFS_DELTA_SEG_VERSION;
        out->hdr_size   = INVFS_DELTA_SEG_HDR_LEN;
        out->seg_blocks = INVFS_DELTA_SEG_BLOCKS;
        out->seg_seq    = dl_rd64be(raw + 16);
        out->prev_pba   = dl_rd64be(raw + 24);
        out->next_pba   = dl_rd64be(raw + 32);
        out->crc32c     = crc;
        memcpy(out->magic, INVFS_DELTA_SEG_MAGIC, 4);
    }
    return 0;
}

static void delta_hdr_encode(uint8_t *raw, uint64_t seg_seq, uint64_t prev_pba)
{
    memset(raw, 0, INVFS_DELTA_SEG_HDR_LEN);
    memcpy(raw, INVFS_DELTA_SEG_MAGIC, 4);
    dl_wr32be(raw + 4, INVFS_DELTA_SEG_VERSION);
    dl_wr32be(raw + 8, INVFS_DELTA_SEG_HDR_LEN);
    dl_wr32be(raw + 12, INVFS_DELTA_SEG_BLOCKS);
    dl_wr64be(raw + 16, seg_seq);
    dl_wr64be(raw + 24, prev_pba);
    dl_wr64be(raw + 32, 0);              /* next reserved 0 (see invarifs.h) */
    {
        uint8_t tmp[INVFS_DELTA_SEG_HDR_LEN];
        memcpy(tmp, raw, INVFS_DELTA_SEG_HDR_LEN);
        memset(tmp + 40, 0, 4);
        /* native u32, matching the descriptor convention */
        {
            uint32_t crc = invfs_crc32c(tmp, INVFS_DELTA_SEG_HDR_LEN);
            memcpy(raw + 40, &crc, 4);
        }
    }
}

int delta_read_hdr(invfs_volume *v, uint64_t pba,
                          invfs_delta_seg_hdr *out)
{
    uint8_t raw[INVFS_DELTA_SEG_HDR_LEN];
    if (pba == 0 || pba >= v->sb.total_blocks)
        return -1;
    if (io_pread(&v->io, pba * (uint64_t)INVFS_BLOCK_SIZE, raw, sizeof raw) != 0)
        return -1;
    return delta_hdr_decode(raw, sizeof raw, out);
}

/* ------------------------------------------------------------------ */
/* 2. coalescing index (open addressing, linear probe, FNV-1a)         */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t *key;       /* owned copy; NULL = empty slot */
    uint16_t klen;
    uint16_t flags;
    uint16_t vlen;
    uint64_t seg;
    uint64_t off;
    uint64_t seq;
    uint64_t ins_gen;   /* di->epoch at the moment this KEY was inserted.
                         * The key set only grows by whole keys, and epoch
                         * moves exactly then, so this names "which keys are\n                         * newer than a given sorted view" without any
                         * second bookkeeping. Coalesced updates (same key)
                         * keep the original value: the key set did not
                         * change. */
} delta_slot;

struct delta_index {
    delta_slot *slot;
    size_t      cap;    /* power of two */
    size_t      used;   /* occupied slots (keys are never tombstoned) */
    /* WP117: identity of the key SET, for the per-thread sorted view that
     * vol_delta_range reads (see di_sorted_this). `inst` is unique per
     * index for the life of the process, so a view built against a freed
     * index can never be mistaken for a view of a new one; `epoch` moves
     * whenever the key set changes. */
    uint64_t    inst;
    /* Insert log, in insertion order: the slot indices of keys created since
     * the last refresh of the sorted view. Without it a refresh has to walk
     * all `cap` hash slots (measured: 4 194 304 slots, 40-70 ms per query)
     * to discover that one or two keys are new. Erases invalidate it
     * (log_stale), because they change the key set without an insert. */
    uint32_t   *ins_log;
    size_t      ins_n, ins_cap;
    int         log_stale;
    uint64_t    epoch;
};

/* WP117: instance counter, guarded by g_delta_lock (di_new is reached from
 * vol_delta_mount at open and from fold_delta_reset, both serialized). */
static uint64_t g_index_inst;

static uint32_t dl_hash(const uint8_t *p, uint16_t n)
{
    uint32_t h = 2166136261u;            /* FNV-1a 32 */
    uint16_t i;
    for (i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static struct delta_index *di_new(void)
{
    struct delta_index *di = (struct delta_index *)calloc(1, sizeof *di);
    if (!di)
        return NULL;
    di->cap = 64;
    di->slot = (delta_slot *)calloc(di->cap, sizeof *di->slot);
    if (!di->slot) {
        free(di);
        return NULL;
    }
    di->inst = ++g_index_inst;
    return di;
}

static void di_free(struct delta_index *di)
{
    size_t i;
    if (!di)
        return;
    for (i = 0; i < di->cap; i++)
        free(di->slot[i].key);
    free(di->slot);
    free(di);
}

/* Probe for a key; returns the slot index or (size_t)-1 when absent. */
static size_t di_find(const struct delta_index *di,
                      const uint8_t *key, uint16_t klen)
{
    size_t mask, i;
    if (!di || !di->cap)
        return (size_t)-1;
    mask = di->cap - 1;
    i = dl_hash(key, klen) & mask;
    for (;;) {
        const delta_slot *s = &di->slot[i];
        if (!s->key)
            return (size_t)-1;
        if (s->klen == klen && memcmp(s->key, key, klen) == 0)
            return i;
        i = (i + 1) & mask;
    }
}

static int di_grow(struct delta_index *di)
{
    size_t ncap = di->cap * 2, i;
    delta_slot *ns = (delta_slot *)calloc(ncap, sizeof *ns);
    if (!ns)
        return -1;
    for (i = 0; i < di->cap; i++) {
        delta_slot *s = &di->slot[i];
        size_t j;
        if (!s->key)
            continue;
        j = dl_hash(s->key, s->klen) & (ncap - 1);
        while (ns[j].key)
            j = (j + 1) & (ncap - 1);
        ns[j] = *s;                      /* transfer the key pointer */
    }
    free(di->slot);
    di->slot = ns;
    di->cap = ncap;
    di->epoch++;          /* WP117: every slot moved */
    /* Every slot index moved, so the insert log's entries no longer name
     * their keys -- and a view's tail entries point at the wrong slots too.
     * `inst` does NOT change on a rehash (it identifies the index instance),
     * so without this the incremental path would silently miss keys. */
    di->log_stale = 1;
    return 0;
}

/* Insert or coalesce one record. *inserted is set when the key is new.
 * Returns 0, or -1 on OOM. */
static int di_put(struct delta_index *di, const uint8_t *key, uint16_t klen,
                  uint64_t seg, uint64_t off, uint64_t seq,
                  uint16_t flags, uint16_t vlen, int *inserted)
{
    size_t mask, i;
    delta_slot *s;

    if (!di)
        return -1;
    if (inserted)
        *inserted = 0;
    if (di->used * 10 >= di->cap * 7) {
        if (di_grow(di) != 0)
            return -1;
    }
    mask = di->cap - 1;
    i = dl_hash(key, klen) & mask;
    for (;;) {
        s = &di->slot[i];
        if (!s->key) {
            uint8_t *k = (uint8_t *)malloc(klen);
            if (!k)
                return -1;
            memcpy(k, key, klen);
            s->key = k;
            s->klen = klen;
            di->used++;
            di->epoch++;      /* WP117: the key set grew */
            s->ins_gen = di->epoch;
            if (di->ins_n == di->ins_cap) {
                size_t ncap = di->ins_cap ? di->ins_cap * 2 : 64;
                uint32_t *nl = (uint32_t *)realloc(di->ins_log,
                                                   ncap * sizeof *nl);
                if (nl) { di->ins_log = nl; di->ins_cap = ncap; }
            }
            if (di->ins_n < di->ins_cap)
                di->ins_log[di->ins_n++] = (uint32_t)i;
            else
                di->log_stale = 1;   /* cannot log it: force a full rebuild */

            if (inserted)
                *inserted = 1;
            break;
        }
        if (s->klen == klen && memcmp(s->key, key, klen) == 0)
            break;                       /* coalesce: latest wins */
        i = (i + 1) & mask;
    }
    s->flags = flags;
    s->vlen = vlen;
    s->seg = seg;
    s->off = off;
    s->seq = seq;
    return 0;
}

/* WP606 retention bodies (declared beside dl_group_parse; defined here so
 * the index types above are complete). */
static int dl_staged_keep(invfs_volume *v, uint64_t off,
                          uint8_t *rec, size_t rl,
                          const uint8_t *key, uint16_t klen)
{
    delta_staged_rec *ns;
    delta_staged_rec *e;
    size_t idx;
    if (!v || !rec || rl == 0)
        return -1;
    if (v->delta_nstaged == v->delta_cstaged) {
        size_t ncap = v->delta_cstaged ? v->delta_cstaged * 2 : 16;
        ns = (delta_staged_rec *)realloc(v->delta_staged,
                                         ncap * sizeof *ns);
        if (!ns)
            return -1;
        v->delta_staged = ns;
        v->delta_cstaged = ncap;
    }
    e = &v->delta_staged[v->delta_nstaged];
    e->off = off;
    e->len = rl;
    e->bytes = rec;
    e->has_prev = 0;
    e->prev_seg = 0;
    e->prev_off = 0;
    e->prev_seq = 0;
    e->prev_flags = 0;
    e->prev_vlen = 0;
    /* Snapshot what this key resolves to BEFORE the stage below shadows
     * it (keep runs before di_put under the same lock, so this is exact).
     * A later doom restores it -- or deletes the slot when the doomed
     * stage created the key. */
    if (key && klen && v->delta_index) {
        idx = di_find(v->delta_index, key, klen);
        if (idx != (size_t)-1) {
            const delta_slot *s = &v->delta_index->slot[idx];
            e->has_prev = 1;
            e->prev_seg = s->seg;
            e->prev_off = s->off;
            e->prev_seq = s->seq;
            e->prev_flags = s->flags;
            e->prev_vlen = s->vlen;
        }
    }
    v->delta_nstaged++;
    return 0;
}

/* Backward-shift delete for the linear-probe index (keys are otherwise
 * never removed). Clears slot idx and reinserts the trailing cluster so
 * probes still terminate. Bumps the WP117 epoch: the key set changed. */
static void di_delete_at(struct delta_index *di, size_t idx)
{
    size_t mask, i, j;
    delta_slot tmp;
    if (!di || idx >= di->cap || !di->slot[idx].key)
        return;
    free(di->slot[idx].key);
    di->slot[idx].key = NULL;
    di->used--;
    di->epoch++;
    di->log_stale = 1;   /* slots shift below: the insert log is unusable */
    mask = di->cap - 1;
    i = idx;
    for (;;) {
        i = (i + 1) & mask;
        if (!di->slot[i].key)
            break;
        tmp = di->slot[i];
        di->slot[i].key = NULL;
        di->used--;
        j = dl_hash(tmp.key, tmp.klen) & mask;
        for (;;) {
            if (!di->slot[j].key) {
                di->slot[j] = tmp;
                di->used++;
                break;
            }
            j = (j + 1) & mask;
        }
    }
}

/* Roll one doomed entry's overlay back: when the index slot still names
 * this entry's span, restore the snapshotted prev ref (or delete the slot
 * when the doomed stage created the key). A newer live stage of the same
 * key supersedes -- the slot then names another span and is left alone.
 * Entries are doomed newest-first so chained stages unwind in order. */
static void dl_doom_entry(invfs_volume *v, delta_staged_rec *e)
{
    uint16_t kl, vl, fl;
    const uint8_t *key;
    size_t idx;
    uint64_t seg_pba, seg_off;
    if (!v || !e)
        return;
    if (e->bytes && e->len >= INVFS_DELTA_REC_HDR_LEN && v->delta_index) {
        kl = dl_rd16be(e->bytes);
        vl = dl_rd16be(e->bytes + 2);
        fl = dl_rd16be(e->bytes + 4);
        if (kl != 0 &&
            (size_t)INVFS_DELTA_REC_HDR_LEN + (size_t)kl + vl == e->len &&
            !(fl & INVFS_DELTA_FLAG_PAD)) {
            key = e->bytes + INVFS_DELTA_REC_HDR_LEN;
            idx = di_find(v->delta_index, key, kl);
            if (idx != (size_t)-1) {
                delta_slot *s = &v->delta_index->slot[idx];
                seg_pba = e->off / (uint64_t)INVFS_BLOCK_SIZE;
                seg_off = e->off - seg_pba * (uint64_t)INVFS_BLOCK_SIZE;
                if (s->seg == seg_pba && s->off == seg_off) {
                    if (e->has_prev) {
                        s->seg = e->prev_seg;
                        s->off = e->prev_off;
                        s->seq = e->prev_seq;
                        s->flags = e->prev_flags;
                        s->vlen = e->prev_vlen;
                        v->delta_index->epoch++;
                    } else {
                        di_delete_at(v->delta_index, idx);
                        if (v->delta_records > 0)
                            v->delta_records--;
                    }
                }
            }
        }
    }
    else {
    }
    /* The mutation bytes must never be rewritten: free them now. Only
     * off/len survive, for the tombstone pad. */
    free(e->bytes);
    e->bytes = NULL;
}

/* Doom every live retained entry (newest first): subtract from pending,
 * roll the overlay back, free the mutation bytes. Idempotent: entries
 * already doomed are skipped. Caller holds g_delta_lock. */
static void dl_doom_locked(invfs_volume *v)
{
    size_t i;
    if (!v || !v->delta_staged)
        goto mark;
    i = v->delta_nstaged;
    while (i-- > v->delta_doomed) {
        delta_staged_rec *e = &v->delta_staged[i];
        if (v->delta_pending > 0)
            v->delta_pending--;
        if (v->delta_pending_bytes >= (uint64_t)e->len)
            v->delta_pending_bytes -= (uint64_t)e->len;
        else
            v->delta_pending_bytes = 0;
        dl_doom_entry(v, e);
    }
    v->delta_doomed = v->delta_nstaged;
mark:
    if (v)
        v->delta_rewrite_needed = 1;
}

/* WP606: doom the staged set from outside the delta paths (the vol_flush /
 * vol_sync barrier failures in volume.c). Takes g_delta_lock. */
void vol_delta_doom(invfs_volume *v)
{
    if (!v)
        return;
    CD("DELTA doom begin (staged=%zu doomed=%zu pending=%d)",
       v->delta_nstaged, v->delta_doomed, v->delta_pending);
    pthread_mutex_lock(&g_delta_lock);
    dl_doom_locked(v);
    pthread_mutex_unlock(&g_delta_lock);
    CD("DELTA doom end (staged=%zu doomed=%zu pending=%d)",
       v->delta_nstaged, v->delta_doomed, v->delta_pending);
    /* WP-LEG5-STALE-MAP: the doom restored rows in the overlay, so the live
     * set is no longer the one any built reference map describes. The retire
     * drain's share-aware gate is `pba_ref_count(pba) == 0`, read off that
     * map -- so a block the RESTORED row names reads as unreferenced and is
     * freed. That is leg5's shape exactly: rows staged under a refused fence,
     * the later commit retires the previous version's blocks, the doom brings
     * the previous version back, the drain frees its segments, the seal
     * re-uses them, and the file ends up EIO.
     *
     * Outside the delta lock on purpose: this takes g_pba_ref_mu, and the
     * map's own rebuild holds that lock while it walks rows (delta locks) --
     * the reverse order here would deadlock. */
    pba_ref_invalidate(v);
}

/* WP607 retire list bodies. Span capture + liveness match run under
 * g_delta_lock; the actual frees run after unlock (vol_free_blocks and
 * the pba map take their own locks). A mismatch at drain drops the entry
 * (leak to the sweep orphan collector): never free on doubt. */
static void dl_retire_free_ent(delta_retire_ent *e)
{
    if (!e)
        return;
    free(e->key);
    free(e->pbas);
    free(e->keep);
    memset(e, 0, sizeof *e);
}

/* Snapshot the live span+seq for key (caller just staged the superseding
 * row). Returns 0 with seg/off/seq set, -1 when the key is absent (normal
 * for row-delete retirements: the tombstone span is not needed, absence
 * at drain is the liveness signal). */
static int dl_retire_span(invfs_volume *v, const uint8_t *key, uint16_t klen,
                          uint64_t *seg, uint64_t *off, uint64_t *seq)
{
    size_t idx;
    if (!v || !v->delta_index)
        return -1;
    idx = di_find(v->delta_index, key, klen);
    if (idx == (size_t)-1)
        return -1;
    *seg = v->delta_index->slot[idx].seg;
    *off = v->delta_index->slot[idx].off;
    *seq = v->delta_index->slot[idx].seq;
    return 0;
}

/* Rebase pending supersede entries for key to a newer span (caller holds
 * g_delta_lock). A row superseded twice (A->B->C) would otherwise drop B's
 * entry at drain (slot already names C) and leak A's blocks until a sweep:
 * the content is still dead, only the witness span moved, so entries follow
 * the key. Delete-kind entries are tombstone-bound and never rebased. */
static void dl_retire_rebase(invfs_volume *v, const uint8_t *key,
                             uint16_t klen, uint64_t seg, uint64_t off,
                             uint64_t seq)
{
    size_t i;
    if (!v || !key)
        return;
    for (i = 0; i < v->delta_nretire; i++) {
        delta_retire_ent *o = &v->delta_retire[i];
        if (o->del || o->klen != klen || !o->key)
            continue;
        if (memcmp(o->key, key, klen) != 0)
            continue;
        o->seg = seg;
        o->off = off;
        o->seq = seq;
    }
}

/* Append (takes g_delta_lock). Over-cap entries are dropped loudly (leak). */
/* Diagnostic (INVFS_DEBUG_RETIRE=1): how many entries the retire queue
 * receives and how many blocks the drain actually gives back. A leak with
 * pushes==0 means nothing registered the supersession at all; pushes>0 with
 * a small freed count means the drain refused (see its own message). */
static unsigned long long g_dbg_retire_push, g_dbg_retire_push_blk,
                          g_dbg_retire_freed_blk;
#define DBG_RETIRE() (getenv("INVFS_DEBUG_RETIRE") != NULL)

static void dl_retire_push(invfs_volume *v, delta_retire_ent *e)
{
    delta_retire_ent *nr;
    if (!v || !e)
        return;
    g_dbg_retire_push++;
    g_dbg_retire_push_blk += e->npbas ? (unsigned long long)e->npbas : 1ull;
    if (DBG_RETIRE())
        fprintf(stderr, "[retire] push #%llu: %s %llu pba(s)\n",
                g_dbg_retire_push, e->has_recipe ? "recipe" : "pbas",
                (unsigned long long)(e->has_recipe ? 1ull : e->npbas));
    pthread_mutex_lock(&g_delta_lock);
    if (v->delta_nretire >= VOL_DELTA_RETIRE_MAX) {
        v->delta_retire_dropped++;
        fprintf(stderr, "invfs: retire list full (%llu dropped); "
                "sweep reclaims the leaked blocks\n",
                (unsigned long long)v->delta_retire_dropped);
        pthread_mutex_unlock(&g_delta_lock);
        dl_retire_free_ent(e);
        return;
    }
    if (v->delta_nretire == v->delta_cretire) {
        size_t ncap = v->delta_cretire ? v->delta_cretire * 2 : 16;
        nr = (delta_retire_ent *)realloc(v->delta_retire,
                                         ncap * sizeof *nr);
        if (!nr) {
            v->delta_retire_dropped++;
            fprintf(stderr, "invfs: retire list OOM; sweep reclaims\n");
            pthread_mutex_unlock(&g_delta_lock);
            dl_retire_free_ent(e);
            return;
        }
        v->delta_retire = nr;
        v->delta_cretire = ncap;
    }
    /* WP607 chains: pending supersedes of keys staged by this same record
     * (e carries its own span) follow it -- their content is still dead.
     * Skip when the span capture itself missed (all-zero): rebasing to a
     * void span would orphan entries that still match. */
    if (!e->del && e->key && (e->seg != 0 || e->off != 0 || e->seq != 0))
        dl_retire_rebase(v, e->key, e->klen, e->seg, e->off, e->seq);
    v->delta_retire[v->delta_nretire++] = *e;
    pthread_mutex_unlock(&g_delta_lock);
}

void vol_retire_recipe(invfs_volume *v, uint64_t inode_id,
                       const uint8_t recipe_addr[INVFS_RECIPE_ADDR_LEN],
                       int del)
{
    delta_retire_ent e;
    uint8_t kb[8];
    static const uint8_t zero_addr[INVFS_RECIPE_ADDR_LEN] = {0};
    if (!v || !recipe_addr ||
        memcmp(recipe_addr, zero_addr, INVFS_RECIPE_ADDR_LEN) == 0)
        return;   /* nothing retired: zero address names no blocks */
    memset(&e, 0, sizeof e);
    vol_inode_row_key(inode_id, kb);
    e.key = (uint8_t *)malloc(sizeof kb);
    if (!e.key)
        return;   /* OOM: leak to sweep, same as over-cap */
    memcpy(e.key, kb, sizeof kb);
    e.klen = sizeof kb;
    e.del = del ? 1 : 0;
    memcpy(e.recipe, recipe_addr, INVFS_RECIPE_ADDR_LEN);
    e.has_recipe = 1;
    pthread_mutex_lock(&g_delta_lock);
    if (dl_retire_span(v, kb, sizeof kb, &e.seg, &e.off, &e.seq) != 0) {
        e.seg = e.off = e.seq = 0;   /* absent (delete retirements) */
    }
    pthread_mutex_unlock(&g_delta_lock);
    dl_retire_push(v, &e);
}

void vol_retire_pbas(invfs_volume *v, uint64_t inode_id,
                     const uint64_t *pbas, size_t npbas,
                     const uint64_t *keep, size_t nkeep)
{
    delta_retire_ent e;
    uint8_t kb[8];
    if (!v || !pbas || npbas == 0)
        return;
    memset(&e, 0, sizeof e);
    vol_inode_row_key(inode_id, kb);
    e.key = (uint8_t *)malloc(sizeof kb);
    if (!e.key)
        return;
    memcpy(e.key, kb, sizeof kb);
    e.klen = sizeof kb;
    e.pbas = (uint64_t *)malloc(npbas * sizeof *e.pbas);
    if (!e.pbas) {
        free(e.key);
        return;
    }
    memcpy(e.pbas, pbas, npbas * sizeof *e.pbas);
    e.npbas = npbas;
    if (keep && nkeep) {
        e.keep = (uint64_t *)malloc(nkeep * sizeof *e.keep);
        if (!e.keep) {
            free(e.key);
            free(e.pbas);
            return;
        }
        memcpy(e.keep, keep, nkeep * sizeof *e.keep);
        e.nkeep = nkeep;
    }
    pthread_mutex_lock(&g_delta_lock);
    if (dl_retire_span(v, kb, sizeof kb, &e.seg, &e.off, &e.seq) != 0) {
        e.seg = e.off = e.seq = 0;
    }
    pthread_mutex_unlock(&g_delta_lock);
    dl_retire_push(v, &e);
}

static int dl_retire_defer_push_locked(invfs_volume *v, const delta_retire_ent *e)
{
    if (v->deferred_nretire == v->deferred_cretire) {
        size_t nc = v->deferred_cretire ? v->deferred_cretire * 2 : 32;
        delta_retire_ent *na = (delta_retire_ent *)realloc(
            v->deferred_retire, nc * sizeof *na);
        if (!na)
            return -1;
        v->deferred_retire = na;
        v->deferred_cretire = nc;
    }
    v->deferred_retire[v->deferred_nretire++] = *e;
    return 0;
}

static int dl_retire_matches_sweep(invfs_volume *v, const delta_retire_ent *e)
{
    uint64_t sw_ino = __atomic_load_n(&v->sweep_active_inode, __ATOMIC_ACQUIRE);
    uint8_t sw_kb[8];
    if (!sw_ino || !e || !e->key || e->klen != sizeof sw_kb)
        return 0;
    vol_inode_row_key(sw_ino, sw_kb);
    return memcmp(e->key, sw_kb, sizeof sw_kb) == 0;
}

/* Take all eligible deferred retire entries (excluding the currently active
 * lock-free sweep inode, if any) and append them into (*list, *n). */
static void dl_retire_take_deferred(invfs_volume *v, delta_retire_ent **list,
                                    size_t *n)
{
    delta_retire_ent *def = NULL;
    size_t ndef = 0, keep_n = 0, i;
    pthread_mutex_lock(&g_delta_lock);
    if (v->deferred_nretire > 0) {
        def = (delta_retire_ent *)malloc(v->deferred_nretire * sizeof *def);
        if (def) {
            for (i = 0; i < v->deferred_nretire; i++) {
                if (dl_retire_matches_sweep(v, &v->deferred_retire[i]))
                    v->deferred_retire[keep_n++] = v->deferred_retire[i];
                else
                    def[ndef++] = v->deferred_retire[i];
            }
            v->deferred_nretire = keep_n;
        }
    }
    pthread_mutex_unlock(&g_delta_lock);
    if (!def || ndef == 0) {
        free(def);
        return;
    }
    if (*n == 0) {
        free(*list);
        *list = def;
        *n = ndef;
        return;
    }
    delta_retire_ent *merged = (delta_retire_ent *)realloc(
        *list, (*n + ndef) * sizeof *merged);
    if (!merged) {
        pthread_mutex_lock(&g_delta_lock);
        for (i = 0; i < ndef; i++)
            if (dl_retire_defer_push_locked(v, &def[i]) != 0)
                dl_retire_free_ent(&def[i]);
        pthread_mutex_unlock(&g_delta_lock);
        free(def);
        return;
    }
    memcpy(merged + *n, def, ndef * sizeof *def);
    *list = merged;
    *n += ndef;
    free(def);
}

/* Drain at a successful fence (caller holds g_delta_lock): move entries
 * whose mutation is still live into `out` (caller frees them after
 * unlock), drop the rest in place. Supersede: slot must still name the
 * recorded span+seq. Delete: the slot must still carry the DELETE
 * tombstone of the SAME generation (recorded span+seq); a stale entry
 * from a doomed fence must drop even when the flag is re-armed. */
static void dl_retire_collect(invfs_volume *v, delta_retire_ent **out,
                              size_t *nout)
{
    delta_retire_ent *live = NULL;
    size_t nlive = 0, i;
    *out = NULL;
    *nout = 0;
    if (!v || v->delta_nretire == 0)
        return;
    live = (delta_retire_ent *)malloc(v->delta_nretire * sizeof *live);
    if (!live)
        return;   /* OOM: leave the list for the next fence */
    for (i = 0; i < v->delta_nretire; i++) {
        delta_retire_ent *e = &v->delta_retire[i];
        size_t idx = (size_t)-1;
        int still_live = 0;
        if (v->delta_index && e->key)
            idx = di_find(v->delta_index, e->key, e->klen);
        if (e->del) {
            /* Row-delete retirement: the delete stages a tombstone-flagged
             * slot (di_put updates in place, never removes), so live means
             * the slot still carries DELETE -- of the same generation.
             * WP630: a fence-failure doom rewinds the slot (dl_doom_entry
             * restores prev or deletes it) but never touches delta_retire,
             * so a recreated and re-unlinked row re-arms DELETE under a
             * NEWER span+seq while the stale entry is still queued. Firing
             * it would charge pba_ref a second time for blocks the newer
             * entry already owns (double -1: floor at 0, double bitmap
             * free, live-sharer blocks freed under EIO). Require the
             * recorded tombstone triple to match, exactly like supersedes.
             * Entries whose span capture missed (all-zero: no tombstone
             * was staged, e.g. an overlay-absent delete) keep the legacy
             * flag-only test -- a genuine tombstone always has seq >= 1,
             * so the fallback can never match a live generation. */
            if (idx != (size_t)-1 &&
                (v->delta_index->slot[idx].flags &
                 INVFS_DELTA_FLAG_DELETE)) {
                if (e->seg == 0 && e->off == 0 && e->seq == 0) {
                    still_live = 1;
                } else {
                    const delta_slot *s = &v->delta_index->slot[idx];
                    still_live = (s->seg == e->seg && s->off == e->off &&
                                  s->seq == e->seq);
                }
            }
        } else if (idx != (size_t)-1) {
            delta_slot *s = &v->delta_index->slot[idx];
            /* Supersede retirement: the entry was staged AFTER the row
             * committed, so the slot carried the recorded triple at that
             * moment. Equal means the row still names that version and the
             * entry's old segments are dead -> fire.
             *
             * A LATER supersede (s->seq > e->seq, seq is the monotonic
             * v->delta_seq) leaves the entry's old segments dead TOO, so it
             * must still fire. The equality-only test dropped exactly those,
             * which is the unclaimed-blocks leak: measured 18.3 MiB right
             * after writing two 256 MiB images, 13.6 MiB permanently after
             * six sweeps and `--realize` (impl_docs/BUG-RECLAIM-UNCLAIMED.md).
             * Firing over a newer row is safe because dl_retire_free_list
             * still checks the entry's keep-set and pba_ref_count per block,
             * so a share or a block the newer row still names is spared.
             *
             * A REWOUND slot (a doomed fence restored the previous version,
             * s->seq < e->seq) may name the old recipe again -> do NOT fire.
             * Entries whose span capture missed (all-zero triple) keep the
             * legacy equality test. */
            if (e->seg == 0 && e->off == 0 && e->seq == 0)
                still_live = (s->seg == e->seg && s->off == e->off &&
                              s->seq == e->seq);
            else
                still_live = (s->seq >= e->seq);
        }
        if (still_live) {
            if (dl_retire_matches_sweep(v, e)) {
                if (dl_retire_defer_push_locked(v, e) != 0)
                    live[nlive++] = *e;
            } else {
                live[nlive++] = *e;
            }
        } else {
            dl_retire_free_ent(e);   /* unwound: blocks stay allocated */
        }
        /* CORRUPT_DEBUG: the verdict itself, with the two numbers it is made
         * from. "still_live" here does not mean the row is live -- it means
         * the superseding row is GONE (seq >= e->seq) or the slot still names
         * it. Reading the pair next to the free is the only way to see which
         * branch discharged a block (leg5: a free after a refused fence). */
        CD("RETIRE collect key_ino=%llu del=%d npbas=%zu e_seq=%llu e_seg=%llu "
           "s_seq=%llu s_seg=%llu live=%d",
           (unsigned long long)(e->klen >= 8 ?
               ((uint64_t)e->key[0] << 56 | (uint64_t)e->key[1] << 48 |
                (uint64_t)e->key[2] << 40 | (uint64_t)e->key[3] << 32 |
                (uint64_t)e->key[4] << 24 | (uint64_t)e->key[5] << 16 |
                (uint64_t)e->key[6] << 8 | (uint64_t)e->key[7]) : 0),
           e->del, e->npbas, (unsigned long long)e->seq,
           (unsigned long long)e->seg,
           (unsigned long long)(idx != (size_t)-1 ?
               v->delta_index->slot[idx].seq : 0),
           (unsigned long long)(idx != (size_t)-1 ?
               v->delta_index->slot[idx].seg : 0),
           still_live);
    }
    free(v->delta_retire);
    v->delta_retire = NULL;
    v->delta_nretire = 0;
    v->delta_cretire = 0;
    *out = live;
    *nout = nlive;
}

/* Free collected entries (OUTSIDE g_delta_lock). Recipe form reuses the
 * synchronous resolver; pba form replays the commit's share-aware loop
 * against the live map (shares that appeared since retire are spared). */
/* WP630-OWN-REFS: charge the references a retire entry still holds, BEFORE its
 * own -1s land.
 *
 * The REBUILD path rebuilds the reference map from the LIVE rows. A retire
 * entry's row is already gone by then -- staging a retire is what an unlink
 * does -- so the rebuild under-counts by exactly the occurrences the entry is
 * about to decrement. The -1 then does not discharge the entry's own reference,
 * it eats somebody else's. Measured on leg 2 of
 * tools/test-fence-doom-doubleretire.sh: A and B share pba 8706, unlink A, the
 * rebuild sees only B (n=1), A's release drives the count to 0 and B's segment
 * is freed under a live B ("shared pba refcount 0 under live sharer").
 *
 * The filters mirror free_recipe_level exactly (skip zero, keep_pba, TEXT, and
 * a pba repeated inside one recipe; recurse into child recipes) because the
 * charge and the decrement must be the SAME set. A charge set that is merely
 * close is how a count drifts one way and a free drifts the other.
 *
 * Returns 0 when everything was charged, -1 when a recipe could not be
 * resolved -- the caller then drops the batch, so blocks stay allocated rather
 * than being freed against a map that is still short.
 */
static int charge_recipe_refs(invfs_volume *v, const invfs_ast_block_entry *ents,
                              size_t n, const uint8_t *chld, uint32_t n_chld,
                              uint64_t keep_pba, unsigned depth)
{
    size_t i, k;
    for (i = 0; i < n; i++) {
        uint64_t pba = ents[i].pba;
        int dup = 0;

        if (ents[i].algo == INVFS_ALGO_CHILD) {
            uint8_t *cblob = NULL;
            size_t cblen = 0, cn = 0;
            invfs_ast_hdr cah;
            const invfs_ast_block_entry *cents = NULL;
            const uint8_t *cchld = NULL;
            uint32_t cnchld = 0;
            int rc;

            if (depth + 1 > INVFS_AST_CHILD_DEPTH_MAX || !chld ||
                ents[i].block_id >= n_chld)
                return -1;
            if (vol_recipe_load(v, chld + (size_t)ents[i].block_id *
                                       sizeof(invfs_ast_child_ref),
                                &cblob, &cblen) != 0 || !cblob)
                return -1;
            if (vol_ast_recipe_parse(cblob, cblen, &cah, &cents, &cn) != 0 ||
                !cents ||
                vol_ast_recipe_children(cblob, cblen, &cah, &cchld,
                                        &cnchld) != 0) {
                vol_ast_recipe_parsed_free(&cah, cents);
                free(cblob);
                return -1;
            }
            rc = charge_recipe_refs(v, cents, cn, cchld, cnchld, keep_pba,
                                    depth + 1);
            vol_ast_recipe_parsed_free(&cah, cents);
            free(cblob);
            if (rc != 0)
                return -1;
            continue;
        }
        if (!pba || pba == keep_pba)
            continue;
        if (ents[i].zone == INVFS_ZONE_TEXT)
            continue;
        for (k = 0; k < i; k++) {
            if (ents[k].pba == pba && ents[k].algo != INVFS_ALGO_CHILD &&
                ents[k].zone != INVFS_ZONE_TEXT && ents[k].pba != keep_pba) {
                dup = 1;   /* the decrement side skips the repeat too */
                break;
            }
        }
        if (dup)
            continue;
        pba_ref_modify(v, pba, +1);
    }
    return 0;
}

static void dl_retire_free_list(invfs_volume *v, delta_retire_ent *list,
                                size_t n, int allow_rebuild)
{
    size_t i, j, k;
    int need_map = 0, all_pba = 1;
    dl_retire_take_deferred(v, &list, &n);
    if (n == 0) {
        free(list);
        return;
    }
    for (i = 0; i < n; i++) {
        /* WP-IO-LOCK: a RECIPE-form entry frees through the same counts as a
         * pba-form one (vol_free_recipe_blocks -> pba_ref_count per unique
         * pba), so it needs the same exact map. It used to get one only
         * because the sweep rebuilt the map before every file's publish; the
         * last file's rebuild was always one publish stale, which is the
         * trailing leak BUG-RECLAIM-UNCLAIMED measured at 2.6/1.4 MiB under
         * lazy_reclaim=0. Counting them here rebuilds ONCE for the batch,
         * where the live set already excludes everything being retired. */
        if (list[i].has_recipe) {
            need_map = 1;
            all_pba = 0;          /* a recipe needs loading: rebuild */
            break;
        }
        if (list[i].pbas && list[i].npbas)
            need_map = 1;
        else
            all_pba = 0;
    }
    if (need_map && (!all_pba || !vol_pba_is_ready(v))) {
        if (!allow_rebuild && v->lazy_reclaim && !vol_pba_is_ready(v)) {
            /* Under lazy_reclaim=1, do not stall vol_flush / 1 Hz FUSE tick
             * under g_io_lock with a whole-namespace pba_ref rebuild. Retain
             * the already-fenced retire entries until pba_ref becomes ready
             * or vol_retire_drain_deferred / vol_retire_drain_all runs. */
            pthread_mutex_lock(&g_delta_lock);
            for (i = 0; i < n; i++) {
                if (dl_retire_defer_push_locked(v, &list[i]) != 0)
                    dl_retire_free_ent(&list[i]);
            }
            pthread_mutex_unlock(&g_delta_lock);
            free(list);
            return;
        }
        if (getenv("INVFS_DEBUG_RETIRE"))
            fprintf(stderr, "[retire] path=REBUILD need_map=%d all_pba=%d ready=%d\n",
                    need_map, all_pba, vol_pba_is_ready(v));
        /* WP-IO-LOCK: the walk is now paid ONCE, in the warmup thread,
         * instead of once per batch on this path.
         *
         * The rebuild landed here because lazy_reclaim=1 does not maintain
         * the map incrementally, so the counts in hand over-count and
         * free_recipe_level's `pba_ref_count(pba) == 0` gate refuses exactly
         * the blocks an entry was staged to give back. That is a LEAK, not a
         * wrong free -- the safe direction -- and paying a whole-namespace
         * walk for it measured 4.8 s per rebuild and 0.55 s per small file
         * on a grown volume (100 files: 72.58 s inside 15 rebuilds;
         * impl_docs/BENCH-OPTIMISATION.md).
         *
         * Waiting for the warmup thread is the same walk, the same exact
         * answer, off this thread: pba_ref_ensure under nice(19), already
         * started at mount under lazy_reclaim=1, so the first drain waits
         * for a walk that is usually already running and every later drain
         * finds the map ready and pays nothing at all.
         *
         * Dropping the batch instead (the first cut of this change) is NOT
         * equivalent and must not come back: the freed blocks stay allocated
         * and invf-fsck calls the volume damaged where the dedupe suite
         * expects clean -- a deferral leaks space that nothing collects
         * before a sweep. Once the map is exact, the free loop below serves
         * BOTH forms: pba-form through the REPLAY branch (one -1 per
         * occurrence), recipe-form through free_recipe_level (vol_ast.c:374,
         * one -1 per unique pba, free only at 0). Readiness is what makes
         * that provable: on && !stale means every count came from the live
         * set and nothing has been published behind it.
         *
         * INVFS_RETIRE_SYNC_REBUILD=1 restores the synchronous rebuild for an
         * A/B on any machine; the knob below is the only difference. */
        /* lazy_reclaim means "the map is NOT maintained incrementally", not
         * "it can be trusted without a rebuild": every -1 in the unlink and
         * write paths is skipped under it (vol_dirs.c, vol_sweep.c:1500), so
         * the map in hand still counts the superseded row's pbas as live and
         * the pba_ref_count() gate below refuses EXACTLY the blocks the entry
         * was staged to give back. Skipping the rebuild here therefore made
         * the whole retire drain a no-op in the default configuration:
         * measured 18.5 MiB unclaimed right after writing two 256 MiB
         * images, 13.6 MiB still there after six sweeps and `--realize`,
         * 2.6 MiB / 1.4 MiB with INVFS_LAZY_RECLAIM=0 on the same corpus
         * (impl_docs/BUG-RECLAIM-UNCLAIMED.md).
         *
         * Rebuilding is the SAFE direction by the map's own contract
         * (volume_internal.h: without the rebuild the count reads 0 for a pba
         * a live recipe still names -- the wrong-free direction): counts come
         * from the live set, so a block a live recipe names keeps count >= 1
         * and is spared here. The drain runs at a fence or at close, so this
         * walk is off the write hot path; lazy_reclaim keeps the MOUNT instant,
         * which is what it is for.
         *
         * WP-RETIRE-WAIT: the walk is still paid, but ONCE and in the warmup
         * thread instead of once per batch on this path. Dropping the batch
         * instead (measured, and what the first cut of this change did) is NOT
         * equivalent: the freed blocks stay allocated, and invf-fsck calls the
         * volume damaged where the dedupe suite expects clean -- the deferral
         * leaks space that nothing collects before a sweep. Waiting keeps the
         * exact answer the rebuild gave, with the walk off this thread. */
        int ready = 0;
        if (all_pba && !getenv("INVFS_RETIRE_SYNC_REBUILD")) {
            vol_pba_warmup_start(v);
            vol_pba_warmup_wait(v);
            ready = vol_pba_is_ready(v);
        }
        if (!ready) {
            pba_ref_reset(v);
            /* WP-LEG5-REBUILD-FAILED: the return value matters. A rebuild that
             * could not complete leaves an EMPTY (or partial) map, and the free
             * loop below then reads pba_ref_count() == 0 for every block -- which
             * is the wrong-free direction this map exists to prevent. "Never free
             * on doubt" has to be enforced here, at the only place where the doubt
             * is created: drop the batch (the blocks leak to the orphan collector,
             * which is the safe direction) and say so once. */
            if (pba_ref_ensure(v) != 0) {
                static int warned;
                if (DBG_RETIRE() || !warned) {
                    fprintf(stderr, "invfs: retire: the reference map could not be "
                            "rebuilt (a live row would not read), so %zu stale "
                            "retire entr%s stay allocated rather than risk freeing "
                            "blocks a live recipe names\n", n,
                            n == 1 ? "y" : "ies");
                    warned = 1;
                }
                for (i = 0; i < n; i++)
                    dl_retire_free_ent(&list[i]);
                free(list);
                return;
            }
        }
        /* WP630-OWN-REFS: the rebuild counted the LIVE rows; the entries in
         * `list` are the rows that no longer exist. Charge what they still
         * own before the -1s land, or each -1 discharges a survivor's
         * reference (measured: leg 2 of the fence-doom suite).  Runs after
         * EITHER build (the warmup walk and the synchronous rebuild count the
         * same thing), so the charge has to stay outside both. */
        {
            int bad = 0;
            for (i = 0; i < n && !bad; i++) {
                delta_retire_ent *e = &list[i];
                if (e->has_recipe) {
                    uint8_t *blob = NULL;
                    size_t blen = 0, ne = 0;
                    invfs_ast_hdr ah;
                    const invfs_ast_block_entry *ents = NULL;
                    const uint8_t *chld = NULL;
                    uint32_t nchld = 0;

                    memset(&ah, 0, sizeof ah);
                    if (vol_recipe_load(v, e->recipe, &blob, &blen) != 0 ||
                        !blob ||
                        vol_ast_recipe_parse(blob, blen, &ah, &ents, &ne) != 0 ||
                        !ents ||
                        vol_ast_recipe_children(blob, blen, &ah, &chld,
                                                &nchld) != 0) {
                        bad = 1;
                    } else if (charge_recipe_refs(v, ents, ne, chld, nchld,
                                                  0, 0) != 0) {
                        bad = 1;
                    }
                    vol_ast_recipe_parsed_free(&ah, ents);
                    free(blob);
                }
                /* PBA-FORM entries are NOT charged here: under this branch
                 * their -1 never runs (only the REPLAY branch decrements, and
                 * the free loop below only reads the count), so a charge would
                 * have no partner and the blocks would never come back --
                 * measured as 'dedupe did not merge' (free 7589 -> 7589) when
                 * this branch charged both forms. */
            }
            if (bad) {
                static int warned2;
                if (DBG_RETIRE() || !warned2) {
                    fprintf(stderr, "invfs: retire: a recipe in the batch "
                            "would not resolve for the reference charge, so "
                            "%zu entr%s stay allocated rather than risk "
                            "freeing blocks a live recipe names\\n",
                            n, n == 1 ? "y" : "ies");
                    warned2 = 1;
                }
                for (i = 0; i < n; i++)
                    dl_retire_free_ent(&list[i]);
                free(list);
                return;
            }
        }
    } else if (need_map) {
        /* WP-IO-LOCK: replay the retire instead of rebuilding. Reached only
         * with a READY map (the branch above took every other case), and the
         * entries it acts on are PBA-FORM: the commit/remap/dedupe/migrate
         * shape, the exact superseded set, one entry per old AST block entry,
         * TEXT recorded as 0 -- see vol_write.c's old_pbas. The map being
         * READY is what makes this provable rather than hopeful:
         *
         *   - the commit applied +1 for every segment the NEW recipe names
         *     and then pba_ref_validate(v) cleared the stale mark;
         *   - ready therefore means nothing published behind the map since
         *     then, and the map's counts for these old pbas came from the
         *     build that last saw them live (a rebuild always counts the
         *     current live set, and any build that happened after a supersede
         *     would have consumed these entries in its own batch --
         *     dl_retire_collect takes ALL live entries at once);
         *   - so one -1 per old occurrence (the build counts per entry, not
         *     per unique block) restores exactness, and the free loop below
         *     reads the true remaining count.
         *
         * Anything recipe-form, a map that is absent, or a map marked stale
         * takes the rebuild above -- the same answer, one walk for the whole
         * batch rather than one per swept file. */
        for (i = 0; i < n; i++) {
            delta_retire_ent *e = &list[i];
            if (!e->pbas)
                continue;
            for (j = 0; j < e->npbas; j++)
                if (e->pbas[j]) {
                    if (getenv("INVFS_DEBUG_RETIRE"))
                        fprintf(stderr, "[retire] path=REPLAY -1 pba=%llu (count before %u)\n",
                                (unsigned long long)e->pbas[j],
                                pba_ref_count(v, e->pbas[j]));
                    pba_ref_modify(v, e->pbas[j], -1);
                }
        }
    }
    for (i = 0; i < n; i++) {
        delta_retire_ent *e = &list[i];
        if (DBG_RETIRE())
            fprintf(stderr, "[retire] drain ent %zu: %s %llu pba(s)\n", i,
                    e->has_recipe ? "recipe" : "pbas",
                    (unsigned long long)(e->has_recipe ? 1ull : e->npbas));
        if (e->has_recipe) {
            if (vol_free_recipe_blocks(v, e->recipe, 0) != 0)
                fprintf(stderr, "invfs: retire: recipe no longer "
                        "resolves; blocks stay allocated\n");
        } else if (e->pbas) {
            for (j = 0; j < e->npbas; j++) {
                uint64_t pba = e->pbas[j];
                int keep = 0;
                if (!pba)
                    continue;
                for (k = 0; k < j; k++) {
                    if (e->pbas[k] == pba) {
                        keep = 1;
                        break;
                    }
                }
                if (!keep && e->keep) {
                    for (k = 0; k < e->nkeep; k++) {
                        if (e->keep[k] == pba) {
                            keep = 1;
                            break;
                        }
                    }
                }
                if (!keep && pba_ref_count(v, pba) == 0) {
                    uint64_t plen = 0;
                    if (seg_extent_checked(v, pba, &plen) == 0 && plen > 0) {
                        vol_free_blocks(v, pba, plen);
                        g_dbg_retire_freed_blk += plen;
                    }
                }
            }
        }
        dl_retire_free_ent(e);
    }
    free(list);
    if (DBG_RETIRE())
        fprintf(stderr, "[retire] drained %zu ent(s); pushes=%llu "
                        "(~%llu blk); freed %llu blk (all drains so far)\n",
                n, g_dbg_retire_push, g_dbg_retire_push_blk,
                g_dbg_retire_freed_blk);
}

/* WP606 tombstone pad bodies (here for dl_wr16be/invfs_crc32c, §1). */
size_t vol_delta_pad_build(uint8_t *out, size_t len)
{
    size_t done = 0;
    if (!out || len < (size_t)INVFS_DELTA_REC_HDR_LEN + 1)
        return 0;
    while (done < len) {
        size_t rem = len - done;
        uint16_t kl;
        uint32_t crc;
        uint8_t *p = out + done;
        if (rem - INVFS_DELTA_REC_HDR_LEN <= 0xFFFFu) {
            kl = (uint16_t)(rem - INVFS_DELTA_REC_HDR_LEN);
        } else {
            /* Leave 0 or >= 11 bytes for the tail: full-size chunks are
             * 65535, so the remainder after one is rem - 65535, which
             * exceeds 10 whenever this branch runs (rem > 65545). */
            kl = (uint16_t)(0xFFFFu - INVFS_DELTA_REC_HDR_LEN);
        }
        dl_wr16be(p, kl);
        dl_wr16be(p + 2, 0);
        dl_wr16be(p + 4, INVFS_DELTA_FLAG_PAD);
        memset(p + INVFS_DELTA_REC_HDR_LEN, 0, kl);
        crc = invfs_crc32c(p + INVFS_DELTA_REC_HDR_LEN, kl);
        memcpy(p + 6, &crc, 4);
        done += (size_t)INVFS_DELTA_REC_HDR_LEN + kl;
    }
    return done;
}

/* WP607: drain pending retire entries outside any fence (close path and
 * the drain early-return). The rows they key on are already durable
 * there (a covering barrier fenced them before retention was freed), so
 * no barrier is needed -- collect under the lock, free after it. */
void vol_retire_drain_all(invfs_volume *v)
{
    delta_retire_ent *rd = NULL;
    size_t nrd = 0;
    if (!v)
        return;
    pthread_mutex_lock(&g_delta_lock);
    dl_retire_collect(v, &rd, &nrd);
    pthread_mutex_unlock(&g_delta_lock);
    dl_retire_free_list(v, rd, nrd, 1);
}

size_t vol_retire_deferred_count(invfs_volume *v)
{
    size_t n = 0;
    if (!v) return 0;
    pthread_mutex_lock(&g_delta_lock);
    n = v->deferred_nretire + v->delta_nretire;
    pthread_mutex_unlock(&g_delta_lock);
    return n;
}

void vol_retire_drain_deferred(invfs_volume *v)
{
    if (!v) return;
    (void)vol_delta_drain(v);
    dl_retire_free_list(v, NULL, 0, 1);
}

int vol_retire_drain_deferred_mt(invfs_volume *v, const vol_sweep_lock_ops *ops)
{
    if (!v) return -1;
    if (vol_delta_drain(v) != 0)
        return -1;
    if (vol_retire_deferred_count(v) == 0)
        return 0;
    if (ops && vol_pba_ensure_mt(v, ops) != 0)
        return -1;
    if (ops && ops->should_stop && ops->should_stop(ops->ctx))
        return -1;
    dl_retire_free_list(v, NULL, 0, 1);
    return 0;
}

static int dl_pad_span(invfs_volume *v, uint64_t off, size_t len)
{
    uint8_t *pad;
    int rc = -1;
    if (!v || len < (size_t)INVFS_DELTA_REC_HDR_LEN + 1)
        return -1;
    pad = (uint8_t *)malloc(len);
    if (!pad)
        return -1;
    if (vol_delta_pad_build(pad, len) != len) {
        free(pad);
        return -1;
    }
    if (io_pwrite(&v->io, off, pad, len) == 0)
        rc = 0;
    free(pad);
    return rc;
}

static void dl_staged_heal(invfs_volume *v)
{
    size_t i, n;
    if (!v || !v->delta_staged)
        return;
    n = v->delta_doomed < v->delta_nstaged ? v->delta_doomed
                                            : v->delta_nstaged;
    for (i = 0; i < n; i++) {
        (void)dl_pad_span(v, v->delta_staged[i].off,
                          v->delta_staged[i].len);
    }
    for (i = n; i < v->delta_nstaged; i++) {
        if (!v->delta_staged[i].bytes)
            continue;
        if (io_pwrite(&v->io, v->delta_staged[i].off,
                      v->delta_staged[i].bytes,
                      v->delta_staged[i].len) != 0)
            break;   /* the barrier below reports the failure */
    }
}

/* WP607: heal retained spans ahead of a fence the delta paths do not own
 * (close-flush, fold, anchor). See vol_delta.h. Best-effort trylock: the
 * anchor runs inside mbuf_rt30_store, which delta appends call under the
 * lock -- blocking there self-deadlocks (non-recursive mutex). Skipping
 * is safe: an in-progress delta op heals at its own group-close/drain
 * fence, which always follows; only fences with no delta op in flight
 * need this call, and those never contend. */
void vol_delta_heal(invfs_volume *v)
{
    if (!v)
        return;
    if (pthread_mutex_trylock(&g_delta_lock) != 0)
        return;
    if (v->delta_rewrite_needed && v->delta_nstaged > 0)
        dl_staged_heal(v);
    pthread_mutex_unlock(&g_delta_lock);
}

/* Reservation bookkeeping widens the same dirty byte range everything else
 * does: vol_bm_dirty(), in volume_internal.h. */

/* Make sure a replayed segment's blocks are marked allocated. alloc_blocks
 * already did this for a segment created in this session, but the delta is
 * not flushed through the v2 vol_flush path, so after a crash/remount the
 * on-disk bitmap may not cover it. Replaying the chain re-reserves the
 * storage before any allocator call can hand it out again (the structure-
 * before-reference rule covers the RT30 side). Already-set bits are left
 * alone so the free counters are not double-decremented. */
static void dl_reserve_segment(invfs_volume *v, uint64_t pba)
{
    uint64_t b, end = pba + INVFS_DELTA_SEG_BLOCKS;
    /* alloc_state_reset sets the per-zone cursors; vol_open runs it AFTER
     * this replay, so on the real path the counters are not live yet and
     * will be recomputed from the (now-corrected) bitmap. Only adjust them
     * when they are already live (the synthetic/unit path), and never
     * underflow. */
    int counters_live = (v->shadow_cursor != 0 || v->raw_cursor != 0);
    if (pba >= v->sb.total_blocks)
        return;
    if (end > v->sb.total_blocks)
        end = v->sb.total_blocks;
    pthread_mutex_lock(&v->bitmap_mu);
    for (b = pba; b < end; b++) {
        if (bit_get(v->bitmap, b))
            continue;
        bit_set(v->bitmap, b);
        if (v->meta_type_bitmap)
            bit_set(v->meta_type_bitmap, b);
        vol_bm_dirty(v, b);
        if (counters_live) {
            if (v->free_blocks)
                v->free_blocks--;
            if (b >= v->sb.shadow_zone_start) {
                if (v->shadow_free)
                    v->shadow_free--;
            } else if (b >= v->sb.raw_zone_start) {
                if (v->raw_free)
                    v->raw_free--;
            }
        }
    }
    pthread_mutex_unlock(&v->bitmap_mu);
}

/* ------------------------------------------------------------------ */
/* 3. segment creation / rollover                                      */
/* ------------------------------------------------------------------ */

/* Allocate and zero a fresh segment with `prev` as its older neighbour.
 * The zeroed payload is what makes replay safe on reused blocks: a stale
 * record from a previously freed segment can never be mistaken for a live
 * one. Returns the pba, or 0 on failure. */
static uint64_t delta_new_segment(invfs_volume *v, uint64_t prev)
{
    uint64_t pba;
    uint8_t *seg;

    pba = alloc_blocks(v, v->sb.shadow_zone_start, v->sb.shadow_zone_blocks,
                       INVFS_DELTA_SEG_BLOCKS, 0, INVFS_ALLOC_META);
    if (!pba)
        return 0;
    seg = (uint8_t *)calloc(1, (size_t)INVFS_DELTA_SEG_BYTES);
    if (!seg) {
        vol_free_blocks(v, pba, INVFS_DELTA_SEG_BLOCKS);
        return 0;
    }
    delta_hdr_encode(seg, ++v->delta_seg_gen, prev);
    if (io_pwrite(&v->io, pba * (uint64_t)INVFS_BLOCK_SIZE, seg, (size_t)INVFS_DELTA_SEG_BYTES) != 0) {
        free(seg);
        vol_free_blocks(v, pba, INVFS_DELTA_SEG_BLOCKS);
        return 0;
    }
    free(seg);
    if (vmux_barrier(v, "delta segment header") < 0) {
        /* WP605/WP606: earlier staged bytes are of unknown fate; doom the
         * staged set (overlay rolls back at once) and heal at the next
         * fence. The new segment stays allocated but unnamed (an fsck
         * orphan, reclaimed by the next -f pass). */
        dl_doom_locked(v);
        return 0;
    }
    return pba;
}

/* ------------------------------------------------------------------ */
/* 4. append / lookup / read / iterate                                 */
/* ------------------------------------------------------------------ */

int vol_delta_append(invfs_volume *v, const uint8_t *key, uint16_t klen,
                     const uint8_t *val, uint16_t vlen, uint16_t flags)
{
    size_t rl;
    uint64_t abs, seq;
    uint32_t crc;
    uint8_t *rec;
    int inserted = 0;
    int kept = 0;   /* WP605/WP606: current record retained until fenced */
    delta_retire_ent *rdrain = NULL;   /* WP607: freed after unlock */
    size_t nrdrain = 0;

    if (!v || !key || klen == 0)
        return -1;
    if (flags & (uint16_t)~INVFS_DELTA_FLAG_DELETE)
        return -1;
    if ((flags & INVFS_DELTA_FLAG_DELETE) && vlen != 0)
        return -1;
    if (vlen && !val)
        return -1;
    if (v->sb.vol_flags & VOLF_READONLY)
        return -1;
    if (!v->delta_ready && vol_delta_mount(v) != 0)
        return -1;
    if (vol_mark_dirty(v) != 0)
        return -1;

    rl = (size_t)INVFS_DELTA_REC_HDR_LEN + (size_t)klen + (size_t)vlen;
    if (rl > INVFS_DELTA_SEG_BYTES - INVFS_DELTA_SEG_HDR_LEN)
        return -1;   /* single record larger than a segment (TODO: WP-M12) */

    pthread_mutex_lock(&g_delta_lock);

    if (v->delta_seg_pba == 0 ||
        v->delta_bump + rl > INVFS_DELTA_SEG_BYTES) {
        uint64_t pba = delta_new_segment(v, v->delta_seg_pba);
        if (!pba) {
            pthread_mutex_unlock(&g_delta_lock);
            return -1;
        }
        /* structure-before-reference: the segment (header + zeroed payload)
         * is durable before RT30 names it as the active segment. */
        v->rt.delta_pba = pba;
        if (!v->rt_present) {
            /* First delta allocation on a handle whose RT30 was absent (a
             * fresh synthetic volume, or a  image interrupted before its
             * descriptor write). Build the descriptor the way
             * mbuf_root_publish does; mbuf_rt30_store only stamps the CRC. */
            memset(&v->rt, 0, sizeof v->rt);
            memcpy(v->rt.magic, "RT30", 4);
            v->rt.version = INVFS_RT_VERSION;
            v->rt.page_size = INVFS_PAGE_SIZE_DEFAULT;
            v->rt_present = 1;
            v->rt.delta_pba = pba;
        }
        if (mbuf_rt30_store(v) != 0) {
            /* WP605/WP606: roll the in-RAM root back to the live segment
             * (the store may or may not have landed; the old chain is
             * intact either way), doom the staged set and heal the tail
             * at the next fence. */
            v->rt.delta_pba = v->delta_seg_pba;
            dl_doom_locked(v);
            pthread_mutex_unlock(&g_delta_lock);
            return -1;
        }
        if (vmux_barrier(v, "delta segment publish") < 0) {
            /* Same rollback: without the publish fence the new segment is
             * unnamed, so the session stays on the old one. */
            v->rt.delta_pba = v->delta_seg_pba;
            dl_doom_locked(v);
            pthread_mutex_unlock(&g_delta_lock);
            return -1;
        }
        /* The publish barrier covered every staged record, so the group
         * closes here: the records below start a fresh one. */
        dl_staged_free(v);
        v->delta_pending = 0;
        v->delta_pending_bytes = 0;
        v->delta_rewrite_needed = 0;
        v->delta_segments++;
        v->delta_seg_pba = pba;
        v->delta_bump = INVFS_DELTA_SEG_HDR_LEN;
        v->delta_ready = 1;
    }

    rec = (uint8_t *)malloc(rl);
    if (!rec) {
        pthread_mutex_unlock(&g_delta_lock);
        return -1;
    }
    dl_wr16be(rec, klen);
    dl_wr16be(rec + 2, vlen);
    dl_wr16be(rec + 4, flags);
    crc = invfs_crc32c(key, klen);
    if (vlen)
        crc = invfs_crc32c_update(crc, val, vlen);
    memcpy(rec + 6, &crc, 4);
    memcpy(rec + INVFS_DELTA_REC_HDR_LEN, key, klen);
    if (vlen)
        memcpy(rec + INVFS_DELTA_REC_HDR_LEN + klen, val, vlen);

    abs = v->delta_seg_pba * (uint64_t)INVFS_BLOCK_SIZE + v->delta_bump;
    if (io_pwrite(&v->io, abs, rec, rl) != 0) {
        /* WP605/WP606: earlier staged bytes share the unknown fate; doom
         * them (overlay rolls back) and heal at the next fence. */
        dl_doom_locked(v);
        free(rec);
        pthread_mutex_unlock(&g_delta_lock);
        return -1;
    }
    /* WP605/WP606: retain the staged bytes (rec changes hands, not freed)
     * until the fence that covers them succeeds. */
    kept = (dl_staged_keep(v, abs, rec, rl, key, klen) == 0);
    if (!kept)
        free(rec);   /* retention OOM: pre-WP605 fate, no leak */
    /* WP602 group commit: the append is the writer's critical section
     * (design §9), and the fence is now the GROUP's, not the record's.
     * The record bytes are on the device (the pwrite above returned) and
     * the index below publishes immediately, so the session reads its own
     * writes; one barrier closes the group when it reaches its count or
     * byte cap, and vol_delta_drain / vol_sync / close / fold barriers
     * fence whatever is staged. 0 caps (never mounted) barrier every
     * append, and a count cap of 1 is the legacy shape exactly -- the
     * batching is the only delta. A refused barrier fails the append, so
     * a 0 is never issued past bytes of unknown fate; retained staged
     * spans are healed ahead of the next fence (WP606: tombstone pads for
     * the doomed, rewrite for the live), so a table swap can never strand
     * later records past a hole. */
    v->delta_pending++;
    v->delta_pending_bytes += rl;
    if (v->delta_group_max == 0 || v->delta_group_bytes == 0 ||
        v->delta_pending >= v->delta_group_max ||
        v->delta_pending_bytes >= v->delta_group_bytes) {
        if (v->delta_rewrite_needed && v->delta_nstaged > 0)
            dl_staged_heal(v);
        if (vmux_barrier(v, "delta append") < 0) {
            /* WP606: the failed record stays retained but DOOMED (its
             * caller saw FAIL -- it must never become visible). Its
             * staged bytes are valid on disk, so the span is consumed
             * (bump advances past it) and the next fence pads it; the
             * overlay never named it (di_put runs only below), so its
             * rollback is a no-op and earlier live stages unwind to
             * their pre-stage refs. Without retention (!kept) the span
             * is still consumed but unpadded -- best-effort. */
            if (!kept) {
                if (v->delta_pending > 0)
                    v->delta_pending--;
                if (v->delta_pending_bytes >= rl)
                    v->delta_pending_bytes -= rl;
                else
                    v->delta_pending_bytes = 0;
            }
            v->delta_bump += rl;
            v->delta_bytes += rl;
            dl_doom_locked(v);
            pthread_mutex_unlock(&g_delta_lock);
            return -1;
        }
        dl_staged_free(v);
        v->delta_pending = 0;
        v->delta_pending_bytes = 0;
        v->delta_rewrite_needed = 0;
        /* WP607: this fence just made the group durable: retire entries
         * whose mutation is still live become real frees (after unlock).
         * Unwound rows drop their entries and keep their blocks. */
        dl_retire_collect(v, &rdrain, &nrdrain);
    }

    seq = ++v->delta_seq;
    /* off is segment-relative: read_value/addressing re-add seg*blocksize. */
    if (di_put(v->delta_index, key, klen, v->delta_seg_pba, v->delta_bump, seq,
               flags, vlen, &inserted) != 0) {
        /* OOM: the record is staged but unindexed. Consume the span and
         * doom the set (the caller saw FAIL); the next fence pads it. */
        if (!kept) {
            if (v->delta_pending > 0)
                v->delta_pending--;
            if (v->delta_pending_bytes >= rl)
                v->delta_pending_bytes -= rl;
            else
                v->delta_pending_bytes = 0;
        }
        v->delta_bump += rl;
        v->delta_bytes += rl;
        dl_doom_locked(v);
        pthread_mutex_unlock(&g_delta_lock);
        return -1;
    }
    /* WP-M14: the first live record anchors the age trigger (delta_oldest_seq
     * == 0 means no record has been tracked yet). A coalesced update to an
     * existing key leaves the anchor alone: that key's record is still live,
     * and an old disjoint record must still be able to age the log out even
     * if a hot key is rewritten. A replay has already set the anchor when the
     * chain was non-empty, so this only fires on the first append of a
     * session with an empty recent tier. */
    if (v->delta_oldest_seq == 0) {
        v->delta_oldest_seq = seq;
        v->delta_oldest_when = dl_now_s();
    }
    v->delta_bytes += rl;
    v->delta_bump += rl;
    if (inserted)
        v->delta_records++;
    pthread_mutex_unlock(&g_delta_lock);
    if (rdrain)
        dl_retire_free_list(v, rdrain, nrdrain, 0);
    return 0;
}

int vol_delta_drain(invfs_volume *v)
{
    int rc;
    delta_retire_ent *rdrain = NULL;   /* WP607: freed after unlock */
    size_t nrdrain = 0;

    if (!v || !v->delta_ready)
        return 0;
    pthread_mutex_lock(&g_delta_lock);
    if (v->delta_pending == 0 && v->delta_nstaged == 0) {
        /* Nothing staged and nothing retained: a covering barrier may
         * already have fenced the group (vol_sync's flush path does), so
         * there is nothing to pay and 0 is still the honest ack. Retire
         * entries still drain here (WP607): their rows were fenced before
         * retention was freed, so no barrier is needed for them -- collect
         * under the lock, free after it. */
        delta_retire_ent *rd = NULL;
        size_t nrd = 0;
        v->delta_rewrite_needed = 0;  /* nothing to heal */
        dl_retire_collect(v, &rd, &nrd);
        pthread_mutex_unlock(&g_delta_lock);
        if (rd)
            dl_retire_free_list(v, rd, nrd, 0);
        return 0;
    }
    /* WP606: heal retained spans before fencing (same rule as the append
     * path). Usually empty (freed on every success), so this is free;
     * after a failure it pads the doomed spans and rewrites the live
     * ones, and the barrier below decides the ack. A pending==0 drain
     * with only doomed spans still fences: the pads themselves need the
     * barrier to become durable. */
    if (v->delta_rewrite_needed && v->delta_nstaged > 0)
        dl_staged_heal(v);
    rc = vmux_barrier(v, "delta group drain");
    if (rc == 0) {
        dl_staged_free(v);
        v->delta_pending = 0;
        v->delta_pending_bytes = 0;
        v->delta_rewrite_needed = 0;
        /* WP607: durable now -- retire entries whose mutation is still
         * live become real frees (after unlock). */
        dl_retire_collect(v, &rdrain, &nrdrain);
    } else {
        dl_doom_locked(v);
    }
    /* A refused barrier (rc != 0) advances nothing -- same rule as the
     * blkio watermark (groupcommit_test T4): no caller is told staged
     * records are durable, and the next drain retries the flush. */
    pthread_mutex_unlock(&g_delta_lock);
    /* WP-LEG5-STALE-MAP: a doom above restored rows in the overlay, so the
     * reference map no longer describes the live set and its share-aware gate
     * would free blocks the restored row names. Outside the delta lock for
     * the same ordering reason as vol_delta_doom. */
    if (rc != 0)
        pba_ref_invalidate(v);
    if (rdrain)
        dl_retire_free_list(v, rdrain, nrdrain, 0);
    return rc;
}

uint64_t vol_delta_pending(invfs_volume *v)
{
    uint64_t n;

    if (!v)
        return 0;
    pthread_mutex_lock(&g_delta_lock);
    n = v->delta_pending;
    pthread_mutex_unlock(&g_delta_lock);
    return n;
}

uint64_t vol_delta_current_seq(const invfs_volume *v)
{
    uint64_t s;

    if (!v)
        return 0;
    pthread_mutex_lock(&g_delta_lock);
    s = v->delta_seq;
    pthread_mutex_unlock(&g_delta_lock);
    return s;
}

int vol_delta_lookup(invfs_volume *v, const uint8_t *key, uint16_t klen,
                     delta_ref *out)
{
    size_t i;
    const delta_slot *s;

    if (!v || !key || klen == 0)
        return -1;
    pthread_mutex_lock(&g_delta_lock);
    if (!v->delta_index) {
        pthread_mutex_unlock(&g_delta_lock);
        return 0;
    }
    i = di_find(v->delta_index, key, klen);
    if (i == (size_t)-1) {
        pthread_mutex_unlock(&g_delta_lock);
        return 0;
    }
    s = &v->delta_index->slot[i];
    if (out) {
        out->seg = s->seg;
        out->off = s->off;
        out->seq = s->seq;
        out->flags = s->flags;
        out->vlen = s->vlen;
    }
    pthread_mutex_unlock(&g_delta_lock);
    return 1;
}

/* Read a ref's value bytes. THE LOCK MUST BE HELD: a ref names a block range,
 * and the fold frees the retired chain's blocks in the same critical section
 * that drops the index (vol_fold step 3), after which the allocator hands
 * them straight back -- delta_new_segment writes a header and zeros over a
 * whole 128 KiB stripe. Reading outside the lock is therefore not a race with
 * the APPEND (which is serialized by this same lock) but a race with the FREE,
 * and it returned -1 for an inode that was present and whose row was intact
 * (~1e-5 of reads). See vol_delta_lookup_value, which is how a caller is meant
 * to reach a ref at all. */
/* Value bytes that fit the one-pread fast path, plus the largest key. A delta
 * record never crosses a segment (vol_delta_append refuses one that would), so
 * reading exactly the record is in-bounds by construction. 1 KiB of value
 * covers every inode row (114 B), every dirent (8 B) and every xattr chunk
 * (XATTR_CHUNK_DATA); anything larger takes the two-pread path. */
#define DL_ONEPREAD_VMAX 1024u
#define DL_ONEPREAD_MAX  (INVFS_DELTA_REC_HDR_LEN + 256u + DL_ONEPREAD_VMAX)
static __thread uint8_t dl_tls_record[DL_ONEPREAD_MAX];

static int delta_read_value_locked(invfs_volume *v, const delta_ref *ref,
                                   uint16_t klen, uint8_t *buf, size_t cap,
                                   uint16_t *vlen_out)
{
    uint8_t hdr[INVFS_DELTA_REC_HDR_LEN];
    uint64_t at = ref->seg * (uint64_t)INVFS_BLOCK_SIZE + ref->off;
    uint16_t kl;

    if (vlen_out)
        *vlen_out = 0;
    if (ref->vlen == 0)
        return 0;                        /* delete / empty value */
    /* One pread, because this now runs inside the delta lock and the lock is
     * the volume's metadata chokepoint: two syscalls of hold time per read is
     * a measurable fraction of an uncoordinated read's cost (measured on
     * concurrency_test: 4 readers on one key, ~5.9M reads/3 s -> ~2.1M). The
     * index already knows klen, so the record's whole extent is known here
     * and there is no reason to go to the media twice. The header that comes
     * back is checked against the index rather than trusted -- that check is
     * also what would catch a ref whose blocks are no longer its record's. */
    if (klen != 0 && klen <= 256u && ref->vlen <= DL_ONEPREAD_VMAX) {
        size_t need = (size_t)INVFS_DELTA_REC_HDR_LEN + klen + ref->vlen;
        if (io_pread(&v->io, at, dl_tls_record, need) != 0)
            return -1;
        if (dl_rd16be(dl_tls_record) != klen ||
            dl_rd16be(dl_tls_record + 2) != ref->vlen)
            return -1;
        memcpy(buf, dl_tls_record + INVFS_DELTA_REC_HDR_LEN + klen,
               ref->vlen);
        if (vlen_out)
            *vlen_out = ref->vlen;
        return 0;
    }
    if (io_pread(&v->io, at, hdr, sizeof hdr) != 0)
        return -1;
    kl = dl_rd16be(hdr);
    if (io_pread(&v->io, at + INVFS_DELTA_REC_HDR_LEN + kl, buf,
                 ref->vlen) != 0)
        return -1;
    if (vlen_out)
        *vlen_out = ref->vlen;
    return 0;
}

/* Resolve a key AND read its value inside ONE critical section. This is the
 * only correct way for an overlay read to reach a delta value, and the reason
 * is a lifetime, not a performance one: vol_delta_lookup hands back a ref that
 * names a BLOCK RANGE, so the moment the lock is dropped the fold may free
 * those blocks and the next segment allocation may zero them. Splitting the
 * two calls -- which is what every overlay read site used to do -- leaves the
 * whole fold in the middle of the read.
 *
 * That is not a theoretical window. Locking only the read half makes it much
 * WIDER: the reader then blocks on the mutex while a fold runs, so it is
 * released into a block the fold has already recycled, and the measured -1
 * rate went UP by two orders of magnitude (1-10 per 6M reads -> 140-254).
 * Both halves have to be inside.
 *
 *  1 = found. *flags_out carries INVFS_DELTA_FLAG_DELETE for a shadowing
 *      delete, and *vlen_out the value length. The value is copied into buf
 *      only when it fits in cap; if it does not, the return is -2 and
 *      *vlen_out still holds the length, so a caller that needs the whole
 *      value can size a buffer and call again (that second call is itself
 *      atomic: if the fold completed in between, the key is in the base).
 *  0 = miss.  -1 = I/O error or bad arguments.
 */
int vol_delta_lookup_value(invfs_volume *v, const uint8_t *key, uint16_t klen,
                           uint8_t *buf, size_t cap, uint16_t *flags_out,
                           uint16_t *vlen_out)
{
    struct delta_index *di;
    const delta_slot *s;
    delta_ref ref;
    size_t i;
    int rc;

    if (!v || !key || klen == 0)
        return -1;
    if (vlen_out)
        *vlen_out = 0;
    pthread_mutex_lock(&g_delta_lock);
    di = v->delta_index;
    if (!di) {
        pthread_mutex_unlock(&g_delta_lock);
        return 0;
    }
    i = di_find(di, key, klen);
    if (i == (size_t)-1) {
        pthread_mutex_unlock(&g_delta_lock);
        return 0;
    }
    s = &di->slot[i];
    ref.seg = s->seg;
    ref.off = s->off;
    ref.seq = s->seq;
    ref.flags = s->flags;
    ref.vlen = s->vlen;
    if (flags_out)
        *flags_out = ref.flags;
    if (ref.vlen == 0) {                  /* delete / empty value */
        pthread_mutex_unlock(&g_delta_lock);
        return 1;
    }
    if (vlen_out)
        *vlen_out = ref.vlen;
    if (!buf || cap < ref.vlen) {
        pthread_mutex_unlock(&g_delta_lock);
        return -2;
    }
    invfs_test_delta_read_hook(&ref);
    rc = delta_read_value_locked(v, &ref, s->klen, buf, cap, vlen_out);
    pthread_mutex_unlock(&g_delta_lock);
    return rc == 0 ? 1 : -1;
}

/* Read a ref whose bytes this caller obtained some other way (the merge
 * cursor and the fsck generator both snapshot refs first). Locked here so
 * that path cannot read a block the fold is freeing -- but note that a LOCK
 * IS NOT A PIN: a ref snapshotted before a fold still names blocks that fold
 * may free, and only vol_delta_lookup_value rules that out by never letting
 * the ref escape. Prefer it. */
int vol_delta_read_value(invfs_volume *v, const delta_ref *ref,
                         uint8_t *buf, size_t cap, uint16_t *vlen_out)
{
    int rc;

    if (!v || !ref)
        return -1;
    if (ref->vlen == 0) {
        if (vlen_out)
            *vlen_out = 0;
        return 0;                        /* delete / empty value */
    }
    if (!buf || cap < ref->vlen) {
        if (vlen_out)
            *vlen_out = 0;
        return -1;
    }
    pthread_mutex_lock(&g_delta_lock);
    invfs_test_delta_read_hook(ref);
    rc = delta_read_value_locked(v, ref, 0, buf, cap, vlen_out);
    pthread_mutex_unlock(&g_delta_lock);
    return rc;
}

int vol_delta_iter(invfs_volume *v, vol_delta_iter_cb cb, void *ctx)
{
    struct delta_index *di;
    size_t i;

    if (!v || !cb)
        return -1;
    di = v->delta_index;
    if (!di)
        return 0;
    for (i = 0; i < di->cap; i++) {
        delta_ref r;
        int rc;
        if (!di->slot[i].key)
            continue;
        r.seg = di->slot[i].seg;
        r.off = di->slot[i].off;
        r.seq = di->slot[i].seq;
        r.flags = di->slot[i].flags;
        r.vlen = di->slot[i].vlen;
        rc = cb(ctx, di->slot[i].key, di->slot[i].klen, &r);
        if (rc)
            return rc;
    }
    return 0;
}

/* The ordering is vol_key_cmp() in volume_internal.h: the delta stream and
 * the base B+-tree's stream must be the SAME total order or the fold's
 * merge is not a merge, so there is one definition, not two that agree. */

/* One collected key + its winning ref, for the ordered range cursor. */
typedef struct {
    const uint8_t *key;   /* borrowed from the index slot */
    uint16_t       klen;
    delta_ref      ref;
} dl_rentry;

static int dl_rentry_cmp(const void *pa, const void *pb)
{
    const dl_rentry *a = (const dl_rentry *)pa;
    const dl_rentry *b = (const dl_rentry *)pb;
    return vol_key_cmp(a->key, a->klen, b->key, b->klen);
}

/* ------------------------------------------------------------------ */
/* WP117: the index's slots in KEY order, cached per thread             */
/* ------------------------------------------------------------------ */
/* A range query is a sorted-range query, and the only thing the index
 * has to offer is an open-addressed hash table whose capacity is padded
 * to a 70% load factor. Answering it from that order means walking
 * di->cap -- the CAPACITY, not the record count -- on every call. That
 * is what made one vol_dirent_scan() cost 262,144 vol_key_cmp() calls
 * on the 46,245-inode reproducer, and it is the multiplier under both
 * vol_name_of()'s reverse walk and vol_path_of() on the read path.
 *
 * So: keep the occupied slots in key order alongside the table, once,
 * and answer the query with a bsearch for `lo` plus a walk to `hi` --
 * O(log G + k) instead of O(G). The view is DERIVED data and it is
 * per-thread (a pthread TLS slot, freed by a destructor), so a reader
 * still mutates no state another thread can see: delta reads stay
 * lock-free, exactly as the note on g_delta_lock promises. It is
 * rebuilt when the index's (inst, epoch) pair moves, i.e. when a key was
 * inserted or the table rehashed.
 *
 * OOM building the view falls back to the linear capacity scan, which is
 * the pre-WP117 code path and is always correct. The pre-existing
 * assumption is unchanged and is not made safer here: a reader may still
 * race a concurrent append (di_put) or rehash (di_grow) exactly as it
 * could when the scan loop read di->slot directly. WP117 adds no new
 * window -- the writer's critical section is g_delta_lock, and the only
 * state this cache adds is per-thread. */
typedef struct {
    const uint8_t *key;   /* borrowed from the index slot */
    uint16_t       klen;
    uint32_t       slot;  /* index into delta_index::slot */
    uint64_t       pfx;   /* first 8 key bytes, big-endian; comparable as an
                           * integer and equal to byte order for 8-byte keys.
                           * Only consulted when both keys are >= 8 bytes, so
                           * the shorter-first prefix rule is untouched. */
} di_skey;

static uint64_t di_pfx(const uint8_t *k)
{
    uint64_t v = 0;
    int i;
    for (i = 0; i < 8; i++)
        v = (v << 8) | k[i];
    return v;
}

static int di_skey_cmp(const void *pa, const void *pb)
{
    const di_skey *a = (const di_skey *)pa;
    const di_skey *b = (const di_skey *)pb;
    /* Fast path: 1.78M keys sorted with a function call per comparison was
     * 705 ms on the stand. For keys of at least 8 bytes the first eight
     * bytes decide the order as an integer, and only a tie needs the full
     * rule. */
    if (a->klen >= 8 && b->klen >= 8 && a->pfx != b->pfx)
        return a->pfx < b->pfx ? -1 : 1;
    return vol_key_cmp(a->key, a->klen, b->key, b->klen);
}

/* ONE sorted view for the volume, not one per thread.
 *
 * vol_delta_range already holds g_delta_lock while it reads the view, so a
 * shared view needs no new locking -- and a per-thread copy of an array with
 * one entry per live key is pure waste: at 300k keys that is ~7 MB per FUSE
 * worker, times the worker count.
 *
 * Maintenance is INCREMENTAL. The old build threw the array away and qsorted
 * every key whenever the index's epoch moved -- and epoch moves on every new
 * key, i.e. on every unlink that deletes a row and a dirent. Measured: 694 ms
 * per unlink on the stand with no block I/O at all (read_bytes 0), which is
 * what sent three durability hypotheses to the bin before this one landed.
 *
 * delta_slot.ins_gen makes "new since this view" exact: the key set only
 * grows by whole keys, and di->epoch increments exactly then, so every slot
 * with ins_gen > built_epoch is a key this view has never held. Those are
 * collected (usually a handful), sorted among themselves, and merged into the
 * sorted array in place from the back -- O(N+M) sequential, no full qsort.
 *
 * Three cases still rebuild in full, because incremental is wrong there and
 * being fast wrongly is worse than being slow rightly:
 *   - a different index instance (reopen / rehash -> inst moved);
 *   - the view is empty (nothing to merge into);
 *   - the key set SHRANK (di_erase removes a key), which leaves a stale key
 *     in the array. */
typedef struct {
    uint64_t inst, epoch; /* the (inst, epoch) this view was built from */
    di_skey *v;           /* SORTED prefix: what queries bsearch into */
    size_t   n, cap;
    di_skey *t;           /* UNSORTED tail: keys logged since that build */
    size_t   tn, tcap;
} di_sorted;

/* ONE view for the volume: every reader holds g_delta_lock, so sharing needs
 * no new locking, and a per-thread copy of an array with one entry per live
 * key is pure waste (7 MB per FUSE worker at 300k keys). */
static di_sorted g_di_sv;

/* The tail is merged into the sorted prefix once it is worth the O(N) shift.
 * Below this, a query scans it linearly (O(tn)), which keeps a one-key insert
 * from copying a 43 MB array. */
#define DI_TAIL_MERGE_MIN 4096u

static int di_sorted_grow(di_sorted *s, size_t cap)
{
    di_skey *nv;
    if (s->cap >= cap)
        return 0;
    nv = (di_skey *)realloc(s->v, cap * sizeof *nv);
    if (!nv)
        return -1;
    s->v = nv;
    s->cap = cap;
    return 0;
}

static int di_tail_push(di_sorted *s, const uint8_t *key, uint16_t klen,
                        uint32_t slot)
{
    if (s->tn == s->tcap) {
        size_t ncap = s->tcap ? s->tcap * 2 : 64;
        di_skey *nt = (di_skey *)realloc(s->t, ncap * sizeof *nt);
        if (!nt)
            return -1;
        s->t = nt;
        s->tcap = ncap;
    }
    s->t[s->tn].key = key;
    s->t[s->tn].klen = klen;
    s->t[s->tn].slot = slot;
    s->t[s->tn].pfx = klen >= 8 ? di_pfx(key) : 0;
    s->tn++;
    return 0;
}

static void di_log_clear(struct delta_index *di)
{
    di->ins_n = 0;
    di->log_stale = 0;
}

static double di_ms_since(const struct timespec *t0)
{
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (double)(t1.tv_sec - t0->tv_sec) * 1e3 +
           (double)(t1.tv_nsec - t0->tv_nsec) / 1e6;
}

static int di_sorted_full(struct delta_index *di, di_sorted *s)
{
    size_t i, n = 0;
    struct timespec t0;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (di_sorted_grow(s, di->used ? di->used : 1) != 0)
        return -1;
    for (i = 0; i < di->cap; i++) {
        const delta_slot *sl = &di->slot[i];
        if (!sl->key)
            continue;
        if (n >= s->cap && di_sorted_grow(s, s->cap ? s->cap * 2 : 32) != 0)
            return -1;
        s->v[n].key = sl->key;
        s->v[n].klen = sl->klen;
        s->v[n].slot = (uint32_t)i;
        s->v[n].pfx = sl->klen >= 8 ? di_pfx(sl->key) : 0;
        n++;
    }
    if (n > 1)
        qsort(s->v, n, sizeof *s->v, di_skey_cmp);
    s->n = n;
    s->tn = 0;                       /* the scan above covers the tail too */
    s->inst = di->inst;
    s->epoch = di->epoch;
    if (getenv("INVFS_TRACE_INDEX"))
        fprintf(stderr, "[di] full  n=%zu qsort=%.1f ms\n", n, di_ms_since(&t0));
    return 0;
}

static int di_tail_merge(di_sorted *s)
{
    size_t a, b, k;
    if (s->tn == 0)
        return 0;
    qsort(s->t, s->tn, sizeof *s->t, di_skey_cmp);
    a = s->n;
    b = s->tn;
    k = s->n + s->tn;
    if (di_sorted_grow(s, k) != 0)   /* realloc may move v: grow before merge */
        return -1;
    while (b > 0) {
        if (a > 0 && vol_key_cmp(s->v[a - 1].key, s->v[a - 1].klen,
                                 s->t[b - 1].key, s->t[b - 1].klen) > 0)
            s->v[--k] = s->v[--a];
        else
            s->v[--k] = s->t[--b];
    }
    s->n += s->tn;
    s->tn = 0;
    return 0;
}

/* Bring the view up to date with the index.
 *
 * The old shape threw the array away and qsorted every key whenever the
 * index's epoch moved -- and epoch moves on every new key, i.e. on every
 * create. Measured on the stand: 1 787 628 live keys in 4 194 304 hash
 * slots, and 40-70 ms per range query, of which the great majority was
 * (a) walking all 4.2M slots to discover two new keys and (b) copying the
 * whole 43 MB array to insert them.
 *
 * Now: the index keeps an append-ordered log of the slots it inserted, the
 * view keeps an unsorted tail of the keys logged since its build, and the
 * O(N) merge runs only once the tail reaches DI_TAIL_MERGE_MIN. Queries
 * bsearch the sorted prefix and scan the (small) tail, then the existing
 * result sort puts the two together.
 *
 * Full rebuild is still correct-and-required in four cases, and being fast
 * wrongly is worse than being slow rightly:
 *   - a different index instance (inst moved);
 *   - the view was just built (nothing to merge into);
 *   - the key set SHRANK, which leaves keys in the view that no longer exist;
 *   - an erase shifted slots, so the insert log no longer names them. */
static int di_sorted_refresh(struct delta_index *di, di_sorted *s)
{
    size_t i;

    if (s->inst != di->inst || s->n == 0 || di->used < s->n ||
        di->log_stale) {
        if (di_sorted_full(di, s) != 0)
            return -1;
        di_log_clear(di);
        return 0;
    }
    if (s->epoch == di->epoch)
        return 0;
    for (i = 0; i < di->ins_n; i++) {
        uint32_t sl = di->ins_log[i];
        if ((size_t)sl >= di->cap || !di->slot[sl].key)
            continue;
        if (di->slot[sl].ins_gen <= s->epoch)
            continue;
        if (di_tail_push(s, di->slot[sl].key, di->slot[sl].klen, sl) != 0)
            return -1;
    }
    di_log_clear(di);
    s->epoch = di->epoch;
    if (s->tn >= DI_TAIL_MERGE_MIN)
        return di_tail_merge(s);
    if (getenv("INVFS_TRACE_INDEX"))
        fprintf(stderr, "[di] tail  n=%zu tn=%zu\n", s->n, s->tn);
    return 0;
}

int vol_delta_range(invfs_volume *v,
                    const uint8_t *lo, uint16_t lolen,
                    const uint8_t *hi, uint16_t hilen,
                    vol_delta_range_cb cb, void *ctx)
{
    struct delta_index *di;
    dl_rentry *arr = NULL;
    size_t n = 0, cap = 0, i;
    di_sorted *sv;
    int rc = 0, presorted = 0;

    if (!v || !cb)
        return -1;
    if ((lolen && !lo) || (hilen && !hi))
        return -1;
    di = v->delta_index;
    if (!di)
        return 0;                        /* empty recent tier */

/* One collected entry. Declared as a macro so the sorted-view path and
 * the linear-scan fallback cannot drift apart. */
#define DI_EMIT(KEYV, KLENV, SLOTP) do {                                  \
        if (n >= cap) {                                                   \
            size_t ncap_ = cap ? cap * 2 : 32;                            \
            dl_rentry *na_ = (dl_rentry *)realloc(arr, ncap_ * sizeof *na_); \
            if (!na_) { free(arr); vol_delta_unlock(); return -1; }       \
            arr = na_;                                                     \
            cap = ncap_;                                                   \
        }                                                                  \
        arr[n].key = (KEYV);                                               \
        arr[n].klen = (KLENV);                                             \
        arr[n].ref.seg = (SLOTP)->seg;                                     \
        arr[n].ref.off = (SLOTP)->off;                                     \
        arr[n].ref.seq = (SLOTP)->seq;                                     \
        arr[n].ref.flags = (SLOTP)->flags;                                 \
        arr[n].ref.vlen = (SLOTP)->vlen;                                   \
        n++;                                                               \
    } while (0)

    {
        struct timespec _w0, _w1, _r1;
        double _wait, _work;
        clock_gettime(CLOCK_MONOTONIC, &_w0);
        vol_delta_lock();
        clock_gettime(CLOCK_MONOTONIC, &_w1);
        sv = &g_di_sv;
        (void)di_sorted_refresh(di, sv);
        clock_gettime(CLOCK_MONOTONIC, &_r1);
        _wait = (double)(_w1.tv_sec - _w0.tv_sec) * 1e3 +
                (double)(_w1.tv_nsec - _w0.tv_nsec) / 1e6;
        _work = (double)(_r1.tv_sec - _w1.tv_sec) * 1e3 +
                (double)(_r1.tv_nsec - _w1.tv_nsec) / 1e6;
        if (getenv("INVFS_TRACE_LOCK") && (_wait + _work) > 5.0)
            fprintf(stderr, "[dlk] wait=%.1f work=%.1f n=%zu epoch=%llu inst=%llu slots=%zu ms\n",
                    _wait, _work, sv ? sv->n : 0,
                    (unsigned long long)di->epoch, (unsigned long long)di->inst,
                    di->cap);
    }
    if (sv) {
        size_t first = 0;
        /* bsearch for the first key >= lo */
        if (lolen) {
            size_t a = 0, b = sv->n;
            while (a < b) {
                size_t mid = a + (b - a) / 2;
                if (vol_key_cmp(sv->v[mid].key, sv->v[mid].klen,
                               lo, lolen) < 0)
                    a = mid + 1;
                else
                    b = mid;
            }
            first = a;
        }
        for (i = first; i < sv->n; i++) {
            const delta_slot *s;
            if (hilen && vol_key_cmp(sv->v[i].key, sv->v[i].klen,
                                   hi, hilen) >= 0)
                break;
            if (sv->v[i].slot >= di->cap)
                continue;
            s = &di->slot[sv->v[i].slot];
            DI_EMIT(sv->v[i].key, sv->v[i].klen, s);
        }
        presorted = 1;
        /* The tail holds the keys logged since this view was built: too few
         * to justify copying the sorted array, so they are simply scanned
         * here. The result sort below merges the two sets; `presorted` must
         * therefore be cleared whenever the tail contributes anything. */
        if (sv->tn) {
            size_t t;
            int tail_emitted = 0;
            for (t = 0; t < sv->tn; t++) {
                const delta_slot *ts;
                if ((size_t)sv->t[t].slot >= di->cap)
                    continue;
                ts = &di->slot[sv->t[t].slot];
                if (!ts->key)
                    continue;
                if (lolen && vol_key_cmp(ts->key, ts->klen, lo, lolen) < 0)
                    continue;
                if (hilen && vol_key_cmp(ts->key, ts->klen, hi, hilen) >= 0)
                    continue;
                DI_EMIT(ts->key, ts->klen, ts);
                tail_emitted = 1;
            }
            if (tail_emitted)
                presorted = 0;
        }
    } else {
        for (i = 0; i < di->cap; i++) {
            const delta_slot *s = &di->slot[i];
            if (!s->key)
                continue;
            if (lolen && vol_key_cmp(s->key, s->klen, lo, lolen) < 0)
                continue;
            if (hilen && vol_key_cmp(s->key, s->klen, hi, hilen) >= 0)
                continue;
            DI_EMIT(s->key, s->klen, s);
        }
    }
    /* Self-check (INVFS_TRACE_VERIFY=1): recount the same range with the
     * pre-WP117 linear scan and report any disagreement. Used to pin the
     * sib_walk_test regression rather than reason about it. */
    if (getenv("INVFS_TRACE_VERIFY")) {
        size_t i2, n2 = 0;
        for (i2 = 0; i2 < di->cap; i2++) {
            const delta_slot *s2 = &di->slot[i2];
            if (!s2->key)
                continue;
            if (lolen && vol_key_cmp(s2->key, s2->klen, lo, lolen) < 0)
                continue;
            if (hilen && vol_key_cmp(s2->key, s2->klen, hi, hilen) >= 0)
                continue;
            n2++;
        }
        if (n2 != n)
            fprintf(stderr, "[ver] MISMATCH count view=%zu scan=%zu sv=%d tn=%zu n=%zu\n",
                    n, n2, sv ? 1 : 0, sv ? sv->tn : 0, sv ? sv->n : 0);
        else if (n > 0) {
            /* Same count: check the SET by membership. A missing key replaced
             * by a duplicate would pass the count check above. */
            size_t j;
            for (j = 0; j < n; j++) {
                size_t i2, hits = 0;
                for (i2 = 0; i2 < di->cap; i2++) {
                    const delta_slot *s2 = &di->slot[i2];
                    if (!s2->key) continue;
                    if (s2->klen == arr[j].klen &&
                        memcmp(s2->key, arr[j].key, s2->klen) == 0)
                        hits++;
                }
                if (hits != 1)
                    fprintf(stderr, "[ver] MISMATCH key hits=%zu klen=%u\n",
                            hits, (unsigned)arr[j].klen);
            }
        }
    }
    if (getenv("INVFS_TRACE_VERIFY")) {
        size_t j;
        for (j = 1; j < n; j++)
            if (vol_key_cmp(arr[j - 1].key, arr[j - 1].klen,
                            arr[j].key, arr[j].klen) > 0) {
                fprintf(stderr, "[ver] UNSORTED at %zu (n=%zu presorted=%d tn=%zu)\n",
                        j, n, presorted, sv ? sv->tn : 0);
                break;
            }
    }
    vol_delta_unlock();
#undef DI_EMIT
    if (n > 1 && !presorted)
        qsort(arr, n, sizeof *arr, dl_rentry_cmp);
    for (i = 0; i < n; i++) {
        rc = cb(ctx, arr[i].key, arr[i].klen, &arr[i].ref);
        if (rc)
            break;
    }
    free(arr);
    return rc;                           /* 0 = complete, else propagated */
}

uint64_t vol_delta_count(const invfs_volume *v)
{
    return (v && v->delta_index) ? (uint64_t)v->delta_index->used : 0;
}

void vol_delta_stats(const invfs_volume *v, uint64_t *records,
                     uint64_t *segments, uint64_t *bytes)
{
    if (records)  *records  = v ? v->delta_records  : 0;
    if (segments) *segments = v ? v->delta_segments : 0;
    if (bytes)    *bytes    = v ? v->delta_bytes    : 0;
}

size_t vol_delta_mem_bytes(const invfs_volume *v, size_t *entries_out)
{
    size_t bytes = 0, entries = 0, i;
    if (entries_out) *entries_out = 0;
    if (!v) return 0;
    pthread_mutex_lock(&g_delta_lock);
    if (v->delta_index) {
        const struct delta_index *di = v->delta_index;
        bytes += sizeof(*di);
        bytes += di->cap * sizeof(*di->slot);
        bytes += di->ins_cap * sizeof(*di->ins_log);
        entries = di->used;
        for (i = 0; i < di->cap; i++) {
            if (di->slot[i].key)
                bytes += (size_t)di->slot[i].klen;
        }
    }
    pthread_mutex_unlock(&g_delta_lock);
    if (entries_out) *entries_out = entries;
    return bytes;
}

/* ------------------------------------------------------------------ */
/* 5. mount replay + truncation                                        */
/* ------------------------------------------------------------------ */

/* Replay one segment's payload into the index. Returns the number of
 * records accepted and sets the truncation point (payload offset one past
 * the last valid record) via *valid_end, and whether the tail was torn. */
static int delta_replay_segment(invfs_volume *v, uint64_t pba,
                                const invfs_delta_seg_hdr *h,
                                size_t *valid_end, uint64_t *accepted,
                                int *torn)
{
    uint8_t *buf;
    size_t plen = (size_t)(INVFS_DELTA_SEG_BYTES - h->hdr_size);
    size_t off = 0, last = 0;
    uint64_t n = 0;
    int bad = 0;

    buf = (uint8_t *)malloc((size_t)INVFS_DELTA_SEG_BYTES);
    if (!buf)
        return -1;
    if (io_pread(&v->io, pba * (uint64_t)INVFS_BLOCK_SIZE, buf, (size_t)INVFS_DELTA_SEG_BYTES) != 0) {
        free(buf);
        return -1;
    }
    while (off < plen) {
        uint16_t kl, vl, fl;
        size_t rl;
        int rc;
        rc = vol_delta_rec_parse(buf + h->hdr_size, plen, off,
                                 &kl, &vl, &fl, &rl);
        if (rc == 0)
            break;
        if (rc < 0) {
            bad = 1;
            break;
        }
        if (fl & INVFS_DELTA_FLAG_PAD) {
            /* WP606 tombstone: valid but inert. Advance past it without
             * indexing -- the log stays continuous, nothing resurrects. */
            off += rl;
            last = off;
            continue;
        }
        {
            int inserted = 0;
            uint64_t local = (uint64_t)h->hdr_size + off;   /* segment-relative */
            int prc = di_put(v->delta_index,
                             buf + h->hdr_size + off + INVFS_DELTA_REC_HDR_LEN,
                             kl, pba, local, ++v->delta_seq, fl, vl, &inserted);
            if (prc != 0) {
                free(buf);
                return -1;
            }
            if (inserted)
                v->delta_records++;
        }
        off += rl;
        last = off;
        n++;
    }
    free(buf);
    if (valid_end)
        *valid_end = last;
    if (accepted)
        *accepted = n;
    if (torn)
        *torn = bad;
    return 0;
}

int vol_delta_mount(invfs_volume *v)
{
    uint64_t *chain = NULL;
    size_t nchain = 0, cap = 0, i;
    int rc = -1;

    if (!v)
        return -1;
    vol_delta_close(v);
    v->delta_index = di_new();
    if (!v->delta_index)
        return -1;
    v->delta_ready = 0;
    v->delta_seg_pba = 0;
    v->delta_bump = 0;
    v->delta_seq = 0;
    v->delta_records = 0;
    v->delta_segments = 0;
    v->delta_bytes = 0;
    v->delta_seg_gen = 0;
    v->delta_oldest_seq = 0;
    v->delta_oldest_when = 0;
    dl_group_parse(v);

    if (!v->rt_present || v->rt.delta_pba == 0) {
        v->delta_ready = 1;              /* empty recent tier */
        return 0;
    }
    if (v->rt.delta_pba >= v->sb.total_blocks) {
        fprintf(stderr, "vol_delta: RT30 delta_pba %llu out of range; "
                "presenting an empty recent tier\n",
                (unsigned long long)v->rt.delta_pba);
        v->delta_ready = 1;
        return 0;
    }

    /* Collect the chain newest -> oldest. A torn segment header ends the
     * walk: the segment it names and everything older become unreachable
     * (prev_pba is the only link). The design is silent on header
     * corruption; this WP logs and keeps the newer segments it already
     * has rather than refusing the mount (TODO: WP-M13 may tighten this
     * to a repair/quarantine policy). */
    {
        uint64_t cur = v->rt.delta_pba;
        while (cur && nchain < DELTA_MAX_SEGMENTS) {
            invfs_delta_seg_hdr h;
            if (delta_read_hdr(v, cur, &h) != 0) {
                fprintf(stderr, "vol_delta: segment %llu header invalid; "
                        "recent tier truncated (%llu newer segment(s) kept)\n",
                        (unsigned long long)cur, (unsigned long long)nchain);
                break;
            }
            if (nchain == cap) {
                size_t ncap = cap ? cap * 2 : 8;
                uint64_t *nc = (uint64_t *)realloc(chain, ncap * sizeof *nc);
                if (!nc)
                    goto out;
                chain = nc;
                cap = ncap;
            }
            chain[nchain++] = cur;
            dl_reserve_segment(v, cur);
            if (h.prev_pba == cur)
                break;                   /* self-reference: stop */
            cur = h.prev_pba;
        }
    }

    /* Replay oldest -> newest so a later record coalesces over an earlier
     * one (latest wins). chain[0] is the active/newest segment. */
    for (i = nchain; i-- > 0; ) {
        invfs_delta_seg_hdr h;
        size_t valid_end = 0;
        uint64_t accepted = 0;
        int torn = 0;
        if (delta_read_hdr(v, chain[i], &h) != 0)
            continue;                    /* validated above; be defensive */
        if (delta_replay_segment(v, chain[i], &h, &valid_end, &accepted,
                                 &torn) != 0)
            goto out;
        if (torn) {
            fprintf(stderr, "vol_delta: segment %llu has a torn tail; "
                    "truncated at %llu record(s)\n",
                    (unsigned long long)chain[i],
                    (unsigned long long)accepted);
        }
        v->delta_bytes += valid_end;
        if (h.seg_seq > v->delta_seg_gen)
            v->delta_seg_gen = h.seg_seq;
        if (i == 0) {                    /* newest: the active segment */
            v->delta_seg_pba = chain[i];
            v->delta_bump = h.hdr_size + valid_end;
        }
    }
    v->delta_segments = nchain;
    v->delta_ready = 1;
    /* WP-M14: replay assigns delta_seq in ascending order, so the first live
     * record seen has the lowest seq -- the oldest anchor for the age trigger.
     * Its real append time predates this mount; use the mount time, which
     * understates the age by at most one session and keeps the trigger from
     * firing spuriously on a volume that was idle. */
    if (v->delta_seq > 0) {
        v->delta_oldest_seq = 1;
        v->delta_oldest_when = dl_now_s();
    }
    rc = 0;
out:
    free(chain);
    if (rc != 0) {
        /* Do not leak a half-built index on an I/O error: vol_open's fail
         * path frees the volume without calling vol_delta_close. */
        di_free(v->delta_index);
        v->delta_index = NULL;
        v->delta_ready = 0;
    }
    return rc;
}

/* ---- WP-M16: delta truncation for save-point rollback ----------------- */

/* Cut `seg_pba` back to `trunc_off` used bytes and make it the head,
 * freeing every segment in `newer` (which must all be NEWER than seg_pba,
 * i.e. reached by walking prev_pba forward from it). The one place a
 * segment is shortened, shared by every truncation path below. */
static int delta_cut_to(invfs_volume *v, uint64_t seg_pba, uint64_t trunc_off,
                        const uint64_t *newer, size_t n_newer)
{
    invfs_delta_seg_hdr h;
    uint8_t *buf;
    size_t j;

    if (trunc_off < INVFS_DELTA_SEG_HDR_LEN)
        trunc_off = INVFS_DELTA_SEG_HDR_LEN;
    if (delta_read_hdr(v, seg_pba, &h) != 0)
        return -1;

    buf = (uint8_t *)malloc((size_t)INVFS_DELTA_SEG_BYTES);
    if (!buf)
        return -1;
    if (io_pread(&v->io, seg_pba * (uint64_t)INVFS_BLOCK_SIZE, buf,
                 (size_t)INVFS_DELTA_SEG_BYTES) != 0) {
        free(buf);
        return -1;
    }
    memset(buf + trunc_off, 0, (size_t)(INVFS_DELTA_SEG_BYTES - trunc_off));
    delta_hdr_encode(buf, h.seg_seq, h.prev_pba);
    if (io_pwrite(&v->io, seg_pba * (uint64_t)INVFS_BLOCK_SIZE, buf,
                  (size_t)INVFS_DELTA_SEG_BYTES) != 0) {
        free(buf);
        return -1;
    }
    free(buf);

    /* PUBLISH the new head before anything frees. This is the same rule the
     * rollover obeys on its way up (vol_delta_append: `v->rt.delta_pba =
     * pba; mbuf_rt30_store(v)`), and skipping it is what made a rollback
     * undo itself: the truncate moved v->delta_seg_pba in RAM only, so the
     * caller's own re-index -- spt0_restore does `vol_delta_close(v);
     * vol_delta_mount(v)` two lines later, and vol_delta_mount starts from
     * v->rt.delta_pba -- followed RT30 straight back to the segment the
     * rollback had just abandoned and replayed every post-savepoint record
     * in it. rc was still 0. Structure-before-reference, in both
     * directions. */
    v->rt.delta_pba = seg_pba;
    if (mbuf_rt30_store(v) != 0)
        return -1;
    v->delta_seg_pba = seg_pba;
    v->delta_bump = trunc_off;

    for (j = 0; j < n_newer; j++) {
        invfs_delta_seg_hdr nh;
        if (delta_read_hdr(v, newer[j], &nh) == 0)
            vol_free_blocks(v, newer[j], INVFS_DELTA_SEG_BLOCKS);
    }
    return vmux_barrier(v, "delta truncate");
}

/* How many of the CAPTURED head's bytes are inside `delta_end`. This is
 * the WP96 prefix reader's inversion, verbatim (vol_btree.c:
 * `head_bump = (delta_segs > 1) ? delta_end - (delta_segs-1)*SEG :
 * delta_end`), so the truncate and the prefix reader consume one number the
 * same way. */
static uint64_t delta_head_bump(uint64_t delta_end, uint64_t segs)
{
    uint64_t hb;

    if (segs > 1) {
        hb = delta_end - (segs - 1) * INVFS_DELTA_SEG_BYTES;
    } else {
        hb = delta_end;
    }
    return hb < INVFS_DELTA_SEG_HDR_LEN ? INVFS_DELTA_SEG_HDR_LEN : hb;
}


int vol_delta_truncate(invfs_volume *v, uint64_t delta_end)
{
    uint64_t *chain = NULL;
    size_t nchain = 0, cap = 0;
    uint64_t *newer = NULL;
    size_t n_newer = 0, cap_newer = 0;
    uint64_t offset;
    size_t i;
    int rc = -1;

    if (!v)
        return -1;
    if (delta_end == 0) {
        delta_end = INVFS_DELTA_SEG_HDR_LEN;
    }

    if (v->delta_seg_pba == 0)
        return 0;

    chain = NULL;
    nchain = cap = 0;

    {
        uint64_t cur = v->delta_seg_pba;
        while (cur && nchain < DELTA_MAX_SEGMENTS) {
            invfs_delta_seg_hdr h;
            if (delta_read_hdr(v, cur, &h) != 0)
                break;
            if (nchain >= cap) {
                size_t ncap = cap ? cap * 2 : 8;
                uint64_t *nc = (uint64_t *)realloc(chain, ncap * sizeof *nc);
                if (!nc)
                    goto out;
                chain = nc;
                cap = ncap;
            }
            chain[nchain++] = cur;
            if (h.prev_pba == cur)
                break;
            cur = h.prev_pba;
        }
    }

    if (nchain == 0) {
        rc = 0;
        goto out;
    }

    newer = NULL;
    n_newer = 0;
    cap_newer = 0;

    /* EXACT path. A byte count alone cannot say WHERE the cut is once the
     * chain has rolled: delta_end is the capture's count, and the head that
     * count was measured against is no longer the head. The capture already
     * recorded which one it was (v->spn_delta_head / v->spn_delta_segs,
     * set next to the delta_end it wrote), so use them: free every segment
     * NEWER than the captured head, cut the captured head to its own bump,
     * and leave everything older alone. That is exactly the state the
     * capture described.
     *
     * Without this, a rollback that spans a rollover keeps the newest
     * segment's records and re-adds records the older one had already
     * passed -- and returns 0. The byte-count path below cannot fix that;
     * it is only the fallback for a handle whose captured geometry is not
     * in RAM (a remount between the capture and the rollback: SPT0 stores
     * delta_end but not the head pba). */
    if (v->spn_delta_head) {
        size_t hi;
        for (hi = 0; hi < nchain; hi++)
            if (chain[hi] == v->spn_delta_head)
                break;
        if (hi < nchain) {
            for (i = 0; i < hi; i++) {
                if (n_newer >= cap_newer) {
                    size_t ncap = cap_newer ? cap_newer * 2 : 8;
                    uint64_t *nn = (uint64_t *)realloc(newer,
                                                       ncap * sizeof *nn);
                    if (!nn)
                        goto out;
                    newer = nn;
                    cap_newer = ncap;
                }
                newer[n_newer++] = chain[i];
            }
            rc = delta_cut_to(v, chain[hi],
                              delta_head_bump(delta_end, v->spn_delta_segs),
                              newer, n_newer);
            goto out;
        }
        /* the captured head is not in the chain: something re-wrote the
         * chain behind the savepoint. Fall through to byte counting rather
         * than free a segment the capture never described. */
    }

    offset = 0;

    /* Walk the chain NEWEST FIRST, which is the order both producers and
     * consumers of delta_end already agree on:
     *
     *   - the capture counts the head's used bytes and then a FULL segment
     *     per older one (vol_spt0.c: `delta_bytes += (nsegs == 1) ?
     *     v->delta_bump : INVFS_DELTA_SEG_BYTES`, where nsegs==1 IS the
     *     head, and it walks v->delta_seg_pba -> prev_pba);
     *   - the WP96 prefix reader inverts that exactly:
     *     `head_bump = delta_end - (delta_segs-1)*SEG` (vol_btree.c).
     *
     * chain[] is built in that same head -> prev order above, so chain[0]
     * is the head. This loop used to walk it backwards AND give the
     * bump to the OLDEST segment, which contradicted both twins: with a
     * two-segment chain it truncated the head at the wrong offset, freed
     * nothing (the "newer" list came out empty), and returned 0 -- a
     * rollback that silently restored nothing. The head-first walk below
     * is the third copy of one rule, spelled the same way as the other two.
     */
    for (i = 0; i < nchain; i++) {
        uint64_t seg_pba = chain[i];
        uint64_t seg_bytes = (i == 0) ? v->delta_bump : INVFS_DELTA_SEG_BYTES;

        if (offset + seg_bytes > delta_end) {
            size_t j;
            /* everything NEWER than the truncation point goes: chain[0..i-1] */
            for (j = 0; j < i; j++) {
                if (n_newer >= cap_newer) {
                    size_t ncap = cap_newer ? cap_newer * 2 : 8;
                    uint64_t *nn = (uint64_t *)realloc(newer,
                                                       ncap * sizeof *nn);
                    if (!nn)
                        goto out;
                    newer = nn;
                    cap_newer = ncap;
                }
                newer[n_newer++] = chain[j];
            }
            rc = delta_cut_to(v, seg_pba, delta_end - offset, newer, n_newer);
            goto out;
        }
        offset += seg_bytes;
    }

    if (offset < delta_end && nchain > 0) {
        uint64_t last_pba = chain[0];
        invfs_delta_seg_hdr h;

        if (delta_read_hdr(v, last_pba, &h) != 0)
            goto out;

        for (i = 1; i < nchain; i++) {
            uint64_t npba = chain[nchain - i];
            if (n_newer >= cap_newer) {
                size_t ncap = cap_newer ? cap_newer * 2 : 8;
                uint64_t *nn = (uint64_t *)realloc(newer, ncap * sizeof *nn);
                if (!nn)
                    goto out;
                newer = nn;
                cap_newer = ncap;
            }
            newer[n_newer++] = npba;
        }

        v->delta_seg_pba = last_pba;
        v->delta_bump = h.prev_pba == last_pba
                       ? INVFS_DELTA_SEG_HDR_LEN
                       : delta_end - offset + INVFS_DELTA_SEG_HDR_LEN;
        if (v->delta_bump > INVFS_DELTA_SEG_BYTES)
            v->delta_bump = INVFS_DELTA_SEG_BYTES;

        for (size_t j = 0; j < n_newer; j++) {
            invfs_delta_seg_hdr nh;
            if (delta_read_hdr(v, newer[j], &nh) == 0) {
                vol_free_blocks(v, newer[j], INVFS_DELTA_SEG_BLOCKS);
            }
        }

        if (vmux_barrier(v, "delta truncate") < 0)
            goto out;

        rc = 0;
        goto out;
    }

    rc = 0;
out:
    free(chain);
    free(newer);
    return rc;
}

void vol_delta_close(invfs_volume *v)
{
    if (!v)
        return;
    di_free(v->delta_index);
    v->delta_index = NULL;
    v->delta_seg_pba = 0;
    v->delta_bump = 0;
    v->delta_ready = 0;
    v->delta_records = 0;
    v->delta_segments = 0;
    v->delta_bytes = 0;
    v->delta_seq = 0;
    v->delta_seg_gen = 0;
    v->delta_oldest_seq = 0;
    v->delta_oldest_when = 0;
    v->delta_pending = 0;
    v->delta_pending_bytes = 0;
    v->delta_group_max = 0;
    v->delta_group_bytes = 0;
    dl_staged_free(v);   /* WP606: retained spans die with the session */
    v->delta_rewrite_needed = 0;
    /* WP607: retire heap dies too; the blocks were never freed (no fence
     * proved the mutations), so they stay allocated -- honest. */
    if (v->delta_retire) {
        size_t _i;
        for (_i = 0; _i < v->delta_nretire; _i++)
            dl_retire_free_ent(&v->delta_retire[_i]);
        free(v->delta_retire);
        v->delta_retire = NULL;
        v->delta_nretire = 0;
        v->delta_cretire = 0;
    }
    if (v->deferred_retire) {
        size_t _i;
        for (_i = 0; _i < v->deferred_nretire; _i++)
            dl_retire_free_ent(&v->deferred_retire[_i]);
        free(v->deferred_retire);
        v->deferred_retire = NULL;
        v->deferred_nretire = 0;
        v->deferred_cretire = 0;
    }
}
