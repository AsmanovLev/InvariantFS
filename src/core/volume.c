/*
 * volume.c — InvariantFS volume access layer
 *
 *   vol_open / vol_close
 *   vol_alloc  (bitmap free-list cursor)
 *   vol_write_raw (allocate blocks in RAW zone + write)
 *   vol_read_block (read raw bytes at pba)
 *   vol_flush  (bitmap range + two-device commit tail)
 *
 * Metadata zone layout:
 *   [0 .. bitmap_blocks):            block bitmap
 *   [bitmap_blocks .. +mapper):      metadata extent mapper (MET0 + table)
 *   [bitmap_blocks+mapper .. +res):  reserved (unused on this format)
 *   [bitmap_blocks+reserved .. end): append-only record area
 *
 * The  namespace itself is NOT here: it is the RT30 double slot plus a
 * COW B+ tree base and an append-only Delta Log (vol_metabuf.c,
 * vol_delta.c, vol_btree.c, vol_fold.c). The record area above is the
 * metadata EXTENT pool the tree's base pages are allocated from.
 */

/* _GNU_SOURCE for assorted GNU extensions used below. The pba-ref map
 * lock (g_pba_ref_mu) is recursive because callers re-enter it with the
 * lock held (the vol_cpack.c pattern); it is built at runtime via
 * pthread_once + PTHREAD_MUTEX_RECURSIVE instead of the _NP static
 * initializer, which is glibc-only and breaks musl builds. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <time.h>
#include "perf_counters.h"
#include "vol_fault.h"   /* WP-IO-LOCK: pba_ref_rebuild test seam */

static inline double vol_now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}
#include "volume_internal.h"
#include "vol_metabuf.h"
#include "vol_delta.h"
#include "vol_spt0.h"
#include "vol_anchor.h"
#include "ivpack_loader.h"
#ifdef INVFS_CORRUPT_DEBUG
#include <stdarg.h>
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif
#ifndef _WIN32
#include <sys/syscall.h>
#endif
#endif


static const uint64_t JOURNAL_BLOCKS = INVFS_JOURNAL_BLOCKS;
static int g_sweep_ui_active;

void invfs_sweep_ui_set(int active)
{
    g_sweep_ui_active = active ? 1 : 0;
}

int invfs_sweep_ui_active(void)
{
    return g_sweep_ui_active;
}

#ifdef INVFS_CORRUPT_DEBUG
/* CORRUPT_DEBUG sink + per-thread stage tag (see volume.h). One line per
 * event, line-buffered; $INVFS_CORRUPT_TRACE names a shared append file
 * (daemon and offline sweep can write the same one -- lines are short so
 * O_APPEND keeps them whole), otherwise stderr. */
static __thread const char *cd_tag_tls = NULL;
static FILE *cd_sink = NULL;
#ifdef _WIN32
#define CD_TID() ((int)GetCurrentProcessId())
#else
#define CD_TID() ((int)syscall(SYS_gettid))
#endif
void invfs_cd_set_tag(const char *tag)
{
    cd_tag_tls = tag;
}
void invfs_cd_log(const char *fmt, ...)
{
    va_list ap;
    struct timespec ts;
    long ms;
    if (!cd_sink) {
        const char *p = getenv("INVFS_CORRUPT_TRACE");
        cd_sink = (p && *p) ? fopen(p, "a") : stderr;
        if (!cd_sink)
            cd_sink = stderr;
        setvbuf(cd_sink, NULL, _IOLBF, 0);
    }
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ms = (long)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
    fprintf(cd_sink, "[CD t=%ld.%03ld %s pid=%d tid=%d] ", ms / 1000, ms % 1000,
            cd_tag_tls ? cd_tag_tls : "?", (int)getpid(), (int)CD_TID());
    va_start(ap, fmt);
    vfprintf(cd_sink, fmt, ap);
    va_end(ap);
    fputc('\n', cd_sink);
}
#endif


/* vol_bm_dirty() (volume_internal.h) widens the dirty byte range so
 * vol_flush writes just that slice instead of the whole bitmap. */


/* WP-DEFER, the dev1 leg: every metadata page is written to BOTH devices
 * synchronously (blkio_pwrite to v->io and v->io2 below). The dev1 device is
 * the HDD, and that leg is what turns a 4 KiB metadata page into a ~715 ms
 * stall: measured on the stand, one unlink that flushed a page wrote 4 KiB,
 * read 0, and spent 715 ms, all of it attributed to vol_unlink's retire
 * phase. Group commit already batches the ops; it is the HDD leg that pays.
 *
 * The volume already TOLERATES dev1 being behind: vol_mirror_compare detects
 * divergence and mirror_resync repairs it at the next flush. So the leg can
 * be queued and drained by vol_commit_mirror instead of paid inline.
 *
 * OFF BY DEFAULT, deliberately. While the queue is non-empty dev1 is behind,
 * and if dev0 dies in that window the tail of the metadata is gone -- that is
 * a DATA LOSS window, and it must be chosen with a stated policy, not by a
 * flag default quietly changing durability. INVFS_MIRROR_DEFER=1 enables it
 * for measurement and for a future stated window.
 *
 * Entries carry their volume: a process can have more than one open (the unit
 * tests do), and a queued write must never land on another volume's device.
 * A push that would mix volumes writes synchronously instead. */
#define MIRROR_Q_MAX 64
struct mirror_pend { invfs_volume *v; uint64_t off; uint32_t len; uint8_t *buf; };
static struct mirror_pend g_mq[MIRROR_Q_MAX];
static int g_mq_n;
static pthread_mutex_t g_mq_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t mirror_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}
/* The stated window: with INVFS_MIRROR_DEFER=1 the dev1 leg (write AND
 * barrier) is allowed to lag dev0 by up to this many milliseconds. That lag
 * IS the data-loss window if dev0 dies, which is why it is opt-in and named
 * rather than a constant nobody reads. 0 = drain on every fence. */
static uint64_t mirror_window_ms(void)
{
    static long w = -1;
    if (w < 0) {
        const char *e = getenv("INVFS_MIRROR_WINDOW_MS");
        w = e && *e ? atol(e) : 1000;
        if (w < 0) w = 0;
    }
    return (uint64_t)w;
}
static uint64_t g_mq_last_ms;
static int mirror_defer_on(void)
{
    static int r = -1;
    if (r < 0) { const char *e = getenv("INVFS_MIRROR_DEFER"); r = (e && *e == '1'); }
    return r;
}
static int mirror_q_flush_locked(invfs_volume *v)
{
    int i, keep = 0;
    for (i = 0; i < g_mq_n; i++) {
        if (g_mq[i].v != v) { g_mq[keep++] = g_mq[i]; continue; }
        if (blkio_pwrite(&v->io2, g_mq[i].off, g_mq[i].buf, g_mq[i].len) != 0) {
            int j;
            for (j = i; j < g_mq_n; j++) free(g_mq[j].buf);
            g_mq_n = keep;
            vol_io_error_latch(v, "metadata mirror write (dev1, deferred)");
            return -1;
        }
        free(g_mq[i].buf);
    }
    g_mq_n = keep;
    return 0;
}
static int mirror_q_push(invfs_volume *v, uint64_t off, const uint8_t *buf,
                         uint32_t len)
{
    uint8_t *c;
    pthread_mutex_lock(&g_mq_mu);
    if (g_mq_n && g_mq[0].v != v) {        /* do not mix volumes */
        pthread_mutex_unlock(&g_mq_mu);
        return blkio_pwrite(&v->io2, off, buf, len);
    }
    if (g_mq_n == MIRROR_Q_MAX && mirror_q_flush_locked(v) != 0) {
        pthread_mutex_unlock(&g_mq_mu);
        return -1;
    }
    c = (uint8_t *)malloc(len);
    if (!c) {
        pthread_mutex_unlock(&g_mq_mu);
        return blkio_pwrite(&v->io2, off, buf, len);
    }
    memcpy(c, buf, len);
    g_mq[g_mq_n].v = v;
    g_mq[g_mq_n].off = off;
    g_mq[g_mq_n].len = len;
    g_mq[g_mq_n].buf = c;
    g_mq_n++;
    pthread_mutex_unlock(&g_mq_mu);
    return 0;
}

/* CRC convention: over the 24-byte descriptor with the crc32c field
 * itself read as zero (i.e. the bytes 0x100..0x117 of block 0). */
static uint32_t rdp0_crc(const invfs_rdp0 *rd)
{
    invfs_rdp0 t = *rd;
    t.crc32c = 0;
    return invfs_crc32c(&t, sizeof t);
}


/* Persist (rd != NULL) or clear (rd == NULL) the RDP0 descriptor by
 * read-modify-write of the whole block 0. vol_write_sb only ever writes
 * the 144-byte struct at offset 0, so the reserved tail survives state
 * flips; on a raw device the full-block write is what the alignment
 * demands anyway. The in-memory copy follows the disk state. */
int vol_write_rdp0(invfs_volume *v, const invfs_rdp0 *rd)
{
    uint8_t blk[INVFS_BLOCK_SIZE];
    /* Block 0 is not "the superblock": it carries RDP0 (0x100), the DEVT
     * (0x2A0) and the published RT30 root (0x9D0), and metadata is mirrored
     * write-through. This function used to io_read() the block from v->io and
     * io_write() it back to v->io -- dev0 only, from a buffer read earlier.
     *
     * Two consequences, both measured on the stand: dev1 never received RDP0
     * updates at all (an incomplete mirror), and the write could put a STALE
     * DEVT back over a bump another thread had already made. That is the
     * permanent sync_seq gap of 1 we chased (694509 on the SSD vs 694508 on
     * the HDD, stable across every flush) -- and every boot paid a 32 GB
     * metadata resync to "repair" it, which meanwhile widened the window for
     * the same race to happen again.
     *
     * Now: read through the mux (one source of truth), re-serialize the DEVT
     * from memory WITH its CRC so a stale buffer cannot resurrect an old
     * sequence, and write the whole block through the mux so both devices
     * receive it. */
    if (vmux_pread(v, 0, blk, sizeof blk) != 0)
        return -1;
    if (rd) {
        invfs_rdp0 t = *rd;
        memcpy(t.magic, "RDP0", 4);
        t.pad = 0;
        t.crc32c = 0;
        t.crc32c = rdp0_crc(&t);
        memcpy(blk + INVFS_RDP0_OFF, &t, sizeof t);
        v->rd = t;
        v->rd_present = 1;
    } else {
        memset(blk + INVFS_RDP0_OFF, 0, sizeof(invfs_rdp0));
        memset(&v->rd, 0, sizeof v->rd);
        v->rd_present = 0;
    }
    if (v->ndev >= 2) {
        invfs_devt dt = v->st.devt;
        memcpy(dt.magic, "DEVT", 4);
        dt.crc32c = 0;
        dt.crc32c = devt_crc(&dt);
        memcpy(blk + INVFS_DEVT_OFF, &dt, sizeof dt);
    }
    if (vmux_pwrite(v, 0, blk, sizeof blk) != 0)
        return -1;
    return 0;
}



/* ==================== WP25: two-device mux ====================
 * The engine addresses the volume in the GLOBAL block space (the
 * concatenation of dev0 + dev1; the DEVT descriptor at block 0 carries
 * the per-device sizes). The mux is the only place that knows the split:
 *
 *   - [0, meta_end_bytes): the metadata span (superblock+descriptors,
 *     bitmap, journal, inode area). Mirrored on BOTH devices at the SAME
 *     local offsets. Writes are writethrough to both before the commit
 *     barrier; a dev0 write failure logs + drops dev0 for the rest of the
 *     session (its DEVT sync_seq then necessarily lags -> the next open
 *     resyncs it from dev1, newest state wins); a dev1 failure latches
 *     the volume (WP22c semantics: dev1 is the canonical store).
 *   - [meta_end, dev0_blocks*4K): dev0 data (the RAW zone + the tier
 *     arena). Read/write dev0; a failure is the caller's business (the
 *     read path fails over to the dev1 mirror, see seg_read_checked).
 *   - [dev0_blocks*4K, ...): dev1 data (the canonical shadow zone), local
 *     offset = global - dev0 end.
 *
 * Degraded mount (dev0 absent): metadata reads come from the dev1 mirror,
 * dev1 data reads work, anything needing dev0 fails (-1) so the engine's
 * failover paths (RAW mirror, tier copy skip) engage; writes are refused
 * upstream (read-only degraded mount).
 *
 * With ndev < 2 every call is a straight passthrough to dev0's blkio --
 * the single-device path is byte-identical to the pre-WP25 one. */

static uint64_t mux_dev0_bytes(const invfs_volume *v)
{
    return v->st.dev0_blocks * (uint64_t)INVFS_BLOCK_SIZE;
}


int vmux_seek(invfs_volume *v, uint64_t off)
{
    v->st.mux_pos = off;
    return 0;
}


/* one non-straddling slice; vmux_read/vmux_write split at the routing
 * boundaries (metadata span end, dev0/dev1 boundary) */
static int vmux_pread1(invfs_volume *v, uint64_t off, void *buf, size_t len)
{
    if (off < v->st.meta_end_bytes) {
        /* metadata: dev0 primary (unless absent or session-stale), fail
         * over to the dev1 mirror on any io failure. The mirror sits at
         * the SAME local offset on dev1. A session-stale mirror
         * (dev_skip[1]: its DEVT did not check out at open) is NOT a
         * failover source -- serving known-old metadata could resurrect
         * superseded records; fail loudly instead. */
        if (v->io_open[0] && !v->st.dev_skip[0] &&
            blkio_pread(&v->io, off, buf, len) == 0)
            return 0;
        if (v->io_open[0] && !v->st.dev_skip[0] && !v->st.metaread_logged) {
            v->st.metaread_logged = 1;
            fprintf(stderr, "vol: metadata read failing over to the dev1 "
                    "mirror (dev0 io error)\n");
        }
        if (v->io_open[1] && !v->st.dev_skip[1])
            return blkio_pread(&v->io2, off, buf, len);
        return -1;
    }
    if (off < mux_dev0_bytes(v)) {
        /* dev0 data (RAW zone / tier arena) */
        if (!v->io_open[0] || v->st.dev_skip[0])
            return -1;   /* degraded or dead: the engine fails over */
        return blkio_pread(&v->io, off, buf, len);
    }
    /* dev1 data (canonical shadow) */
    if (!v->io_open[1] || v->st.dev_skip[1])
        return -1;
    return blkio_pread(&v->io2, off - mux_dev0_bytes(v), buf, len);
}


int vmux_pread(invfs_volume *v, uint64_t off, void *buf, size_t len)
{
    uint8_t *out = (uint8_t *)buf;

    if (v->ndev < 2 && !v->st.degraded) {
        return blkio_pread(&v->io, off, buf, len);
    }
    while (len) {
        size_t n = len;
        if (off < v->st.meta_end_bytes && off + n > v->st.meta_end_bytes)
            n = (size_t)(v->st.meta_end_bytes - off);
        if (off < mux_dev0_bytes(v) && off + n > mux_dev0_bytes(v))
            n = (size_t)(mux_dev0_bytes(v) - off);
        if (vmux_pread1(v, off, out, n) != 0)
            return -1;
        out += n;
        off += n;
        len -= n;
    }
    return 0;
}


int vmux_read(invfs_volume *v, void *buf, size_t len)
{
    INVFS_PERF_ADD(PERF_VMUX_READS, 1);
    INVFS_PERF_ADD(PERF_VMUX_READ_BYTES, len);
    uint64_t off = v->st.mux_pos;
    int rc = vmux_pread(v, off, buf, len);
    if (rc == 0) v->st.mux_pos = off + len;
    return rc;
}


static int vmux_pwrite1(invfs_volume *v, uint64_t off,
                        const void *buf, size_t len)
{
    if (off < v->st.meta_end_bytes) {
        /* metadata: writethrough mirror to BOTH devices (same local
         * offset). dev0 fail -> log + sticky skip + continue on dev1
         * (rule 3: not a full latch; the DEVT sync_seq bump in vol_flush
         * then necessarily misses dev0 -> staleness is detectable).
         * dev1 fail -> the canonical store is gone: latch (WP22c). */
        int wrote = 0;
        if (v->st.degraded) {
            fprintf(stderr, "vol: metadata write refused: DEGRADED mount "
                    "(dev0 absent), the volume is read-only\n");
            return -1;
        }
        if (v->io_open[0] && !v->st.dev_skip[0]) {
            if (blkio_pwrite(&v->io, off, buf, len) != 0) {
                v->st.dev_skip[0] = 1;
                fprintf(stderr, "vol: dev0 metadata write failed at %llu; "
                        "continuing on dev1 (dev0 will resync at next "
                        "open)\n", (unsigned long long)off);
            } else {
                wrote = 1;
            }
        }
        if (v->io_open[1] && !v->st.dev_skip[1]) {
            if (mirror_defer_on()) {
                if (mirror_q_push(v, off, buf, (uint32_t)len) != 0)
                    return -1;
            } else if (blkio_pwrite(&v->io2, off, buf, len) != 0) {
                vol_io_error_latch(v, "metadata mirror write (dev1)");
                return -1;
            }
            wrote = 1;
        }
        return wrote ? 0 : -1;
    }
    if (off < mux_dev0_bytes(v)) {
        if (!v->io_open[0] || v->st.dev_skip[0]) {
            /* WP25 degraded: the op needs dev0, which is absent -- fail
             * loudly (EIO) with the plain reason */
            if (v->st.degraded && !v->st.metaread_logged) {
                v->st.metaread_logged = 1;
                fprintf(stderr, "vol: write to device 0 refused: DEGRADED "
                        "mount (dev0 absent) -- EIO. Reattach dev0 for "
                        "read-write.\n");
            }
            return -1;
        }
        return blkio_pwrite(&v->io, off, buf, len);
    }
    if (!v->io_open[1] || v->st.dev_skip[1])
        return -1;
    return blkio_pwrite(&v->io2, off - mux_dev0_bytes(v), buf, len);
}


int vmux_pwrite(invfs_volume *v, uint64_t off, const void *buf, size_t len)
{
    const uint8_t *in = (const uint8_t *)buf;

    if (v->ndev < 2 && !v->st.degraded) {
        return blkio_pwrite(&v->io, off, buf, len);
    }
    while (len) {
        size_t n = len;
        if (off < v->st.meta_end_bytes && off + n > v->st.meta_end_bytes)
            n = (size_t)(v->st.meta_end_bytes - off);
        if (off < mux_dev0_bytes(v) && off + n > mux_dev0_bytes(v))
            n = (size_t)(mux_dev0_bytes(v) - off);
        if (vmux_pwrite1(v, off, in, n) != 0)
            return -1;
        in += n;
        off += n;
        len -= n;
    }
    return 0;
}


int vmux_write(invfs_volume *v, const void *buf, size_t len)
{
    uint64_t off = v->st.mux_pos;
    /* PERF: this is the REAL storage layer, not blkio_write. volume_internal.h:184
     * defines io_write(c,buf,len) as vmux_write(v_of_blk(c),buf,len), so every
     * metadata and delta write in the engine funnels through here and never
     * touches blkio_write. Instrumenting blkio first produced a dump of all
     * zeros for blkio writes on a 50-file import, which is how this was found.
     * vmux_pwrite is what fans out to the two devices, so the ratio of
     * (blkio write bytes) to (vmux write bytes) is the write amplification of
     * the multi-device path. */
    INVFS_PERF_ADD(PERF_VMUX_WRITES, 1);
    INVFS_PERF_ADD(PERF_VMUX_WRITE_BYTES, len);
    int rc = vmux_pwrite(v, off, buf, len);
    if (rc == 0) v->st.mux_pos = off + len;
    return rc;
}


void vmux_close(invfs_volume *v)
{
    if (v->io_open[0]) { blkio_close(&v->io);  v->io_open[0] = 0; }
    if (v->io_open[1]) { blkio_close(&v->io2); v->io_open[1] = 0; }
}


/* CRC convention: over the descriptor with the crc32c field read as zero
 * (the RDP0 rule). */
uint32_t devt_crc(const invfs_devt *d)
{
    invfs_devt t = *d;
    t.crc32c = 0;
    return invfs_crc32c(&t, sizeof t);
}


/* Persist the in-memory DEVT, mirrored by the mux to every writable
 * (non-skipped) device.
 *
 * WP99: this wrote the WHOLE of block 0 back (read-modify-write of 4 KiB)
 * with only the 188 DEVT bytes patched. Block 0 is the one region every
 *  publisher rewrites: the RT30 root descriptor (0x9D0) is stored there
 * by mbuf_rt30_store / mbuf_root_publish, and the SPT0 save-point
 * descriptor (0xA00) likewise. A read-modify-write of the block is
 * therefore a lost-update against any of them, and the DEVT bump is about
 * to run on every metadata store flush (WP99), which turns that race from a rare
 * interleaving into a per-flush one. The DEVT occupies 0x2A0..0x35C, which
 * overlaps neither the superblock (0x00..0x90) nor the RT30/SPT0
 * descriptors, so writing just the descriptor is equivalent for the DEVT
 * and cannot clobber its neighbours. */
int vol_write_devt(invfs_volume *v)
{
    invfs_devt t;
    INVFS_PERF_ADD(PERF_DEVT_WRITES, 1);
    if (v->ndev != 2) return 0;
    t = v->st.devt;
    memcpy(t.magic, "DEVT", 4);
    t.crc32c = 0;
    t.crc32c = devt_crc(&t);
    /* Write the descriptor DIRECTLY to each writable device instead of going
     * through the mux.
     *
     * The mux is the right path for metadata in general, but not here: the
     * resync writes the same page through blkio_pwrite, and on the stand that
     * interleaving left dev1 holding the PRE-bump value while the call still
     * reported success -- caught by the self-check below as
     * "devt: MISMATCH right after the bump: dev0=697511 dev1=697510". One
     * unlucky flush per boot is enough to make every following open declare
     * the mirror stale.
     *
     * Writing both devices explicitly costs nothing (188 bytes each), makes the
     * ordering against the resync unambiguous, and cannot be silently absorbed
     * by the mux's own state. */
    if (v->io_open[0] && !v->st.dev_skip[0] &&
        blkio_pwrite(&v->io, INVFS_DEVT_OFF, &t, sizeof t) != 0) {
        v->st.dev_skip[0] = 1;
        fprintf(stderr, "vol: dev0 DEVT write failed; continuing on dev1 "
                "(dev0 will resync at next open)\n");
    }
    if (v->io_open[1] && !v->st.dev_skip[1] &&
        blkio_pwrite(&v->io2, INVFS_DEVT_OFF, &t, sizeof t) != 0) {
        vol_io_error_latch(v, "DEVT write (dev1)");
        return -1;
    }
    v->st.devt = t;
    /* Self-check: the certificate is only worth anything if BOTH devices
     * actually hold it. The gap this catches was measured on the stand as
     * sync_seq 697302 on the SSD vs 697301 on the HDD, stable across every
     * following flush, and invisible to everything except the open-time
     * comparison -- which could only answer by copying gigabytes.
     *
     * Two 188-byte reads per flush (a few per second) are cheap enough to
     * leave in: an invariant that is never checked is an invariant nobody
     * knows is broken. Rate-limited so a persistent fault cannot flood the
     * log. */
    if (v->io_open[1] && !v->st.dev_skip[1]) {
        static unsigned long mismatches;
        invfs_devt r0, r1;
        if (blkio_pread(&v->io, INVFS_DEVT_OFF, &r0, sizeof r0) == 0 &&
            blkio_pread(&v->io2, INVFS_DEVT_OFF, &r1, sizeof r1) == 0 &&
            r0.sync_seq != r1.sync_seq) {
            if (mismatches < 20) {
                fprintf(stderr, "devt: MISMATCH right after the bump: "
                        "dev0=%llu dev1=%llu (wrote %llu); the mirror "
                        "certificate did not land on both devices\n",
                        (unsigned long long)r0.sync_seq,
                        (unsigned long long)r1.sync_seq,
                        (unsigned long long)t.sync_seq);
            } else if (mismatches == 20) {
                fprintf(stderr, "devt: further mismatches are not logged\n");
            }
            mismatches++;
        }
    }
    return 0;
}


/* Storage barrier over both present devices. 0 = all good; 1 = dev0's
 * barrier failed (dev0 is now session-skipped and provably stale -- the
 * DEVT bump here lands on dev1 only, so the divergence is visible at the
 * next open and triggers the resync); -1 = dev1 failed (the caller
 * latches: the canonical store may have lost acknowledged writes --
 * WP22c). */
/* MEASUREMENT (INVFS_TRACE_BARRIER=1): which device, and from where, costs
 * the milliseconds. Two hypotheses about the ~700 ms unlink stall have been
 * disproved by measurement already (delta placement, the dev1 write leg);
 * this names the device and the caller instead of guessing a third time. */
static uint64_t bar_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static int bar_trace(void)
{
    static int r = -1;
    if (r < 0) { const char *e = getenv("INVFS_TRACE_BARRIER"); r = (e && *e == '1'); }
    return r;
}

int vmux_barrier(invfs_volume *v, const char *what)
{
    uint64_t b0 = 0, b1 = 0, b2 = 0;
    int tr = bar_trace();
    if (tr) b0 = bar_ns();
    if (v->ndev < 2 && !v->st.degraded) {
        int rc = blkio_flush(&v->io);
        if (tr) {
            uint64_t d = bar_ns() - b0;
            if (d > 50000000ull)
                fprintf(stderr, "[bar] %-24s dev0=%6.1f ms (single-device)\n",
                        what ? what : "-", (double)d / 1e6);
        }
        return rc == 0 ? 0 : -1;
    }
    if (tr) b1 = bar_ns();
    if (v->io_open[0] && !v->st.dev_skip[0] && blkio_flush(&v->io) != 0) {
        v->st.dev_skip[0] = 1;
        fprintf(stderr, "vol: dev0 barrier failed (%s); continuing on "
                "dev1, dev0 is stale until the next open resyncs it\n",
                what ? what : "barrier");
        v->st.devt.sync_seq++;
        if (vol_write_devt(v) != 0)
            return -1;
    }
    if (tr) b2 = bar_ns();
    if (v->io_open[1] &&
        !(!v->closing && mirror_defer_on() && mirror_window_ms() > 0 &&
          g_mq_n && mirror_now_ms() - g_mq_last_ms < mirror_window_ms())) {
        if (blkio_flush(&v->io2) != 0)
            return -1;
    }
    if (tr) {
        uint64_t d0 = b1 - b0, d1 = b2 - b1, d2 = bar_ns() - b2;
        if (d0 + d1 + d2 > 50000000ull)
            fprintf(stderr, "[bar] %-24s dev0=%6.1f dev1=%6.1f tail=%6.1f ms\n",
                    what ? what : "-", (double)d0 / 1e6, (double)d1 / 1e6,
                    (double)d2 / 1e6);
    }
    return v->st.dev_skip[0] ? 1 : 0;
}


/* Metadata mirror resync (WP25 rule 5): open found one device's metadata
 * span older than the other's (sync_seq mismatch), or a write/barrier
 * failure session-skipped a device. The whole span [0, meta_end) is
 * copied from the newer device to the stale one (both hold it at
 * identical local offsets); the DEVT bump in vol_flush then marks them
 * equal. Newest state wins; the run is logged. */
/* How far a resync really has to go.
 *
 * The mirrored span is the whole RESERVED metadata area -- 32 GB on the stand
 * -- but reserved is not used: the zone is sized for the worst case, and a
 * volume that holds 5.9 GB of data occupies a small prefix of it. Copying (and
 * even just reading) the tail is what made a repair cost minutes.
 *
 * The block bitmap is the safe answer: a live metadata page is an ALLOCATED
 * block, so the highest set bit is a provable upper bound on what any walk of
 * the metadata can reach. Everything above it is free space that only looks
 * like metadata because the zone is reserved for it. Nothing above the bound
 * can be lost by not copying it, because nothing above it is in use.
 *
 * If the bitmap is not loaded (the volume opened before the manifest could be
 * allocated), fall back to the full span: a slow repair is correct, a repair
 * that guesses is not. */
static uint64_t meta_used_end(invfs_volume *v)
{
    uint64_t zs = v->sb.metadata_zone_start;
    uint64_t zb = v->sb.metadata_zone_blocks;
    uint64_t hi = 0, nbytes, i;
    int k;

    if (!v->bitmap || !zb)
        return v->st.meta_end_bytes;
    nbytes = (zb + 7) / 8;
    for (i = nbytes; i-- > 0; ) {
        if (!v->bitmap[i])
            continue;
        for (k = 7; k >= 0; k--) {
            uint64_t bit = i * 8 + (uint64_t)k;
            if (bit >= zb)
                continue;                 /* padding past the zone */
            hi = zs + bit;
            goto found;
        }
    }
found:
    if (!hi)
        return (zs + 1) * (uint64_t)INVFS_BLOCK_SIZE;   /* front page only */
    {
        uint64_t end = (hi + 1) * (uint64_t)INVFS_BLOCK_SIZE;
        return end > v->st.meta_end_bytes ? v->st.meta_end_bytes : end;
    }
}

static int mirror_resync(invfs_volume *v)
{
    int loser = v->st.resync_winner ^ 1;
    blkio *src = v->st.resync_winner ? &v->io2 : &v->io;
    blkio *dst = loser ? &v->io2 : &v->io;
    uint8_t *buf = (uint8_t *)malloc(BLKIO_BOUNCE);
    uint8_t *cmp = (uint8_t *)malloc(BLKIO_BOUNCE);
    uint64_t off = 0, end = meta_used_end(v);
    uint64_t equal_bytes = 0, wrote_bytes = 0;

    if (!buf || !cmp) { free(buf); free(cmp); return -1; }
    fprintf(stderr, "vol: mirror resync: dev%d <- dev%d (%llu bytes in use of "
            "the %llu reserved; newest state wins)\n", loser,
            v->st.resync_winner, (unsigned long long)end,
            (unsigned long long)v->st.meta_end_bytes);
    while (off < end) {
        size_t n = (size_t)((end - off) > BLKIO_BOUNCE ? BLKIO_BOUNCE
                                                       : end - off);
        if (blkio_pread(src, off, buf, n) != 0) {
            fprintf(stderr, "vol: mirror resync: read failed at %llu\n",
                    (unsigned long long)off);
            free(buf);
            free(cmp);
            return -1;
        }
        /* Compare before writing. The span is the whole RESERVED metadata
         * area (32 GB on the stand) while a divergence is normally a handful
         * of pages, so the old blind copy spent minutes rewriting identical
         * bytes onto the HDD. Reading both sides still costs the scan, but the
         * writes -- the slow part on a spinning disk, and the part that keeps
         * the window open for the next race -- now happen only where the two
         * devices really differ. A failed READ of the loser is not an error
         * here: it means "unknown", which the write below resolves. */
        if (blkio_pread(dst, off, cmp, n) == 0 && memcmp(buf, cmp, n) == 0) {
            equal_bytes += n;
            off += n;
            continue;
        }
        if (blkio_pwrite(dst, off, buf, n) != 0) {
            free(buf);
            free(cmp);
            fprintf(stderr, "vol: mirror resync: dev%d write failed\n",
                    loser);
            if (loser == 1) {
                /* the canonical store refused: WP22c territory */
                vol_io_error_latch(v, "mirror resync write (dev1)");
            }
            return -1;   /* a dev0 loser stays session-skipped */
        }
        wrote_bytes += n;
        off += n;
    }
    free(buf);
    free(cmp);
    fprintf(stderr, "vol: mirror resync: %llu of %llu bytes already equal, "
            "%llu written\n", (unsigned long long)equal_bytes,
            (unsigned long long)end, (unsigned long long)wrote_bytes);
    if (blkio_flush(dst) != 0) {
        if (loser == 1)
            vol_io_error_latch(v, "mirror resync barrier (dev1)");
        return -1;
    }
    v->st.dev_skip[loser] = 0;
    v->st.resync_pending = 0;
    return 0;
}


/* The two-device commit tail (WP25 rule 5), in one place so both flush
 * paths use the same protocol: repair a stale mirror (newest state wins),
 * then bump the DEVT sync_seq so the next open can certify that both
 * devices carry the same state.
 *
 * WP99: this used to be the inline tail of the v2 path only. vol_flush's
 * VOLF_META branch returns before it, so on Meta the DEVT sync_seq was
 * frozen at its mkfs value for the life of the volume -- which made BOTH
 * halves of the mirror protocol inert: the staleness DETECTION could never
 * fire, and a divergence detected some other way (a dev0 barrier failure,
 * which does bump the DEVT from inside vmux_barrier) was never repaired.
 * The failure was silent and it was data loss: rewinding dev0's block 0
 * rolls the RT30 root descriptor (0x9D0, inside block 0 on ) back, the
 * stale generation is adopted as live, and the next publish drops every
 * delta record written past it -- on BOTH devices, because the mirror is
 * write-through -- while invf-fsck still walked the tree it could reach
 * and printed OK.
 *
 * The  caller runs this AFTER the barrier that made the published root
 * durable, so the DEVT bump certifies a generation both devices hold. It is
 * deliberately NOT accompanied by a bare vol_write_sb here: on  the
 * superblock's live neighbour in block 0 is the RT30 root, which the
 * publish path already stores and barriers, and v->sb.state is the v2
 * crash-state machine, whose  activation is a separate question. The
 * block-0 image that reaches the devices does get rewritten every flush
 * anyway, because the DEVT lives in it. */
static int vol_commit_mirror(invfs_volume *v)
{
    if (v->ndev != 2 || v->st.degraded)
        return 0;
    /* Everything the deferred dev1 leg has been holding lands here, but only
     * once the stated window has expired: draining on every fence would pay
     * the same HDD barrier the deferral exists to avoid (measured: 715 ms,
     * 4 KiB written, nothing read). While the window is open dev1 is behind
     * and the DEVT below says so -- dev0/DEVT stay the authority, and
     * mirror_resync repairs dev1 from them if it falls further behind. */
    pthread_mutex_lock(&g_mq_mu);
    if (g_mq_n) {
        if (!v->closing && mirror_defer_on() && mirror_window_ms() > 0 &&
            mirror_now_ms() - g_mq_last_ms < mirror_window_ms()) {
            pthread_mutex_unlock(&g_mq_mu);
            return 0;
        }
        if (mirror_q_flush_locked(v) != 0) {
            pthread_mutex_unlock(&g_mq_mu);
            return -1;
        }
        if (blkio_flush(&v->io2) != 0) {
            pthread_mutex_unlock(&g_mq_mu);
            vol_io_error_latch(v, "metadata mirror barrier (dev1, deferred)");
            return -1;
        }
        g_mq_last_ms = mirror_now_ms();
    }
    pthread_mutex_unlock(&g_mq_mu);
    if (0)
        return -1;
    if (v->st.resync_pending)
        mirror_resync(v);   /* failures keep the loser skipped */
    v->st.devt.sync_seq++;
    if (vol_write_devt(v) != 0) {
        vol_io_error_latch(v, "DEVT write");
        return -1;
    }
    /* The DEVT is the CERTIFICATE that both devices hold this generation, and
     * it is written AFTER the flush's own barrier -- so without a barrier of
     * its own it can stay in a device's write cache. The HDD leg has no FUA
     * (dmesg: "doesn't support DPO or FUA", write cache enabled), so a power
     * cut can leave one side certified and the other not.
     *
     * Measured on the stand: sync_seq 693544 (SSD) vs 693543 (HDD), stable
     * across every following flush, and every boot saw a phantom divergence
     * and copied the whole 32 GB metadata span to repair it. The resync's own
     * bump has the same hole, which is why the gap never healed.
     *
     * One extra barrier per flush is the price of the certificate meaning what
     * it says. */
    if (vmux_barrier(v, " DEVT") < 0) {
        vol_io_error_latch(v, "DEVT barrier");
        return -1;
    }
    return 0;
}


int vol_ndev(const invfs_volume *v)     { return v ? v->ndev : 0; }
int vol_degraded(const invfs_volume *v) { return v && v->st.degraded; }
int vol_mirror_stale(const invfs_volume *v)
{
    return v && (v->st.resync_pending || v->st.dev_skip[0] || v->st.dev_skip[1]);
}


/* ---- WP651 slice 1: the storage-domain accessors (vol_storage.h) ----
 * volume.c is the OWNER of v->st (it is the only writer), so inside this
 * file the fields are named directly; the functions below are the seam the
 * rest of the tree goes through. Each one has a caller outside volume.c --
 * vol_crash.c/vol_tier.c/vol_write.c ask about degraded, vol_resize.c and
 * vol_sweep.c about dev0_blocks, vol_read.c about a session-skipped dev0 --
 * and there is deliberately nothing here without one (WP651 rule 2). */
int vol_st_degraded(const invfs_volume *v)
{
    return v && v->st.degraded;
}

uint64_t vol_st_dev0_blocks(const invfs_volume *v)
{
    return v ? v->st.dev0_blocks : 0;
}

int vol_st_dev_skipped(const invfs_volume *v, int dev)
{
    if (!v || (unsigned)dev > 1u)
        return 0;
    return v->st.dev_skip[dev];
}

const invfs_devt *vol_st_devt(const invfs_volume *v)
{
    return v ? &v->st.devt : NULL;
}

/* Adopting a rewritten table and refreshing the cached dev1 span is ONE
 * step: dev1_blocks is a copy of devt.dev_blocks[1], and the two used to be
 * assigned back-to-back at each of the three sites that change the table.
 * dev0_blocks is not derived from this write (mkfs fixes it; the resize that
 * calls this grows the tail device only), so it is left alone -- which is
 * what vol_resize.c did before, and what it still does. */
void vol_st_devt_commit(invfs_volume *v, const invfs_devt *dt)
{
    if (!v || !dt)
        return;
    v->st.devt = *dt;
    v->st.dev1_blocks = dt->dev_blocks[1];
}


/* ================= WP99: which device is stale? =================
 * The two-device volumes keep their metadata span mirrored write-through,
 * so "is one of them behind?" has to be answerable from the devices
 * themselves, without trusting any in-RAM state. Two independent signals
 * exist, and neither is sufficient alone:
 *
 *   DEVT.sync_seq   the protocol's own sequence, bumped once per
 *                   two-device flush (vol_commit_mirror). It is blind on
 *                   any volume whose flushes never reached the bump --
 *                   which, before WP99, was EVERY metadata store volume, because
 *                   vol_flush returned out of its VOLF_META branch above the
 *                   tail that holds the bump. The DEVT on such a volume
 *                   still carries its mkfs value forever, so a rewound (or
 *                   half-lost) dev0 block 0 brings back a matching
 *                   sync_seq and the comparison sees nothing. It is also
 *                   blind in the other direction: a dev0 that lost only the
 *                   0x9D0..0xA00 region of block 0 keeps an intact DEVT.
 *
 *   block-0 gen     the RT30 root generation at INVFS_RT_OFF: monotone,
 *                   rewritten on every publish, and on Meta it is the
 *                   ONLY content of block 0 that orders two copies of the
 *                   same volume against each other. It does not exist on
 *                   v2 (the area is reserved-zero), so a signal that is
 *                   absent on this format is skipped, not treated as a
 *                   mismatch.
 *
 * A divergence is declared when EITHER available signal says so. DEVT wins
 * when the two disagree: a dev0 whose DEVT is behind is provably behind
 * the last commit even if its RT30 looks current, which is the case a
 * partial block-0 loss produces.
 *
 * This is the ONE place the question is asked. The mount decision
 * (wp25_open_dev1) and the reporting verdict (invf-fsck, invf-verify) both
 * call it, so the two can never disagree about whether a volume is safe.
 *
 * `stale` (out) is the LOSING device, 0 or 1, or -1 when the devices
 * agree / the volume is not comparable. `why` (out) names the signal that
 * fired, or the reason the devices could not be compared. Returns 0 when
 * the two devices were compared, -1 when they could not be (single
 * device, degraded, a device absent, or an io error). */
static void mirror_signal(const uint8_t *blk, unsigned long long *devt_seq,
                          int *devt_ok, unsigned long long *gen, int *gen_ok)
{
    const invfs_devt *d = (const invfs_devt *)(blk + INVFS_DEVT_OFF);
    const invfs_rt *r = (const invfs_rt *)(blk + INVFS_RT_OFF);

    *devt_ok = 0;
    *gen_ok = 0;
    *devt_seq = 0;
    *gen = 0;
    if (memcmp(d->magic, "DEVT", 4) == 0 && d->version == INVFS_DEVT_VERSION
        && devt_crc(d) == d->crc32c) {
        *devt_seq = d->sync_seq;
        *devt_ok = 1;
    }
    if (memcmp(r->magic, "RT30", 4) == 0 && r->version == INVFS_RT_VERSION
        && invfs_crc32c(r, offsetof(invfs_rt, crc32c)) == r->crc32c) {
        *gen = r->seq;
        *gen_ok = 1;
    }
}


int vol_mirror_compare(invfs_volume *v, int *stale, const char **why)
{
    uint8_t b0[INVFS_BLOCK_SIZE], b1[INVFS_BLOCK_SIZE];
    unsigned long long d0, d1, g0, g1;
    int dok0, dok1, gok0, gok1;

    if (stale) *stale = -1;
    if (why)   *why = NULL;
    if (!v) return -1;
    /* Not comparable: a single-device volume has no mirror, and a degraded
     * mount (dev0 absent) has nothing to compare dev1 against. */
    if (v->ndev != 2 || v->st.degraded || !v->dev0_present ||
        !v->io_open[0] || !v->io_open[1]) {
        if (why) *why = "not a two-device mount";
        return -1;
    }
    /* Read each device DIRECTLY. vmux_pread would hide exactly what is being
     * looked for: it serves the metadata span from dev0 unless dev0 is
     * already known to be skipped. */
    if (blkio_pread(&v->io, 0, b0, sizeof b0) != 0 ||
        blkio_pread(&v->io2, 0, b1, sizeof b1) != 0) {
        if (why) *why = "block 0 unreadable on a device";
        return -1;
    }
    mirror_signal(b0, &d0, &dok0, &g0, &gok0);
    mirror_signal(b1, &d1, &dok1, &g1, &gok1);

    if (dok0 && dok1 && d0 != d1) {
        if (stale) *stale = d0 < d1 ? 0 : 1;
        if (why) *why = "DEVT sync_seq";
        return 0;
    }
    if (dok0 != dok1) {
        /* One device carries a valid device table and the other does not:
         * the one without it cannot be the newer copy. */
        if (stale) *stale = dok0 ? 1 : 0;
        if (why) *why = "DEVT presence";
        return 0;
    }
    if (gok0 && gok1 && g0 != g1) {
        if (stale) *stale = g0 < g1 ? 0 : 1;
        if (why) *why = "block-0 root generation";
        return 0;
    }
    if (gok0 != gok1) {
        if (stale) *stale = gok0 ? 1 : 0;
        if (why) *why = "block-0 root descriptor presence";
        return 0;
    }
    if (!dok0 && !gok0 && !gok1) {
        if (why) *why = "neither device carries a DEVT or an RT30 root";
        return -1;
    }
    if (why) *why = "in sync";
    return 0;
}


/* DEVT sanity: a descriptor that claims 2 devices must agree with the
 * superblock it sits next to. */
static int devt_sane(const invfs_devt *d, const invfs_superblock *sb)
{
    if (d->version != INVFS_DEVT_VERSION) return 0;
    if (d->dev_count != 2) return 0;
    if (!d->dev_blocks[0] || !d->dev_blocks[1]) return 0;
    if (d->dev_blocks[0] + d->dev_blocks[1] != sb->total_blocks) return 0;
    if (memcmp(d->vol_uuid, sb->uuid, 16) != 0) return 0;
    return 1;
}


/* Open + validate device 1 of a 2-device volume. The path comes from
 * INVFS_DEV1 (wins) or the DEVT path hint. Returns 0 with io2 open and
 * locked, or -1 (loud). */
static int wp25_open_dev1(invfs_volume *v, const char *hint)
{
    const char *d1 = getenv("INVFS_DEV1");
    invfs_devt d2;
    int rc;

    if (!d1 || !*d1) d1 = hint;
    if (!d1 || !*d1) {
        fprintf(stderr, "vol_open: %s: two-device volume, device 1 not "
                "given (set INVFS_DEV1)\n", v->path);
        return -1;
    }
    rc = blkio_open(&v->io2, d1,
                    blkio_looks_like_device(d1) ? BLKIO_EXCLUSIVE : 0);
    if (rc != 0) {
        fprintf(stderr, "vol_open: %s: device 1 %s: %s\n", v->path, d1,
                blkio_strerror(rc));
        return -1;
    }
    v->io_open[1] = 1;
#ifndef _WIN32
    if (flock(v->io2.fd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "vol_open: %s: device 1 %s is in use by another "
                "process\n", v->path, d1);
        vmux_close(v);
        return -1;
    }
#endif
    v->st.path2 = strdup(d1);
    /* dev1 carries the canonical data: refuse to run without it */
    if (blkio_capacity(&v->io2) <
        v->st.devt.dev_blocks[1] * (uint64_t)INVFS_BLOCK_SIZE) {
        fprintf(stderr, "vol_open: %s: device 1 %s is smaller than the "
                "device table says (%llu blocks)\n", v->path, d1,
                (unsigned long long)v->st.devt.dev_blocks[1]);
        return -1;
    }
    if (blkio_pread(&v->io2, INVFS_DEVT_OFF, &d2, sizeof d2) != 0 ||
        memcmp(d2.magic, "DEVT", 4) != 0 || devt_crc(&d2) != d2.crc32c) {
        /* no readable table on dev1: treat it as stale (dev0's table is
         * authoritative); the next flush resyncs dev1's metadata span
         * wholesale, which rewrites its block 0 */
        fprintf(stderr, "vol_open: %s: device 1 has no valid DEVT; "
                "treating it as stale\n", v->path);
        v->st.resync_pending = 1;
        v->st.resync_winner = 0;
        v->st.dev_skip[1] = 1;    /* metadata writes skip dev1 until resync */
        return 0;
    }
    /* WP99: a SELF-VALID device table that is not this volume's device 1 is
     * a different volume (or a device that was re-purposed), not a stale
     * copy of ours. That distinction is load-bearing, because the "treat it
     * as stale" branch above ends in mirror_resync, which copies this
     * volume's whole metadata span over the loser: accepting a foreign
     * device here means the first write DESTROYS it. The check used to be
     * `!devt_sane(...)` folded into the branch above, so a wrong
     * INVFS_DEV1 -- which is an operator pointing the tool at the wrong
     * image, and which tools/test-multidev.sh leg 9 was doing to the E
     * volume -- mounted happily and quietly overwrote the other volume.
     * A stale device 1 still carries a valid table for THIS volume, which
     * is exactly what identifies it, so nothing legitimate is refused. */
    if (!devt_sane(&d2, &v->sb)) {
        fprintf(stderr, "vol_open: %s: %s carries a valid device table, but "
                "it is not this volume's device 1 (geometry %llu+%llu blocks, "
                "uuid %02x%02x%02x%02x vs this volume's %llu+%llu, "
                "%02x%02x%02x%02x); refusing to mount rather than resync over "
                "it -- check INVFS_DEV1 / the DEVT device-1 hint\n",
                v->path, d1,
                (unsigned long long)d2.dev_blocks[0],
                (unsigned long long)d2.dev_blocks[1],
                d2.vol_uuid[0], d2.vol_uuid[1], d2.vol_uuid[2], d2.vol_uuid[3],
                (unsigned long long)v->st.devt.dev_blocks[0],
                (unsigned long long)v->st.devt.dev_blocks[1],
                v->sb.uuid[0], v->sb.uuid[1], v->sb.uuid[2], v->sb.uuid[3]);
        return -1;
    }
    if (d2.dev_blocks[0] != v->st.devt.dev_blocks[0] ||
        d2.dev_blocks[1] != v->st.devt.dev_blocks[1]) {
        fprintf(stderr, "vol_open: %s: device 1 DEVT disagrees with "
                "device 0 on the geometry; refusing to mount\n", v->path);
        return -1;
    }
    /* WP99: the divergence decision now comes from vol_mirror_compare,
     * which asks both devices for the two staleness signals and declares a
     * divergence when EITHER available one fires. The v2 behaviour is a
     * strict subset of it: the DEVT sync_seq branch below used to be the
     * ONLY check, so on Meta -- where no flush ever bumped sync_seq, see
     * vol_commit_mirror -- it could never fire, and a rewound dev0 block 0
     * was adopted as the live generation. The RT30 root generation is the
     * signal that sees it. */
    {
        int stale = -1;
        const char *why = NULL;
        if (vol_mirror_compare(v, &stale, &why) == 0 && stale >= 0) {
            v->st.resync_pending = 1;
            v->st.resync_winner = stale ^ 1;
            if (stale == 0)
                v->st.dev_skip[0] = 1;
            fprintf(stderr, "vol_open: metadata mirror divergence: dev%d "
                    "is stale (%s disagrees); reads fail over to dev%d, "
                    "resync at the next flush\n",
                    stale, why ? why : "block 0", stale ^ 1);
        }
    }
    return 0;
}


/* Degraded bootstrap (WP25 rule 5): the dev0 image is absent. With
 * INVFS_DEV1 set we open device 1 alone, read its block 0 directly, and
 * continue as a READ-ONLY volume serving every structure from the dev1
 * mirror. */
static int wp25_open_degraded(invfs_volume *v)
{
    const char *d1 = getenv("INVFS_DEV1");
    uint8_t blk[INVFS_BLOCK_SIZE];
    invfs_devt d2;
    int rc;

    if (!d1 || !*d1)
        return -1;
    rc = blkio_open(&v->io2, d1,
                    blkio_looks_like_device(d1) ? BLKIO_EXCLUSIVE : 0);
    if (rc != 0) {
        fprintf(stderr, "vol_open: degraded open: device 1 %s: %s\n",
                d1, blkio_strerror(rc));
        return -1;
    }
    v->io_open[1] = 1;
    if (blkio_pread(&v->io2, 0, blk, sizeof blk) != 0)
        goto bad;
    memcpy(&v->sb, blk, sizeof v->sb);
    if (memcmp(v->sb.magic, INVFS_MAGIC, 8) != 0 ||
        invfs_crc32c(&v->sb, offsetof(invfs_superblock, checksum)) !=
            v->sb.checksum)
        goto bad;
    /* The degraded leg is the same format gate as the primary one: the
     * mirror's superblock decides, through invfs_format_accept. */
    {
        char why[512];
        if (invfs_format_accept(&v->sb, d1, why, sizeof why) < 0) {
            fprintf(stderr, "vol_open: %s\n", why);
            goto bad;
        }
    }
    memcpy(&d2, blk + INVFS_DEVT_OFF, sizeof d2);
    if (memcmp(d2.magic, "DEVT", 4) != 0 || devt_crc(&d2) != d2.crc32c ||
        !devt_sane(&d2, &v->sb)) {
        fprintf(stderr, "vol_open: degraded open: %s is not device 1 of a "
                "two-device InvariantFS volume (no valid DEVT)\n", d1);
        goto bad;
    }
    if (blkio_capacity(&v->io2) <
        d2.dev_blocks[1] * (uint64_t)INVFS_BLOCK_SIZE) {
        fprintf(stderr, "vol_open: degraded open: %s is smaller than the "
                "device table says\n", d1);
        goto bad;
    }
    v->st.path2 = strdup(d1);
    v->st.devt = d2;
    v->st.devt_present = 1;
    v->ndev = 2;
    v->dev0_present = 0;
    v->st.degraded = 1;
    v->st.dev0_blocks = d2.dev_blocks[0];
    v->st.dev1_blocks = d2.dev_blocks[1];
    v->st.meta_end_bytes = (v->sb.metadata_zone_start +
                         v->sb.metadata_zone_blocks) *
                        (uint64_t)INVFS_BLOCK_SIZE;
    {
        const char *rm_env = getenv("INVFS_RAW_MIRROR");
        if (rm_env) {
            v->st.raw_mirror = (strcmp(rm_env, "1") == 0 || strcmp(rm_env, "true") == 0);
        } else {
            v->st.raw_mirror = 0; /* default: raw_mirror=0 */
        }
    }
    v->arena_start = v->sb.raw_zone_start + v->sb.raw_zone_blocks;
    v->arena_blocks = v->st.dev0_blocks > v->arena_start
                    ? v->st.dev0_blocks - v->arena_start : 0;
    return 0;
bad:
    vmux_close(v);
    return -1;
}


/* WP-M1: log the RT30  root-area descriptor the open settled on. This used
 * to do its own read of block 0 and complain on failure; it now reports the
 * state mbuf_rt30_load() already resolved, because a volume that recovered
 * off the ANC0 tail anchor has a perfectly good descriptor and must not also
 * be told it is "presenting an empty namespace". A descriptor that really is
 * absent or torn is still a warning, not a refusal -- the RDP0 "absent"
 * convention, which keeps a  mkfs interrupted before the RT30 write
 * openable. */
static void probe_rt30(invfs_volume *v)
{
    const invfs_rt *rt = &v->rt;

    if (!v->rt_present) {
        fprintf(stderr, "vol_open: %s: RT30  root descriptor absent or "
                "torn; presenting an empty namespace\n", v->path);
        return;
    }
    if (getenv("INVFS_DEBUG"))
        fprintf(stderr, "vol_open:  root descriptor: page_size=%u "
                "seq=%llu root_slot=%llu/%llu delta_pba=%llu%s\n",
                (unsigned)rt->page_size,
                (unsigned long long)rt->seq,
                (unsigned long long)rt->root_slot[0],
                (unsigned long long)rt->root_slot[1],
                (unsigned long long)rt->delta_pba,
                v->anchor_adopted ? " (from the ANC0 tail anchor)" : "");
}


/* Reserve/bootstrap (owner request): scan the volume's own pack
 * store into its registry section. Best-effort and read-only: a
 * missing .invariantfs (the common case), an unreadable manifest, or
 * an os/arch mismatch skips silently-or-loudly (the register call
 * logs), and NEVER fails the open. Runs at the end of vol_open_inner,
 * when reads already work. */
static int vol_scan_pack_dir(invfs_volume *v, const char *packdir)
{
    int cap = 64, n = 0, i, loaded = 0;
    invfs_dirent *ents = NULL;
    for (;;) {
        free(ents);
        ents = (invfs_dirent *)malloc((size_t)cap * sizeof *ents);
        if (!ents)
            return 0;
        n = vol_list_dir(v, packdir, ents, cap);
        if (n < 0) {
            free(ents);
            return 0;
        }
        if (n < cap)
            break;
        cap *= 2;
    }
    for (i = 0; i < n; i++) {
        char nm[256];
        size_t nl;
        snprintf(nm, sizeof nm, "%s", ents[i].name);
        nl = strlen(nm);
        while (nl && nm[nl - 1] == '/')
            nm[--nl] = '\0';

        /* ADR-007: direct .ivpack files */
        if (nl >= 7 && strcmp(nm + nl - 7, ".ivpack") == 0) {
            char fpath[352];
            snprintf(fpath, sizeof fpath, "%s/%s", packdir, nm);
            uint64_t ino = vol_find(v, fpath);
            if (ino) {
                uint8_t *buf = NULL;
                size_t blen = 0;
                if (vol_read_file(v, ino, &buf, &blen) == 0 && buf) {
                    const uint8_t *mdata = NULL;
                    size_t mlen = 0;
                    if (ivpack_find_entry_mem(buf, blen, "manifest", &mdata, &mlen, NULL, 0) == 0 && mdata) {
                        if (invfs_codec_register_pack_mem(fpath, mdata, mlen, v) == 0)
                            loaded++;
                    }
                    free(buf);
                }
            }
            continue;
        }

        /* Legacy .codecpack directories */
        if (nl >= 11 && strcmp(nm + nl - 10, ".codecpack") == 0) {
            char mpath[352], dirlabel[352];
            if (snprintf(mpath, sizeof mpath, "%s/%s/manifest", packdir, nm) < (int)sizeof mpath) {
                uint64_t ino = vol_find(v, mpath);
                if (ino) {
                    uint8_t *buf = NULL;
                    size_t blen = 0;
                    if (vol_read_file(v, ino, &buf, &blen) == 0 && buf) {
                        snprintf(dirlabel, sizeof dirlabel, "%s/%s", packdir, nm);
                        if (invfs_codec_register_pack_mem(dirlabel, buf, blen, v) == 0)
                            loaded++;
                        free(buf);
                    }
                }
            }
        }
    }
    free(ents);
    return loaded;
}

static void vol_load_volume_packs(invfs_volume *v)
{
    /* One slot per KIND, so the mount line can say what was actually found
     * instead of one opaque total. "packs" is the mixed catch-all mkfs and
     * older trees leave things in; "codecpacks" is the legacy directory
     * form the .ivpack files replaced. */
    static const char *subdirs[] = {
        ".invariantfs/packs/containers",
        ".invariantfs/packs/codecs",
        ".invariantfs/packs/helpers",
        ".invariantfs/packs",
        ".invariantfs/codecpacks",
    };
    int n[sizeof(subdirs) / sizeof(subdirs[0])];
    int loaded = 0;

    for (size_t s = 0; s < sizeof(subdirs) / sizeof(subdirs[0]); s++) {
        n[s] = vol_scan_pack_dir(v, subdirs[s]);
        loaded += n[s];
    }

    /* Printed on EVERY mount, zeros included. The question "what did this
     * volume load" is one an operator asks precisely when the answer is
     * "nothing" and the file they expected to be handled is not. The
     * built-in count is there so the two numbers can be told apart: packs
     * this volume brought, versus codecs this binary already has. */
    fprintf(stderr, "vol: packs from volume: %d container, %d codec (+%d legacy), "
                    "%d helper, %d other; built-in codecs: %d\n",
            n[0], n[1], n[4], n[2], n[3], invfs_codec_builtin_count());
}

static invfs_volume *vol_open_inner(const char *path, int *err_out)
{
    double t_open_start = vol_now_sec();
    double t_after_sb = 0, t_after_mbuf = 0, t_after_delta = 0, t_after_pba = 0, t_after_cpacks = 0;
    int dummy_err = 0;
    int *err = err_out ? err_out : &dummy_err;
    char devbuf[64];
    const char *real;
    int rc;
    invfs_volume *v = (invfs_volume *)calloc(1, sizeof(invfs_volume));
    if (!v) { *err = -1; return NULL; }
    (void)pthread_rwlock_init(&v->meta_lock, NULL);
    (void)pthread_mutex_init(&v->rc_mu, NULL);
    /* WP-heat-table-concurrent-safe: the read-heat table is reached from the
     * lock-free read path (fuse_fs.c releases g_io_lock before vol_read_range),
     * so it carries its own leaf mutex rather than relying on a caller's. */
    heat_locks_init(v);
    /* WP-cpack-map-copy-out: same reason, same shape. The parsed !mbrmap
     * cache grows (realloc) and compacts on the lock-free read path, so it
     * carries its own leaf mutex rather than relying on a caller's. */
    cpack_locks_init(v);
    (void)pthread_mutex_init(&v->pba_warmup_mu, NULL);
    (void)pthread_mutex_init(&v->rt_root_mu, NULL);
    (void)pthread_mutex_init(&v->bitmap_mu, NULL);
    (void)pthread_mutex_init(&v->bm_flush_mu, NULL);
    (void)pthread_mutex_init(&v->orph_mu, NULL);
    (void)pthread_mutex_init(&v->fold_side_mu, NULL);
    (void)pthread_cond_init(&v->pba_warmup_cv, NULL);
    v->pba_warmup_started = 0;
    v->pba_warmup_done = 0;
    v->pba_warmup_stop = 0;

    /* "W:" is the shorthand a user types; CreateFileW needs "\\.\W:". Store
       the normalized form, so diagnostics name what was actually opened. */
    real = blkio_normalize(path, devbuf, sizeof devbuf);
    v->path = strdup(real);
    v->dev0_present = 1;

    /* A device is taken exclusively -- locked and dismounted. Two processes
       each holding their own in-memory bitmap and L2P would corrupt the
       volume between them, which is why an image file is opened without
       FILE_SHARE_WRITE too. It also stops Windows from mounting whatever
       filesystem it believes is there and writing that filesystem's metadata
       over ours. */
    rc = blkio_open(&v->io, real,
                    blkio_looks_like_device(real) ? BLKIO_EXCLUSIVE : 0);
    if (rc != 0) {
        /* WP25: with INVFS_DEV1 set a missing dev0 is the DEGRADED leg:
         * open device 1 alone and serve read-only from the mirror. */
        if (wp25_open_degraded(v) != 0) {
            fprintf(stderr, "vol_open: %s: %s\n", real, blkio_strerror(rc));
            *err = -2;
            free(v->path);
            pthread_rwlock_destroy(&v->meta_lock);
            pthread_mutex_destroy(&v->rc_mu);
            pthread_mutex_destroy(&v->rt_root_mu);
            pthread_mutex_destroy(&v->bitmap_mu);
            pthread_mutex_destroy(&v->bm_flush_mu);
            pthread_mutex_destroy(&v->orph_mu);
            pthread_mutex_destroy(&v->fold_side_mu);
            pthread_mutex_destroy(&v->pba_warmup_mu);
            pthread_cond_destroy(&v->pba_warmup_cv);
            heat_locks_destroy(v);
            cpack_locks_destroy(v);   /* WP-cpack-map-copy-out */
            free(v);
            return NULL;
        }
        fprintf(stderr, "vol_open: DEGRADED: %s: device 0 absent; serving "
                "READ-ONLY from the dev1 mirror %s (reattach dev0 for "
                "read-write)\n", real, v->st.path2);
    } else {
        v->io_open[0] = 1;
    }
#ifndef _WIN32
    /* POSIX twin of the Windows no-share open above: a lingering FUSE daemon
     * finishing its drain and an offline tool (invf-cp/invf-sweep) writing
     * the same image corrupt it between their in-memory bitmaps/L2P (seen
     * in the wild: stale-position record appends clobbering fresh records).
     * LOCK_NB: fail loudly instead of waiting. Released by close().
     * Set INVFS_RO_LOCK=1 / INVFS_ALLOW_SHARED=1 for concurrent read-only utilities. */
    int ltype = (getenv("INVFS_ALLOW_SHARED") || getenv("INVFS_RO_LOCK")) ? LOCK_SH : LOCK_EX;
    /* Name the errno: a bare 'in use' hid EINVAL/ENOSYS-class failures
     * behind a holder that never existed (ISO install runs proved it).
     * EWOULDBLOCK genuinely means a live holder; anything else is the
     * syscall refusing, and the remedy is different. */
    int lerr = 0;
    if (v->io_open[0] && flock(v->io.fd, ltype | LOCK_NB) != 0)
        lerr = errno;
    else if (v->io_open[1] && flock(v->io2.fd, ltype | LOCK_NB) != 0)
        lerr = errno;
    if (lerr != 0) {
        fprintf(stderr, "vol_open: %s: image is in use by another process (flock: %s)\n",
                real, strerror(lerr));
        *err = -2;
        goto fail;
    }
#endif
    if (io_seek(&v->io, 0) != 0 ||
        io_read(&v->io, &v->sb, sizeof(v->sb)) != 0) { *err = -3; goto fail; }
    if (memcmp(v->sb.magic, INVFS_MAGIC, 8) != 0) { *err = -4; goto fail; }
    if (invfs_crc32c(&v->sb, offsetof(invfs_superblock, checksum)) != v->sb.checksum)
        { *err = -5; goto fail; }

    /* Format gate: VOLF_META (authoritative marker) then generation, decided
     * once in invfs_format_accept. Every structure below this line is read
     * through that gate. A refused volume is untouched: there is no converter
     * (invf-migrate-v2 went with the machinery it migrated, and no v1/v2->
     * path ever existed in-tree), so the honest advice is "re-import from a
     * copy or restore from backup". */
    {
        char why[512];
        int rc = invfs_format_accept(&v->sb, real, why, sizeof why);
        if (rc < 0) {
            fprintf(stderr, "vol_open: %s\n", why);
            *err = rc;
            goto fail;
        }
    }

    /* WP25: the DEVT device table at 0x2A0 (block 0 reserved area, the
     * RDP0 convention: absent = zeros = single-device). When it names two
     * devices, open device 1 here so every structure read below (bitmap,
     * metadata extents) can fail over to the mirror. dev1 holds the
     * canonical data: a volume that cannot reach dev1 is refused loudly
     * (the degraded leg covers dev0-absent only). */
    if (!v->st.devt_present) {
        invfs_devt dt;
        memset(&dt, 0, sizeof dt);
        if (io_seek(&v->io, INVFS_DEVT_OFF) == 0 &&
            io_read(&v->io, &dt, sizeof dt) == 0 &&
            memcmp(dt.magic, "DEVT", 4) == 0) {
            if (devt_crc(&dt) != dt.crc32c || dt.version != INVFS_DEVT_VERSION) {
                fprintf(stderr, "vol_open: %s: DEVT device table is torn; "
                        "cannot tell the device geometry -- refusing to "
                        "mount (reattach both devices / run invf-fsck)\n",
                        real);
                *err = -5; goto fail;
            }
            if (dt.dev_count == 2) {
                if (!devt_sane(&dt, &v->sb)) {
                    fprintf(stderr, "vol_open: %s: DEVT/superblock "
                                    "mismatch; refusing to mount\n", real);
                    *err = -5; goto fail;
                }
                v->st.devt = dt;
                v->st.devt_present = 1;
            } else if (dt.dev_count != 1) {
                fprintf(stderr, "vol_open: %s: DEVT dev_count %u "
                                "unsupported\n", real, dt.dev_count);
                *err = -5; goto fail;
            }
        }
        if (v->st.devt_present && v->st.devt.dev_count == 2) {
            v->ndev = 2;
            v->st.dev0_blocks = v->st.devt.dev_blocks[0];
            v->st.dev1_blocks = v->st.devt.dev_blocks[1];
            v->st.meta_end_bytes = (v->sb.metadata_zone_start +
                                 v->sb.metadata_zone_blocks) *
                                (uint64_t)INVFS_BLOCK_SIZE;
            {
        const char *rm_env = getenv("INVFS_RAW_MIRROR");
        if (rm_env) {
            v->st.raw_mirror = (strcmp(rm_env, "1") == 0 || strcmp(rm_env, "true") == 0);
        } else {
            v->st.raw_mirror = 0; /* default: raw_mirror=0 */
        }
    }
            v->arena_start = v->sb.raw_zone_start + v->sb.raw_zone_blocks;
            v->arena_blocks = v->st.dev0_blocks > v->arena_start
                            ? v->st.dev0_blocks - v->arena_start : 0;
            if (blkio_capacity(&v->io) <
                v->st.dev0_blocks * (uint64_t)INVFS_BLOCK_SIZE) {
                fprintf(stderr, "vol_open: %s: device 0 is smaller than "
                        "the device table says (%llu blocks)\n", real,
                        (unsigned long long)v->st.dev0_blocks);
                *err = -3; goto fail;
            }
            if (wp25_open_dev1(v, v->st.devt.dev1_hint) != 0) {
                fprintf(stderr, "vol_open: %s: device 1 (the canonical "
                        "data store) is required; refusing to mount. "
                        "Reattach it, or for a dev0-absent READ-ONLY "
                        "mount set INVFS_DEV1 and point the tool at the "
                        "missing dev0 path.\n", real);
                *err = -2; goto fail;
            }
        } else {
            v->ndev = 1;
            v->st.dev0_blocks = v->sb.total_blocks;
        }
    }

    /* WP30 Phase 3: load MET0 descriptor at 0x3A0.
     * Dynamic metadata extents are mandatory: every volume this build
     * opens carries VOLF_META, and every volume it writes stamps
     * format_version INVFS_FORMAT_VERSION (1) WITH a MET0. There is no
     * "no descriptor" layout left to fall back to, only the current layout
     * or refusal (above). A missing/invalid MET0 below is corruption, not
     * generation 0. */
    {
        invfs_met0 m0;
        if (io_seek(&v->io, INVFS_MET0_OFF) == 0 &&
            io_read(&v->io, &m0, sizeof(m0)) == 0 &&
            memcmp(m0.magic, INVFS_MET0_MAGIC, 4) == 0) {
            if (meta_met0_crc(&m0) == m0.crc32c &&
                m0.version == INVFS_MET0_VERSION) {
                v->met0 = m0;
                v->met0_present = 1;
                v->meta_active_extent = m0.active_extent;
                v->meta_active_offset = m0.active_offset;
            } else {
                fprintf(stderr, "vol_open: MET0 descriptor CRC/version "
                                "mismatch; volume may be corrupted\n");
                goto fail;
            }
        } else {
            fprintf(stderr, "vol_open: MET0 descriptor not found at offset 0x%llX\n",
                    (unsigned long long)INVFS_MET0_OFF);
            goto fail;
        }
    }

    /* WP59: PCK0 codec-policy descriptor at 0x3C4 (past MET0).
     * Valid magic+CRC loads the descriptor; anything else reads as absent.
     * A CRC mismatch is a torn write -- treated as absent (the volume was
     * written without a known policy; the gate logic handles this). */
    {
        invfs_pck0 pk;
        if (io_seek(&v->io, INVFS_PCK0_OFF) == 0 &&
            io_read(&v->io, &pk, sizeof pk) == 0 &&
            memcmp(pk.magic, "PCK0", 4) == 0) {
            if (pck0_crc(&pk) == pk.crc32c &&
                pk.version == INVFS_PCK0_VERSION &&
                pk.n_codecs <= INVFS_PCK0_MAX_CODECS) {
                v->pk = pk;
                v->pk_present = 1;
            } else {
                fprintf(stderr, "vol_open: PCK0 descriptor CRC/version "
                                "mismatch; treated as absent\n");
            }
        }
    }

    /* WP20b: second block-0 read for the RDP0 redundancy descriptor at
     * 0x100 (past the 144-byte superblock struct; pre-WP20b images carry
     * zeros there -> absent). Valid magic+crc loads the persisted
     * redundancy config; anything else leaves the layer-1 default. */
    v->seal_k1 = SEAL_STRIPE_K;
    {
        invfs_rdp0 rd;
        if (io_seek(&v->io, INVFS_RDP0_OFF) == 0 &&
            io_read(&v->io, &rd, sizeof rd) == 0 &&
            memcmp(rd.magic, "RDP0", 4) == 0) {
            if (rdp0_crc(&rd) == rd.crc32c) {
                v->rd = rd;
                v->rd_present = 1;
            } else {
                fprintf(stderr, "vol_open: RDP0 descriptor CRC mismatch; "
                                "redundancy config ignored\n");
            }
        }
    }
    if (v->rd_present) {
        int l2_ok = (v->rd.l2_algo == INVFS_RDP0_L2_RS_VM ||
                     v->rd.l2_algo == INVFS_RDP0_L2_RS_CAUCHY) &&
                    v->rd.k2 == SEAL2_K &&
                    v->rd.m2 >= SEAL2_M2_MIN && v->rd.m2 <= SEAL2_M2_MAX;
        if (v->rd.l1_algo == INVFS_RDP0_L1_XOR &&
            v->rd.k1 >= 8 && v->rd.k1 <= 128)
            v->seal_k1 = v->rd.k1;
        if (v->rd.l2_algo && !l2_ok) {
            fprintf(stderr, "vol_open: unsupported RDP0 layer-2 shape "
                    "(algo %u, k2 %u, m2 %u); layer 2 ignored\n",
                    (unsigned)v->rd.l2_algo, (unsigned)v->rd.k2,
                    (unsigned)v->rd.m2);
            v->rd.l2_algo = 0;
        }
    }

    /* WP18: an armed resize (RSZ0) takes precedence over everything below --
     * the metadata the current superblock describes may already be partly
     * overwritten, so the roll-forward runs before the bitmap/journal/inode
     * reads. A committed-but-uncleared descriptor is just swept up. */
    {
        invfs_rsz0 rz;
        if (io_seek(&v->io, INVFS_RSZ0_OFF) == 0 &&
            io_read(&v->io, &rz, sizeof rz) == 0 &&
            memcmp(rz.magic, "RSZ0", 4) == 0) {
            if (rsz0_crc(&rz) != rz.crc32c || !rsz0_sane(v, &rz)) {
                /* torn/desc corrupt: the apply it armed never started (the
                 * arm precedes it), so the old metadata is intact -- ignore
                 * the descriptor and let the RECOVERY path below decide */
                fprintf(stderr, "vol_open: ignoring a corrupt RSZ0 resize "
                                "descriptor\n");
            } else if (v->st.degraded) {
                /* the roll-forward WRITES the metadata span; the dev1
                 * mirror alone cannot run it (the mirror would diverge
                 * from the half-moved dev0 state). Reattach dev0. */
                fprintf(stderr, "vol_open: %s: an interrupted resize is "
                        "pending and the volume is DEGRADED (dev0 absent); "
                        "reattach dev0 to finish the resize\n", real);
                *err = -10; goto fail;
            } else if (v->sb.total_blocks == rz.old_total) {
                if (vol_rsz0_apply(v, &rz) != 0) {
                    fprintf(stderr, "vol_open: resize roll-forward failed; "
                                    "volume left for invf-fsck/retry\n");
                    *err = -10; goto fail;
                }
                fprintf(stderr, "vol_open: completed an interrupted resize "
                        "(%llu -> %llu blocks)\n",
                        (unsigned long long)rz.old_total,
                        (unsigned long long)v->sb.total_blocks);
            } else if (v->sb.total_blocks == rz.new_sb.total_blocks) {
                /* committed, only the descriptor clear was lost */
                uint8_t z[sizeof(invfs_rsz0)];
                memset(z, 0, sizeof z);
                if (io_seek(&v->io, INVFS_RSZ0_OFF) == 0)
                    io_write(&v->io, z, sizeof z);
            } else {
                fprintf(stderr, "vol_open: RSZ0 resize descriptor matches "
                                "neither the current nor its target size; "
                                "ignored\n");
            }
        }
    }

    v->bitmap_blocks = (v->sb.total_blocks / 8 + INVFS_BLOCK_SIZE - 1) / INVFS_BLOCK_SIZE;
    v->bitmap = (uint8_t *)calloc(1, (size_t)v->bitmap_blocks * INVFS_BLOCK_SIZE);
    if (!v->bitmap) { *err = -6; goto fail; }
    if (io_seek(&v->io, v->sb.metadata_zone_start * INVFS_BLOCK_SIZE) != 0 ||
        io_read(&v->io, v->bitmap, (size_t)v->bitmap_blocks * INVFS_BLOCK_SIZE) != 0)
        { *err = -7; goto fail; }

    /* WP30 Phase 5: load metadata extent mapper table. Every volume this
     * build opens carries a valid MET0 (Phase 3 refuses otherwise), so
     * met0_present is always set here; the else branch below is defensive
     * dead code, not a legacy path. */
    if (v->met0_present) {
        if (meta_mapper_load(v) != 0) { *err = -7; goto fail; }
        v->journal_start = v->sb.metadata_zone_start + v->bitmap_blocks +
                           INVFS_META_EXT_BLOCKS;
    } else {
        /* Legacy layout: journal starts right after the bitmap */
        v->journal_start = v->sb.metadata_zone_start + v->bitmap_blocks;
    }
    v->journal_pos = v->journal_start * INVFS_BLOCK_SIZE;
    v->inode_area_start = v->journal_start + JOURNAL_BLOCKS;
    v->inode_area_pos = v->inode_area_start * INVFS_BLOCK_SIZE;
    v->inode_area_end = (v->sb.metadata_zone_start + v->sb.metadata_zone_blocks)
                        * INVFS_BLOCK_SIZE;

    /* WP30: on a mapper volume the append cursor is extent-relative.
     * Rebase the cursor onto the active extent so writers append inside
     * extent 0 and readers find what was written there. */
    if (v->met0_present && v->meta_mapper &&
        v->met0.extent_count > 0 &&
        v->met0.active_extent < (uint64_t)v->met0.extent_count) {
        uint64_t act = meta_mapper_get(v, (size_t)v->met0.active_extent);
        if (act) {
            uint64_t esz = invfs_meta_ext_size(act);
            uint64_t off = v->met0.active_offset < esz ? v->met0.active_offset : esz;
            uint64_t first_pba = invfs_meta_ext_pba(act);
            v->inode_area_pos = first_pba * (uint64_t)INVFS_BLOCK_SIZE + off;
            if (v->inode_area_end < first_pba * (uint64_t)INVFS_BLOCK_SIZE + esz)
                v->inode_area_end = first_pba * (uint64_t)INVFS_BLOCK_SIZE + esz;
        }
    }

    /* WP-M1: bring up the metadata store engine. The RT30 descriptor is
     * validated for the round-trip.
     *
     * WP-M5: bring the metadata store base-tree engine up. The root lives
     * in RT30 and the allocator + dirty-bitmap flush are owned by
     * vol_metabuf/vol_btree; the inode API (vol_inode_*) writes the
     * base tree directly (no delta yet). The v2 write engine still does
     * not apply to a  namespace, so refuse its mutations: keep
     * needs_recovery = 1 (the engine-level backstop vol_write_enabled /
     * vol_mark_dirty consult). VOLF_READONLY is cleared *only* so the
     * shared metadata allocator (alloc_blocks) can hand out base pages;
     * the inode path persists the dirty bitmap before it publishes a
     * root, the superblock is never rewritten, so the on-disk READONLY
     * state is untouched. */
    /* WP-M21: idx_init retired (the in-memory name index is gone;
     *  resolves names through the dirent btree). */
    /* ANC0 tail anchor, probed ONCE here and before anything reads
     * block 0's descriptors. The probe is what decides whether the tail
     * block is this volume's anchor at all: on a volume made before the
     * anchor existed its last block is an ordinary data block, and from
     * here on every refresh of the mirror is gated on the answer, so
     * that block is never written. A refusal (a valid anchor belonging
     * to some other geometry) leaves v->anchor_state as a refusal, which
     * is deliberately NOT the same answer as "absent" -- see
     * vol_anchor.c. Only a  volume probes: a v2 volume has no RT30 or
     * SPT0 to mirror and its tail is never touched. */
    t_after_sb = vol_now_sec();
    anchor_probe(v, NULL);
    if (mbuf_rt30_load(v) < 0) { *err = -6; goto fail; }
    probe_rt30(v);
    mbuf_init(v);
    t_after_mbuf = vol_now_sec();
    /* WP-M5: skip the WP-M2 bootstrap pool (see ready in
     * vol_btree.c) -- its cursor resets every open, so reusing it would
     * let a COW write clobber a live page from a previous session. */
    v->mb_boot_cursor = v->mb_boot_end;
    v->mbuf_ready = 1;
    v->needs_recovery = 1;
    /* WP-M19: a degraded  mount (dev0 absent) serves only from the
     * dev1 metadata mirror; keep it READ-ONLY, exactly like the v2
     * degraded leg. A full two-device  mount needs the READONLY bit
     * clear so the shared metadata allocator can hand out base pages. */
    if (v->st.degraded)
        v->sb.vol_flags |= VOLF_READONLY;
    else
        v->sb.vol_flags &= ~(VOLF_READONLY | VOLF_RO_SPACE);
    /* WP-M10: replay the append-only delta chain named by RT30 into the
     * in-memory index (D1). Overlay reads are WP-M11 and fold is WP-M14;
     * this only reconstructs the recent tier so a crash/remount keeps
     * it. A torn tail is truncated inside vol_delta_mount. */
    if (vol_delta_mount(v) != 0) { *err = -6; goto fail; }
    t_after_delta = vol_now_sec();
    /* WP-M16: load the save-point descriptor if one exists. */
    if (spt0_load(v) < 0) { *err = -6; goto fail; }
    if (!invfs_sweep_ui_active())
        fprintf(stderr, "vol_open: %s: format v%d (metadata inode tree): "
                "base root engine up\n", real, INVFS_FORMAT_VERSION);

    /* WP25: with the name/id indexes live, load the tier + RAW-mirror
     * indexes from their owner records (2-device volumes only; a degraded
     * mount needs the RAW mirror for reads). */
    if (v->ndev == 2) {
        v->tier_owner = vol_find(v, "\x01tier0");
        v->rawm_owner = vol_find(v, "\x01rawm");
        wp25_index_load(v);
    }

    v->alloc_cursor = v->sb.raw_zone_start;
    if (v->next_inode_id == 0)
        v->next_inode_id = 1;
    /* WP85: generation 1 is the mount's own; a rollback bumps it and every
     * write session stamped before the bump goes stale (refused, not
     * re-anchored -- see the write_gen declaration). */
    if (v->write_gen == 0)
        v->write_gen = 1;
    /* ENOSPC defaults for images created before the policy fields */
    if (v->sb.reserved_blocks == 0)
        v->sb.reserved_blocks = (uint32_t)(v->sb.total_blocks / 128 + 64);
    if (v->sb.hard_min_blocks == 0)
        v->sb.hard_min_blocks = (uint32_t)(v->sb.total_blocks / 1024 + 16);
    v->free_blocks = vol_count_free(v);
    alloc_state_reset(v);
    /* H5: a volume whose latch persisted in the superblock re-evaluates it
     * at open: space freed while it was offline (fsck reclaim, a resize,
     * a delete in a session that never flushed the flag clear) must not
     * keep it read-only. In RAM only -- persisted by the first flush. */
    vol_readonly_unlatch(v);

    /* Reconstructed-content cache.
     *
     * INVFS_ARC_BYTES sets the budget; 0 disables the cache outright, which is
     * how the tests measure what it is worth and how a memory-tight host opts
     * out. The default is deliberately modest -- this is a userspace FS process
     * that already buffers whole files for writes, and a cache that competes
     * with that is a worse trade than a slower read.
     *
     * K/M/G suffixes are accepted, and anything unparseable falls back to the
     * default with a complaint. Both matter because the failure was silent and
     * looked like success: "256M" parsed as 256 *bytes*, which leaves the cache
     * switched on and refusing every entry over 128 bytes, and a typo parsed as
     * 0, which switches it off. Either way reads got slow and nothing said why. */
    {
        const char *ab = getenv("INVFS_ARC_BYTES");
        size_t budget = 256u << 20;      /* 256 MB */
        if (ab) {
            char *endp = NULL;
            unsigned long long want = strtoull(ab, &endp, 10);
            unsigned long long mult = 1;
            int ok = (endp != ab);
            if (ok) {
                while (*endp == ' ' || *endp == '\t') endp++;
                switch (*endp) {
                    case 'k': case 'K': mult = 1024ull; endp++; break;
                    case 'm': case 'M': mult = 1024ull * 1024; endp++; break;
                    case 'g': case 'G': mult = 1024ull * 1024 * 1024; endp++; break;
                    default: break;
                }
                if (*endp == 'b' || *endp == 'B') endp++;
                while (*endp == ' ' || *endp == '\t') endp++;
                if (*endp != '\0') ok = 0;
                if (want > (unsigned long long)SIZE_MAX / mult) ok = 0;
            }
            if (ok) {
                budget = (size_t)(want * mult);
            } else {
                fprintf(stderr, "[vol] INVFS_ARC_BYTES=\"%s\" is not a size; "
                                "using the default %llu bytes\n",
                        ab, (unsigned long long)budget);
            }
        }
        v->arc = arc_create(budget);     /* NULL == disabled, callers cope */
        v->arc_budget = (uint64_t)budget;
        /* WP640-debug-gate: a bare getenv() check treats a set-but-empty
         * INVFS_DEBUG as ON (getenv returns ""), and these two printfs
         * go to STDOUT -- so every data-on-stdout tool (invf-cat et al)
         * silently prefixed its payload with log lines whenever the
         * variable merely existed in the environment. Gate on a '1' like
         * the rest of the tree (vol_sweep.c size guard et al). */
        if (getenv("INVFS_DEBUG") && getenv("INVFS_DEBUG")[0] == '1')
            printf("[vol_open] content cache: %s (%llu bytes)\n",
                   v->arc ? "on" : "off", (unsigned long long)budget);
    }

    /* WP16b codec profile: INVFS_PROFILE = fast|balanced|dense|archive,
     * default balanced. v1 effects: the generic sweep's ZSTD level, and the
     * effective name is published back to the environment so every pack
     * subprocess inherits it (the tools hold one volume per process, so the
     * env IS the volume's context; setenv around each pack exec would be
     * equivalent -- the sweep is single-threaded). An unknown value keeps
     * the default with a complaint (the INVFS_ARC_BYTES convention). */
    {
        const char *pf = getenv("INVFS_PROFILE");
        int p = INVFS_PROFILE_BALANCED;
        if (pf && *pf) {
            int w = invfs_profile_parse(pf);
            if (w < 0)
                fprintf(stderr, "[vol] INVFS_PROFILE=\"%s\" is not a profile; "
                                "using balanced\n", pf);
            else
                p = w;
        }
        v->profile = (uint8_t)p;
        /* Store RAW segments verbatim: no codec call at all. This is the
         * turbo profile's write behaviour WITHOUT its other side effects
         * (turbo also reroutes the generic floor's codec and the pack lanes),
         * and unlike the profile it is scoped to the RAW write path.
         *
         * Parsed HERE and not with raw_mirror: that one lives inside the
         * two-device open path, so a flag parsed next to it silently did
         * nothing on a single-device volume (found by writing zeros to a
         * one-device volume and still getting algo=lz4 back).
         * Default off: a volume that compresses nothing is a choice. */
        {
            const char *nc_env = getenv("INVFS_RAW_NO_COMPRESS");
            v->st.raw_nocompress =
                (nc_env && (nc_env[0] == '1' || strcmp(nc_env, "true") == 0));
        }
#ifdef _WIN32
        {
            /* _putenv does not copy its argument: the string must outlive
             * the volume (static storage). */
            static char pfbuf[64];
            snprintf(pfbuf, sizeof pfbuf, "INVFS_PROFILE=%s",
                     invfs_profile_name(p));
            _putenv(pfbuf);
        }
#else
        setenv("INVFS_PROFILE", invfs_profile_name(p), 1);
#endif
        if (getenv("INVFS_DEBUG") && getenv("INVFS_DEBUG")[0] == '1') {
            int ga = invfs_profile_generic_algo(p);
            if (ga == INVFS_ALGO_ZSTD)
                printf("[vol_open] profile: %s (generic zstd level %d)\n",
                       invfs_profile_name(p), invfs_profile_zstd_level(p));
            else
                printf("[vol_open] profile: %s (generic %s)\n",
                       invfs_profile_name(p),
                       ga == INVFS_ALGO_LZ4 ? "lz4" : "verbatim");
        }
    }

    /* INVFS_HEAT_INIT was removed 2026-11-28: it parsed into v->heat_init and
     * nothing ever read that field. Seeding read-heat on create needs the INO2
     * ext blob, which the v1 inode row does not have -- the same reason
     * heat_ext_merge() had no callers. A knob that silently does nothing is
     * worse than no knob: tools/test-heat.sh's leg 2 was written around it and
     * then had to skip. */
    /* WP22c test hook: see sync_fail_at (volume_internal.h). Parsed once
     * here like the other env knobs; fires once per process. */
    {
        const char *sf = getenv("INVFS_SYNC_FAIL_AT");
        if (sf && *sf) {
            char *endp = NULL;
            unsigned long long n = strtoull(sf, &endp, 10);
            if (endp != sf && *endp == '\0' && n > 0)
                v->sync_fail_at = n;
        }
    }
    /* Same shape, for the durability point: see flush_fail_at. */
    {
        const char *ff = getenv("INVFS_FLUSH_FAIL_AT");
        if (ff && *ff) {
            char *endp = NULL;
            unsigned long long n = strtoull(ff, &endp, 10);
            if (endp != ff && *endp == '\0' && n > 0)
                v->flush_fail_at = n;
        }
    }
    /* WP20b: a live descriptor means a seal config exists -- start the
     * dirty bitmap (all-ones: the first reseal of a session is a full
     * pass, what happened while unmounted is unknowable). */
    if (v->rd_present && (v->rd.l1_algo || v->rd.l2_algo))
        seal_dirty_reset(v);
    /* WP27: build the pba reference map at open: the map must count the
     * live set EXACTLY for the retire/dedupe free gates, and building it
     * from the records the open scan just CRC-validated is free I/O.
     * Building it lazily (the first retire) would lose records superseded
     * between open and that first use, and a retire's -1 on a
     * never-counted record would drive a live sharer's count to zero. */
    {
        const char *lr_env = getenv("INVFS_LAZY_RECLAIM");
        if (lr_env) {
            v->lazy_reclaim = (strcmp(lr_env, "0") != 0 && strcmp(lr_env, "false") != 0);
        } else {
            v->lazy_reclaim = 1; /* default: lazy_reclaim=1 (instant mount) */
        }
    }
    if (!v->lazy_reclaim) {
        pba_ref_ensure(v);
    } else {
        const char *wu_env = getenv("INVFS_PBA_WARMUP");
        if (!wu_env || (strcmp(wu_env, "0") != 0 && strcmp(wu_env, "false") != 0)) {
            vol_pba_warmup_start(v);
        }
    }
    t_after_pba = vol_now_sec();
    *err = 0;
    /* Unclean shutdown. Reading always works -- that is how you find out
     * what survived. For WRITES the old behavior was a hard latch: every
     * mount after an unclean stop stayed read-only until a manual
     * `invf-fsck -f`, which made any ungraceful kill (openrc shutdown
     * storms, OOM, host crash) boot-blocking for root-FS duty.
     * Auto-recovery instead: if the full-record scan just completed with
     * ZERO anomalies (every CRC verified, no torn tail), replay already
     * rebuilt the exact on-disk truth and nothing was lost -- clear DIRTY
     * and continue read-write. Any real damage keeps the conservative
     * manual-fsck path. INVFS_AUTO_RECOVER=0 opts out. */
    if (v->sb.state != INVFS_STATE_CLEAN) {
        const char *ar = getenv("INVFS_AUTO_RECOVER");
        int ro_flag = (v->sb.vol_flags & VOLF_READONLY) != 0;
        if (v->st.degraded) {
            fprintf(stderr, "vol_open: %s: DEGRADED read-only mount "
                    "(device 0 absent); the recorded state 0x%02X is "
                    "left untouched until reattach\n",
                    real, (unsigned)v->sb.state);
            v->needs_recovery = 1;
        } else if (!ro_flag && v->scan_anomalies == 0 &&
            (!ar || strcmp(ar, "0") != 0)) {
            v->sb.state = INVFS_STATE_CLEAN;
            if (vol_write_sb(v) == 0)
                fprintf(stderr, "vol_open: %s not closed cleanly but scan is "
                                "anomaly-free; recovered to CLEAN (rw)\n",
                        real);
            else
                v->needs_recovery = 1;
        } else {
            fprintf(stderr,
                    "vol_open: %s was not closed cleanly (state=0x%02X%s); "
                    "read-only until recovery. Run `invf-fsck -f %s`.\n",
                    real, (unsigned)v->sb.state,
                    v->scan_anomalies ? ", damaged records" : "",
                    path);
            v->needs_recovery = 1;
        }
    }
    if (v->st.degraded)
        v->needs_recovery = 1;   /* a degraded mount is always read-only */
    vol_load_volume_packs(v);
    t_after_cpacks = vol_now_sec();
    {
        const char *pt_env = getenv("INVFS_PERF_TRACE");
        if (pt_env && *pt_env && strcmp(pt_env, "0") != 0 && strcmp(pt_env, "false") != 0) {
            fprintf(stderr, "[perf-trace] vol_open(%s): total=%.3fs (sb=%.3fs, mbuf=%.3fs, delta=%.3fs, pba_ref=%.3fs, cpacks=%.3fs)\n",
                    real, t_after_cpacks - t_open_start,
                    t_after_sb - t_open_start,
                    t_after_mbuf - t_after_sb,
                    t_after_delta - t_after_mbuf,
                    t_after_pba - t_after_delta,
                    t_after_cpacks - t_after_pba);
        }
    }
    return v;
fail:
    vol_delta_close(v);   /* WP-M10: free any replay index (no-op if none) */
    io_close(&v->io);
    pthread_rwlock_destroy(&v->meta_lock);
    if (v->bitmap) free(v->bitmap);
    free(v->bm_dirty);
    free(v->meta_mapper);
    free(v->meta_type_bitmap);
    /* WP126: the orphan collector's candidate set. Rebuilt from nothing on
     * the next open, so there is nothing to persist -- but it is one bit
     * per block plus an array, and a process that opens volumes in a loop
     * (the unit and e2e drivers) would grow it without this. */
    free(v->orph.pba);
    free(v->orph.inlist);
    free(v->fold_side_addrs);
    free(v->heat_tab);
    heat_locks_destroy(v);   /* WP-heat-table-concurrent-safe */
    cpack_locks_destroy(v);  /* WP-cpack-map-copy-out */
    pthread_mutex_destroy(&v->rc_mu);
    pthread_mutex_destroy(&v->rt_root_mu);
    pthread_mutex_destroy(&v->bitmap_mu);
    pthread_mutex_destroy(&v->bm_flush_mu);
    pthread_mutex_destroy(&v->orph_mu);
    pthread_mutex_destroy(&v->fold_side_mu);
    pthread_mutex_destroy(&v->pba_warmup_mu);
    pthread_cond_destroy(&v->pba_warmup_cv);
    free(v->pba_ref);
    free(v->tier);
    free(v->rawm);
    free(v->st.path2);
    free(v->path);
    free(v);
    return NULL;
}


invfs_volume *vol_open(const char *path, int *err)
{
    /* PERF: installs the SIGUSR1 dumper and enables exit dumps when
     * INVFS_PERF_DUMP is set. vol_open is the one place every tool passes
     * through -- the tools hold one volume per process -- so it is enough to
     * cover invf-import, invf-fuse, invf-sweep and the rest without touching
     * each main(). Compiled to nothing unless -DPERF_PROFILING. */
    INVFS_PERF_ENABLE_WHEN_REQUESTED();
    return vol_open_inner(path, err);
}


void vol_close(invfs_volume *v)
{
    if (v) {
        /* How much of the promotion actually paid off: reads served from a
         * dev0 acceleration copy. Printed on request because the number a
         * workload produces lives in the workload's own processes, not in
         * the sweep that copied the blocks (INVFS_TIER_STATS=1). */
        if (v->tier_read_hits && getenv("INVFS_TIER_STATS"))
            fprintf(stderr, "[tier] reads served from dev0 copies: %llu\n",
                    (unsigned long long)v->tier_read_hits);
        /* Stop the worker HERE, but destroy its mutexes and the root-cache mutex
         * at the END of this function. Close work below still reads the volume:
         * vol_retire_drain_all -> dl_retire_free_list -> pba_ref_ensure ->
         * vol_walk_strict -> base_root takes rt_root_mu, so destroying it here
         * made every close that drains a retire list lock a destroyed mutex.
         * ThreadSanitizer named it exactly (2026-11-25, 89 reports in
         * test-sweep-lane-retire: "use of an invalid mutex ... pthread_mutex_lock
         * <- base_root <- ... <- vol_close"): it was my ordering, not a race. */
        vol_pba_warmup_stop(v);
    }
    /* Reserve/bootstrap: evict this volume's pack section first (no
     * volume state involved; later teardown must not see stale
     * entries, and no new lookup may resolve through them). */
    invfs_codec_unload_volume(v);
    /* A clean shutdown loses nothing under ANY commit policy: the volume is
     * about to stop being written, so this is where an owed sync is always
     * paid. Only an unclean power loss is affected by the policy. */
    if (v && v->io_open[0]) blkio_force_flush(&v->io);
    if (v && v->ndev == 2 && v->io_open[1]) blkio_force_flush(&v->io2);

    if (!v) return;
    /* WP135: the anti-forgetting half of the walk receipt. A caller that
     * drops a walk's status -- including with an explicit (void) cast,
     * which is what silenced warn_unused_result at all five of the sites
     * this WP is about -- leaves a short walk latched on the volume. Close
     * is the one point in every tool's life that the caller does not
     * control, so it is where the question gets asked out loud. Without it
     * "please check the status" is a comment, and the failure mode of a
     * comment is that it is not read. */
    {
        size_t unclaimed = vol_walk_reap(v);
        if (unclaimed)
            fprintf(stderr, "vol_close: %zu  walk%s on this volume stopped "
                    "early and %s never accounted for the result. Anything "
                    "that acted on the output of those walks acted on a "
                    "partial listing.\n",
                    unclaimed, unclaimed == 1 ? "" : "s",
                    unclaimed == 1 ? "its caller" : "their callers");
    }
    /* WP27: read heat accrues per session in RAM and persists at the
     * sweep's decay pass (or an explicit vol_heat_persist) -- never here:
     * a close that appended record rewrites per read file would churn the
     * inode area on every read-only mount, and under a live checkpoint
     * (compaction barred) the churn can fill the area outright. */
    /* Close is the only place that can honestly write CLEAN, and it can only
       do so after the maps are down. There was no flush here at all: every
       tool that mutated the volume had to remember to call vol_flush itself,
       and forgetting cost the whole run silently. Only a session that
       actually dirtied the volume writes anything, so invf-ls and invf-cat
       stay read-only.
       WP24-lite: a time-travel handle skips the whole block -- it never
       dirtied the device (vol_mark_dirty refuses), so there is nothing to
       flush and the CLEAN mark is not this view's to write. */
    if (__atomic_load_n(&v->dirty, __ATOMIC_ACQUIRE)) {
        /* Compact the delta before the final barrier.
         *
         * The fold triggers (64 MiB of payload / 262144 records / oldest
         * record older than an hour) live in vol_fold_request, and until now
         * they were consulted ONLY inside a sweep pass. Sweeping is off by
         * default (INVFS_SWEEP_INTERVAL unset == -1), so a volume nobody
         * swept never folded: the delta grew without bound, every mount
         * replayed all of it, and the space held by superseded records came
         * back only if someone ran invf-sweep or invf-fsck by hand. Closing
         * is the cheapest moment to fix that -- nobody is waiting, and the
         * barrier below covers the pages the fold wrote. */
        if (vol_delta_count(v) > 0 && vol_fold_request(v) < 0)
            fprintf(stderr, "vol_close: delta fold failed; the delta stays "
                    "uncompacted for the next mount to replay\n");

        /* WP80/A:  sets needs_recovery unconditionally at open (the M5
         * backstop), so it cannot distinguish a real this-session io error
         * there -- io_latched can. A latched volume must never write CLEAN:
         * its in-RAM state may sit past bytes that never reached the device. */
        int latched = v->io_latched ||
                      (v->needs_recovery && !(v->sb.vol_flags & VOLF_META));
        if (latched) {
            /* WP22c: an io error latched this session. Do NOT run the
             * usual final flush: the in-RAM journal/bitmap may reflect
             * mutations whose records never reached the device (the
             * re-anchored tail), and persisting them over the
             * last-barriered state would invent exactly the F2 mismatch
             * (a live record whose map is gone). Leave the device at the
             * last successful barrier; the next mount recovers. */
            fprintf(stderr, "vol_close: an io error was latched this "
                    "session; the final flush is skipped and the volume "
                    "stays dirty for recovery at the next mount\n");
        } else if (vol_flush(v) == 0) {
            /* WP80/B: the CLEAN superblock describes the state vol_flush
             * just persisted, so it must never be written before that state
             * is durable. Barrier BEFORE the CLEAN write -- not after, and
             * not opt-in. A buffered image file needs it for power-loss
             * safety; a device-backed mount needs it to order the device
             * cache. The documented opt-out (INVFS_CLOSE_NOBARRIER=1) is
             * for buffered image files on hosts where the barrier cost is
             * unacceptable; the flush ordering above still makes process
             * death survivable either way. */
            const char *nb = getenv("INVFS_CLOSE_NOBARRIER");
            if ((!nb || strcmp(nb, "0") == 0) &&
                vmux_barrier(v, "close") < 0) {
                vol_io_error_latch(v, "close barrier");
                fprintf(stderr, "vol_close: barrier before CLEAN failed; "
                        "volume stays dirty and will be recovered at the "
                        "next mount\n");
            } else {
                /* WP607: everything staged is durable now: drain pending
                 * retire entries (their rows just fenced) and persist the
                 * freed bitmap before CLEAN, so offline tools converge to
                 * identical counts and df is exact at close. */
                if (!v->lazy_reclaim || !v->skip_close_rebuild || vol_pba_is_ready(v))
                    vol_retire_drain_all(v);
                if (vol_bitmap_flush(v) != 0)
                    fprintf(stderr, "vol_close: bitmap flush after retire "
                                    "drain failed; freed blocks stay marked "
                                    "allocated until the next sweep\n");
                v->sb.state = INVFS_STATE_CLEAN;
                if (vol_write_sb(v) != 0)
                    fprintf(stderr, "vol_close: could not mark volume clean; "
                                    "next mount will recover\n");
                else
                    vol_punch_holes(v);   /* bitmap durable: give the space
                                           * back to the host file */
            }
        } else {
            fprintf(stderr, "vol_close: final flush failed; volume stays "
                            "dirty and will be recovered at next mount\n");
        }
    }
    /* WP-M10: drop the in-memory delta index (the log itself is already
     * durable; no flush is needed). No-op for a v2 handle. */
    vol_delta_close(v);
    io_close(&v->io);
    pthread_rwlock_destroy(&v->meta_lock);
    /* WP-M21: idx_clear retired (in-memory name index gone). */
    arc_destroy(v->arc);
    cpack_map_cache_reset(v);
    {
        int i;
        for (i = 0; i < 2; i++) { free(v->rcache[i].blob); v->rcache[i].blob = NULL; }
        pthread_mutex_destroy(&v->rc_mu);
    }
    free(v->heat_tab);
    free(v->pba_ref);
    free(v->seal_dirty);
    free(v->spn_bitmap);        /* WP96: the save point's in-memory mark set */
    free(v->tz);
    free(v->bz);
    free(v->bitmap);
    free(v->bm_dirty);
    free(v->meta_mapper);
    free(v->fold_side_addrs);
    /* Now nothing can reach base_root or the warmup state again. */
    pthread_mutex_destroy(&v->rt_root_mu);
    pthread_mutex_destroy(&v->bitmap_mu);
    pthread_mutex_destroy(&v->bm_flush_mu);
    pthread_mutex_destroy(&v->orph_mu);
    pthread_mutex_destroy(&v->fold_side_mu);
    pthread_mutex_destroy(&v->pba_warmup_mu);
    pthread_cond_destroy(&v->pba_warmup_cv);
    heat_locks_destroy(v);   /* WP-heat-table-concurrent-safe */
    cpack_locks_destroy(v);  /* WP-cpack-map-copy-out (after the map reset) */
    free(v->tier);
    free(v->rawm);
    free(v->st.path2);
    free(v->path);
    free(v);
}


void vol_arc_stats(invfs_volume *v, invfs_arc_stats *out)
{
    arc_stats(v ? v->arc : NULL, out);
}


/* ---- WP10: memory policy (sweep-time admission only) ---- */

#define INVFS_DEC_MEM_DEFAULT (512ull << 20)   /* 512 MiB (WP10 §6) */


/* Recreate the content cache with a new budget (the arc has no resize).
 * 0 keeps the current one, so INVFS_ARC_BYTES at vol_open stays the
 * fallback when no explicit budget was set. */
void vol_set_arc_budget(invfs_volume *v, uint64_t bytes)
{
    if (!v || bytes == 0) return;
    arc_destroy(v->arc);
    v->arc = arc_create((size_t)bytes);   /* NULL == disabled, callers cope */
    v->arc_budget = bytes;
}

/* Switch the content cache off. Separate from the setter because that one
 * reads 0 as "no explicit budget, keep what vol_open decided" -- which is
 * right for its caller, since the mount option is parsed before the volume
 * is opened and an absent -o must not turn the cache off. But a user who
 * TYPEWRITES arc_limit=0 means off, and used to get a silent no-op while
 * INVFS_ARC_BYTES=0 disabled the cache: the same value meant two things
 * depending on how it arrived. */
void vol_disable_arc(invfs_volume *v)
{
    if (!v) return;
    arc_destroy(v->arc);
    v->arc = NULL;                        /* callers cope with NULL */
    v->arc_budget = 0;
}


void vol_set_dec_mem_limit(invfs_volume *v, uint64_t bytes)
{
    if (v) v->dec_mem_limit = bytes;      /* 0 = default */
}


uint64_t vol_get_dec_mem_limit(invfs_volume *v)
{
    return (v && v->dec_mem_limit) ? v->dec_mem_limit : INVFS_DEC_MEM_DEFAULT;
}


unsigned vol_get_profile(const invfs_volume *v)
{
    return v ? v->profile : INVFS_PROFILE_BALANCED;
}

/* Persist the superblock. The checksum covers bytes 0..0x7B, and `state`
   lives at 0x18 -- inside that range -- so it has to be recomputed here.
   It was not, which was harmless only for as long as nothing inside the
   checksummed range ever changed: the ENOSPC policy fields and the READONLY
   flag sit at 0x80 and beyond deliberately. The moment `state` starts moving
   (which is the whole point of crash detection) a stale checksum turns the
   volume unopenable -- vol_open rejects it with err -5. */
int vol_write_sb(invfs_volume *v)
{
    INVFS_PERF_ADD(PERF_SB_WRITES, 1);
    v->sb.checksum = invfs_crc32c(&v->sb, offsetof(invfs_superblock, checksum));
    if (io_pwrite(&v->io, 0, &v->sb, sizeof(v->sb)) != 0)
        return -1;
    return 0;
}



int vol_flush(invfs_volume *v)
{
    /* PERF: the hypothesis this build exists to test is that the FUSE close
     * path (invf_release -> vol_flush) pays a full metadata flush plus a DEVT
     * descriptor rewrite per file. If that is true, vol_flush and DEVT_WRITES
     * will scale with the file count; if it is false, they will be flat. */
    INVFS_PERF_ADD(PERF_VOL_FLUSH_CALLS, 1);
    /* Test hook, same shape as sync_fail_at (volume_internal.h): the Nth
     * flush of this process reports -1 without touching the image. It is
     * here, at the top of the function, so it fires for every caller --
     * the durability point at the end of a sweep, the seal tail, the
     * in-FUSE worker's close -- and not only on the  branch below. */
    if (v->flush_fail_at && --v->flush_fail_at == 0) {
        vol_io_error_latch(v, "flush (INVFS_FLUSH_FAIL_AT)");
        CD("FENCE flush REFUSED (injected)");
        return -1;
    }
    /* WP24-lite: a time-travel handle never persists. Every mutation was
     * already refused at vol_mark_dirty, so nothing is pending and the
     * flush contract is vacuously satisfied -- and the superblock write
     * below would otherwise land on the PRESENT volume's block 0. */
    /* WP25: a degraded mount (dev0 absent) has nothing pending --
     * vol_mark_dirty refused every mutation -- so a flush attempt would
     * only trip the mirror's read-only refusal. */
    if (v->st.degraded) return 0;
    /* WP75: the volume keeps its block bitmap dirty in RAM between
     * publishes -- publish (via vol_bitmap_flush) is the only other
     * writer. A flush must persist it too, or the sweep's post-publish
     * dedupe frees (and any allocation after the last publish) are dropped
     * at close and a reopen can re-hand those blocks.
     * Structure-before-reference: make the bitmap durable before
     * returning, mirroring publish. */
    if (vol_bitmap_flush(v) != 0) {
        vol_io_error_latch(v, " bitmap flush");
        CD("FENCE bitmap flush REFUSED");
        return -1;
    }
    /* WP607: heal retained spans before this barrier flushes them raw
     * (close-flush after a doom, with no intervening drain, committed
     * failed mutations durably -- the leg5 r17 remount-ghost). */
    vol_delta_heal(v);
    if (vmux_barrier(v, " bitmap") < 0) {
        CD("FENCE barrier REFUSED -> doom");
        /* WP605/WP606: a refused flush barrier leaves staged delta bytes
         * (which this barrier would have covered) of unknown fate: doom
         * the staged set (failed mutations stay dead) and heal at the
         * next delta fence (pads for the doomed, rewrite for the live).
         * Runs even when nothing is staged (harmless: doom of an empty
         * set only sets the flag). */
        vol_delta_doom(v);
        return -1;
    }
    CD("FENCE ok");
    /* WP98: the WP25 tier/RAW-mirror indexes need no journal to be
     * durable. The ordering rule is the copies' blocks BEFORE the owner
     * record that names them, and the owner blob is published after the
     * barrier above, so the blocks it names are already durable -- and
     * publish_blob_inode CRC-frames the index bytes, so a torn flush
     * leaves the previous index, never a half one. */
    if (v->ndev == 2 && !v->st.degraded &&
        (v->rawm_dirty || v->tier_dirty)) {
        if (wp25_owner_sync(v) != 0) {
            vol_io_error_latch(v, "mirror/tier owner sync");
            return -1;
        }
    }
    /* WP99: the two-device commit tail runs AFTER the barrier above,
     * which is what makes the ordering right: the published root (RT30,
     * inside block 0) is durable on both devices BEFORE the sync_seq
     * bump certifies it. */
    if (vol_commit_mirror(v) != 0)
        return -1;
    return 0;
}


/* fsync/fdatasync entry point (WP4ab): everything vol_flush persists
 * (the dirty bitmap range) becomes durable against power loss, not just
 * process death. vol_write_commit
 * has already pushed the data blocks themselves with io_write, so one
 * barrier at the end covers the whole pending state.
 *
 * WP22c/F1: the barrier is also the only place a buffered backing store
 * reports a write error (a pwrite lands in the page cache and returns
 * success; the dm-flakey error window kills the dirty pages in writeback
 * and surfaces EIO here). A failed barrier therefore means the append
 * cursors may already sit past bytes that will never reach the device:
 * latch the volume and re-anchor the tail (vol_io_error_latch). Only a
 * successful barrier moves inode_area_durable. */
int vol_sync(invfs_volume *v)
{
    INVFS_PERF_ADD(PERF_VOL_SYNC_CALLS, 1);
    if (!v) return -1;
    /* WP24-lite: nothing of this handle's can be in flight (mutations are
     * refused), so the durability contract is already met without touching
     * the device. */
    /* WP80/A:  is the default full format now, not the empty/read-only
     * skeleton the WP-M1 comment described. Its pending state is the dirty
     * block bitmap, which vol_flush persists (WP75); staged delta records
     * are fenced by the drain below (WP602 group commit: appends stage
     * behind one barrier instead of fencing every record) and the data
     * segments they name are written before them, so a vol_flush + drain +
     * one barrier covers the whole fsync contract exactly as the v2 path
     * does. Returning early here silently made FUSE .fsync a no-op. */
    if (vol_flush(v) != 0) return -1;   /* flush latches its own failures */
#ifndef _WIN32
    /* WP22c test hook (tools/test-flushfail.sh): the Nth vol_sync of the
     * process simulates the error window -- the un-barriered inode-area
     * tail dies in "writeback" (zeroed on the image) and the barrier
     * reports EIO. WP80: the hook now runs on  too (the early return
     * above used to hide it).  has no v2 inode area, so the zeroing is a
     * no-op there -- but the latch, the refused later mutations and the
     * no-CLEAN close are exercised on , which is the failure path that
     * matters now. */
    if (v->sync_fail_at && --v->sync_fail_at == 0) {
        if (v->inode_area_pos > v->inode_area_durable) {
            static const uint8_t z[INVFS_BLOCK_SIZE];
            uint64_t p = v->inode_area_durable;
            while (p < v->inode_area_pos) {
                size_t n = (size_t)(v->inode_area_pos - p);
                if (n > sizeof z) n = sizeof z;
                if (io_seek(&v->io, p) != 0 || io_write(&v->io, z, n) != 0)
                    break;   /* the device is erroring anyway: latch below */
                p += n;
            }
        }
        vol_io_error_latch(v, "sync (INVFS_SYNC_FAIL_AT)");
        return -1;
    }
#endif
    /* WP602: fence the staged delta group before acknowledging the sync.
     * The flush above usually already covered it (its " bitmap" barrier
     * fenced the whole handle, so the drain's barrier is skipped by the
     * blkio watermark at zero extra fsyncs); the drain is what makes the
     * ack exact -- vol_sync returning 0 means every staged record durable,
     * not merely written. A refused drain latches like a refused barrier. */
    if (vol_delta_drain(v) != 0) {
        /* The drain doomed the staged set inline; the flag is set there. */
        vol_io_error_latch(v, "sync");
        return -1;
    }
    if (vmux_barrier(v, "sync") < 0) {
        vol_delta_doom(v);   /* WP606: failed mutations stay dead */
        vol_io_error_latch(v, "sync");
        return -1;
    }
    v->inode_area_durable = v->inode_area_pos;
    return 0;
}


/* allocate n consecutive free blocks in a zone; returns start block or 0.
 * type: INVFS_ALLOC_DATA (0) = data blocks, INVFS_ALLOC_META (1) = metadata blocks.
 * WP30: metadata allocations are tracked separately in meta_type_bitmap. */
#ifdef INVFS_CORRUPT_DEBUG
/* Defined next to vol_free_run, used by alloc_raw_or_shadow below: how many
 * live recipes name this pba right now (-1 = the map cannot answer). */
static int pba_ref_owners_dbg(invfs_volume *v, uint64_t pba);
#endif

static uint64_t alloc_blocks_locked(invfs_volume *v, uint64_t zone_start,
                                    uint64_t zone_len, uint64_t n,
                                    int use_reserve, int type)
{
    uint64_t zone_end = zone_start + zone_len;
    uint64_t i, count = 0, start = 0;
    /* Cursor and free count belong to the zone being scanned, not to the
     * volume: with one shared cursor every spill into SHADOW rewound the
     * next RAW attempt to the zone head, so a full RAW zone was rescanned
     * end to end for every 64 KB segment. */
    uint64_t *cursor, *zone_free, *fail_run;

    if (zone_start == v->sb.shadow_zone_start) {
        cursor = &v->shadow_cursor; zone_free = &v->shadow_free;
        fail_run = &v->shadow_fail_run;
    } else if (v->ndev == 2 && v->arena_blocks &&
               zone_start == v->arena_start) {
        /* WP25: the dev0 tier arena (redundant acceleration copies only) */
        cursor = &v->arena_cursor;  zone_free = &v->arena_free;
        fail_run = &v->arena_fail_run;
    } else {
        cursor = &v->raw_cursor;    zone_free = &v->raw_free;
        fail_run = &v->raw_fail_run;
    }

    if (v->sb.vol_flags & VOLF_READONLY)
        return 0;

    /* Skip the scan when this zone cannot satisfy n. Either it has too few
     * free blocks outright, or a previous scan proved no run this long
     * exists. This is what turns a hopeless RAW retry from 786k bitmap
     * probes into one compare -- per 64 KB segment, so ~100M probes per
     * 8 MB file before this check existed. */
    if (*zone_free < n)
        return 0;
    if (*fail_run && n >= *fail_run)
        return 0;

    /* ENOSPC policy: ordinary writes must leave the reserve + hard-min
     * untouched; sweep/transcodes (use_reserve) may drain the reserve but
     * never the hard-min floor. Hitting the floor flips the volume to
     * READONLY so applications get a clean ENOSPC/EROFS instead of data
     * loss (fsck can then reclaim orphaned blocks). H5: VOLF_RO_SPACE
     * marks it as the SPACE latch (not an operator hold) so
     * vol_readonly_unlatch may release it when space comes back. */
    {
        uint64_t guard = (use_reserve ? 0 : v->sb.reserved_blocks)
                         + v->sb.hard_min_blocks;
        if (v->free_blocks <= guard) {
            if (v->free_blocks <= v->sb.hard_min_blocks &&
                !(v->sb.vol_flags & VOLF_READONLY)) {
                v->sb.vol_flags |= VOLF_READONLY | VOLF_RO_SPACE;
                fprintf(stderr, "[alloc] READONLY: free=%llu hard_min=%u\n",
                        (unsigned long long)v->free_blocks,
                        (unsigned)v->sb.hard_min_blocks);
            }
            return 0;  /* ENOSPC */
        }
    }

    /* WP30 Phase 4: data allocations must respect metadata reservation */
    if (type == INVFS_ALLOC_DATA && v->sb.meta_reserved_pct > 0) {
        uint64_t meta_reserve =
            (v->sb.total_blocks * v->sb.meta_reserved_pct) / 100;
        if (v->free_blocks - n < meta_reserve)
            return 0;  /* ENOSPC */
    }

    i = *cursor;
    if (i < zone_start || i >= zone_end)
        i = zone_start;

    /* A free can rewind the cursor into the middle of a free run. Start
     * far enough to include any run of n blocks crossing that cursor;
     * otherwise a complete circular scan can split and miss that run. */
    if (n > 1 && !bit_get(v->bitmap, i) && !anchor_block_protected(v, i)) {
        uint64_t back = 0;
        while (back < n - 1 && i > zone_start &&
               !bit_get(v->bitmap, i - 1) &&
               !anchor_block_protected(v, i - 1)) {
            i--;
            back++;
        }
    }

    for (count = 0; count < zone_len; count++) {
        if (i >= zone_end) { i = zone_start; start = 0; }
        /* The anchor is the last block of the device and therefore inside the
         * shadow zone's range, so the bitmap test alone would hand it out. See
         * anchor_block_protected for why the bitmap bit is not a sufficient
         * reservation. */
        if (!bit_get(v->bitmap, i) && !anchor_block_protected(v, i)) {
            if (start == 0) start = i;
            if (i - start + 1 == n) {
                uint64_t k;
                for (k = start; k <= i; k++) {
                    bit_set(v->bitmap, k);
                    /* WP30: track metadata allocations separately */
                    if (type == INVFS_ALLOC_META && v->meta_type_bitmap)
                        bit_set(v->meta_type_bitmap, k);
                }
                vol_bm_dirty(v, start);
                vol_bm_dirty(v, i);
                /* WP20b: fresh shadow content invalidates its stripes'
                 * parity (the block's old content was zero-as-absent) */
                if (zone_start == v->sb.shadow_zone_start)
                    seal_dirty_mark(v, start, n);
                *cursor = (i + 1 < zone_end) ? i + 1 : zone_start;
                v->free_blocks -= n;
                *zone_free -= n;
                /* WP30: track metadata free blocks separately */
                if (type == INVFS_ALLOC_META)
                    v->meta_free_blocks -= n;
                CD("ALLOC pba=%llu n=%llu type=%d", (unsigned long long)start,
                   (unsigned long long)n, type);
                return start;
            }
        } else {
            start = 0;
        }
        i++;
    }
    /* Scanned the whole zone without a run of n: the space is there but too
     * fragmented. Record the smallest run size known to fail so later, larger
     * requests skip the scan. Any free() in this zone clears the hint. */
    if (*fail_run == 0 || n < *fail_run)
        *fail_run = n;
    return 0;  /* ENOSPC */
}

uint64_t alloc_blocks(invfs_volume *v, uint64_t zone_start, uint64_t zone_len,
                      uint64_t n, int use_reserve, int type)
{
    uint64_t pba;
    if (!v)
        return 0;
    pthread_mutex_lock(&v->bitmap_mu);
    pba = alloc_blocks_locked(v, zone_start, zone_len, n, use_reserve, type);
    pthread_mutex_unlock(&v->bitmap_mu);
    return pba;
}

/* WP-DZ: allocate `nblocks` for RAW-class content out of the shared free
 * pool. The zone fields of the superblock are ADVISORY POLICY, not hard
 * regions: the raw extent is the preferred home of raw-class content (and
 * its fair share), and once that share cannot satisfy the request the same
 * allocation simply continues into shadow-space blocks. Either way the
 * content class is RAW -- *zone_out is always INVFS_ZONE_RAW. Placement no
 * longer decides what a block IS, so there is no spill path and no
 * mixed-zone file: the sweep's RAW walk keys on the zone TAG, so every
 * raw-class segment stays sweepable wherever it landed (pre-WP-DZ the
 * spill tagged overflow segments BINARY, which made the sweep skip the
 * file forever). Raw-class blocks in the shadow extent are ordinary
 * occupants there: the seal's pba-range stripes cover them like any other
 * occupied shadow block. The reverse crossing does not exist --
 * shadow-class requests keep their canonical shadow-side placement (the
 * seal's stripes are defined over the shadow extent, and on two-device
 * volumes dev1 is the canonical side); only the RAW class is elastic.
 * The preference costs O(1) when RAW is full: alloc_blocks short-circuits
 * on the per-region free count / fail-run hint before touching the
 * bitmap. */
uint64_t alloc_raw_or_shadow(invfs_volume *v, uint64_t nblocks, int *zone_out)
{
    uint64_t pba = alloc_blocks(v, v->sb.raw_zone_start, v->sb.raw_zone_blocks,
                                nblocks, 0, INVFS_ALLOC_DATA);
    if (pba == 0)
        pba = alloc_blocks(v, v->sb.shadow_zone_start, v->sb.shadow_zone_blocks,
                           nblocks, 0, INVFS_ALLOC_DATA);
    if (zone_out) *zone_out = INVFS_ZONE_RAW;
#ifdef INVFS_CORRUPT_DEBUG
    /* WP-LEG5-ALLOC-OVER-LIVE: the invariant every corruption in this
     * class ends up violating is simply 'never hand out a block a live row
     * names'. Asking HERE, at the allocation, names the stage and the pba
     * instead of leaving a corpse for later forensics.
     *
     * A map that cannot answer is built first: this is a debug build, and
     * 'the map was not built' is the answer that made the retire gate free
     * live blocks in the first place.
     */
    if (pba) {
        int own = pba_ref_owners_dbg(v, pba);
        if (own < 0) {
            pba_ref_ensure(v);
            own = pba_ref_owners_dbg(v, pba);
        }
        if (own > 0)
            CD("ALLOC-OVER-LIVE pba=%llu n=%llu owners=%d\n",
               (unsigned long long)pba, (unsigned long long)nblocks, own);
    }
#endif
    return pba;
}

/* ==================== WP30: Dynamic Metadata Extents ==================== */

/* WP30: allocate a metadata extent from the free pool.
 * v0.3.0+: mapper table is pre-allocated at mkfs; just find a free slot.
 * size_class: 0=64KB, 1=128KB, 2=256KB... up to 15=2GB
 * Returns mapper entry index (0 on error). */
static uint64_t alloc_meta_extent_locked(invfs_volume *v, uint8_t size_class)
{
    uint64_t extent_size = 65536ULL << size_class;
    uint64_t nblocks = extent_size / INVFS_BLOCK_SIZE;
    uint64_t pba;

    if (!v->meta_mapper)
        return 0;  /* Mapper not loaded - should not happen after vol_open */

    /* Check meta reservation: ensure free_blocks won't drop below
     * (meta_reserved_pct of total) after this allocation */
    if (v->sb.meta_reserved_pct > 0) {
        uint64_t meta_reserve = (v->sb.total_blocks * v->sb.meta_reserved_pct) / 100;
        if (v->free_blocks - nblocks < meta_reserve)
            return 0;  /* Would violate meta reservation */
    }

    pba = alloc_blocks(v, v->sb.shadow_zone_start, v->sb.shadow_zone_blocks,
                       nblocks, 0, INVFS_ALLOC_META);
    if (pba == 0)
        return 0;

    /* Find a free mapper entry */
    if (v->meta_mapper_n >= INVFS_META_EXT_ENTRIES)
        return 0;

    uint64_t idx = 0;
    for (idx = 0; idx < INVFS_META_EXT_ENTRIES; idx++) {
        if (invfs_meta_ext_pba(v->meta_mapper[idx]) == 0)
            break;
    }
    if (idx >= INVFS_META_EXT_ENTRIES)
        return 0;

    v->meta_mapper[idx] = invfs_meta_ext_encode(pba, size_class);
    if (idx >= v->meta_mapper_n)
        v->meta_mapper_n = idx + 1;

    return idx + 1;  /* 1-based index for callers */
}

uint64_t alloc_meta_extent(invfs_volume *v, uint8_t size_class)
{
    uint64_t idx;
    if (!v)
        return 0;
    pthread_mutex_lock(&v->bitmap_mu);
    idx = alloc_meta_extent_locked(v, size_class);
    pthread_mutex_unlock(&v->bitmap_mu);
    return idx;
}

/* WP30: try to extend the active extent in-place if physically adjacent
 * run is free. Returns 1 if extended, 0 if not possible, -1 on error. */
static int extend_meta_extent_locked(invfs_volume *v, uint64_t extent_idx,
                                     uint8_t new_size_class)
{
    uint64_t old_entry, old_pba, old_size;
    uint8_t old_class;
    uint64_t old_blocks, new_blocks;
    uint64_t adj_pba, adj_blocks;

    if (extent_idx >= INVFS_META_EXT_ENTRIES || extent_idx >= v->meta_mapper_n)
        return 0;

    old_entry = v->meta_mapper[extent_idx];
    old_pba = invfs_meta_ext_pba(old_entry);
    old_class = invfs_meta_ext_class(old_entry);
    old_size = invfs_meta_ext_size(old_entry);
    old_blocks = old_size / INVFS_BLOCK_SIZE;

    if (new_size_class <= old_class)
        return 0;  /* Can only extend, not shrink */

    new_blocks = (65536ULL << new_size_class) / INVFS_BLOCK_SIZE;
    if (new_blocks <= old_blocks)
        return 0;

    adj_blocks = new_blocks - old_blocks;
    adj_pba = old_pba + old_blocks;

    /* A CLEAR BIT IS NOT PROOF OF FREEDOM. The ANC0 tail anchor sits INSIDE
     * the shadow zone's range (shadow_zone_start + shadow_zone_blocks ==
     * total_blocks), so it is a candidate block for any run that reaches the
     * tail -- and its bit can legitimately be clear: the bitmap is a derived
     * cache, and a rebuild from replay leaves the anchor free because no
     * delta record ever names it. That is the same clear bit that let
     * vol_punch_holes() zero the block before anchor_block_protected() became
     * the structural test (volume.c:2521 in alloc_blocks, volume.c:3890 in
     * vol_punch_holes). This is the third
     * allocator-shaped path and it did not have the guard, so a metadata
     * extent ending near the tail could be GROWN over the anchor, mark it
     * allocated as metadata, and have the next metadata record overwrite the
     * volume's only second copy of its two descriptors.
     *
     * So a protected block counts as NOT free in both loops. The guard is a
     * compare against volume geometry and takes a const volume: it cannot
     * fail, and it costs one compare per candidate block. */
    if (!bit_get(v->bitmap, adj_pba) && !anchor_block_protected(v, adj_pba)) {
        uint64_t k;
        int can_extend = 1;
        for (k = 1; k < adj_blocks; k++) {
            if (bit_get(v->bitmap, adj_pba + k) ||
                anchor_block_protected(v, adj_pba + k)) {
                can_extend = 0;
                break;
            }
        }
        if (can_extend) {
            for (k = 0; k < adj_blocks; k++) {
                bit_set(v->bitmap, adj_pba + k);
                if (v->meta_type_bitmap)
                    bit_set(v->meta_type_bitmap, adj_pba + k);
            }
            vol_bm_dirty(v, old_pba);
            vol_bm_dirty(v, adj_pba + adj_blocks - 1);
            v->free_blocks -= adj_blocks;
            v->meta_free_blocks -= adj_blocks;

            v->meta_mapper[extent_idx] = invfs_meta_ext_encode(old_pba, new_size_class);
            return 1;
        }
    }
    return 0;  /* Adjacent run not free */
}

int extend_meta_extent(invfs_volume *v, uint64_t extent_idx, uint8_t new_size_class)
{
    int rc;
    if (!v)
        return 0;
    pthread_mutex_lock(&v->bitmap_mu);
    rc = extend_meta_extent_locked(v, extent_idx, new_size_class);
    pthread_mutex_unlock(&v->bitmap_mu);
    return rc;
}


/* write raw-class data (RAW-preferred over the shared pool, WP-DZ);
 * returns first pba (0 on error) */
uint64_t vol_write_raw(invfs_volume *v, const uint8_t *data, size_t len)
{
    uint64_t nblocks = (len + INVFS_BLOCK_SIZE - 1) / INVFS_BLOCK_SIZE;
    uint64_t pba = alloc_raw_or_shadow(v, nblocks, NULL);
    if (pba == 0) return 0;
    if (io_seek(&v->io, pba * INVFS_BLOCK_SIZE) != 0 ||
        io_write(&v->io, data, (size_t)nblocks * INVFS_BLOCK_SIZE) != 0)
        return 0;
    /* WP25: raw-zone writes dual-write to the dev1 mirror (raw_mirror) */
    if (v->ndev == 2 && v->st.raw_mirror && !v->st.degraded &&
        pba >= v->sb.raw_zone_start &&
        pba < v->sb.raw_zone_start + v->sb.raw_zone_blocks) {
        if (wp25_rawm_write(v, pba, data, nblocks) != 0) {
            vol_io_error_latch(v, "raw mirror write (dev1)");
            return 0;
        }
    }
    return pba;
}




/* ---- WP22d: consistent-cut machinery ------------------------------------
 * WP27: file records carry their segments' pbas, so "the record is the
 * map": a live record can never name an unmapped segment any more. The
 * cut's per-version "broken" test degrades to an entry-pba sanity check
 * (rec_pba_miss); drop-torn DATA is content-level (segment CRC at read
 * time; fsck's INVFS_FSCK_CONTENT pass) exactly as it always was.
 */

/* Count a record's AST entries whose pba is invalid (0, or past the volume
 * end); the first few lost ranges are collected for the loud log
 * (miss_off/miss_len, up to *miss_n... in: capacity is 4, out: stored
 * count). An entry with length 0 never references data. */
uint64_t rec_pba_miss(const uint8_t *rec, uint32_t rec_len,
                      uint64_t total_blocks, uint64_t *miss_off,
                      uint64_t *miss_len, unsigned *miss_n)
{
    invfs_ast_hdr ah;
    size_t off;
    uint32_t i;
    uint64_t miss = 0;

    *miss_n = 0;
    if (rec_len < INVFS_REC_HDR_LEN + 1)
        return 1;   /* no room for a name byte */
    off = (size_t)(invfs_rec_cbody((const invfs_inode_rec *)rec) - rec);
    if (off + INVFS_AST_HDR_V1_LEN > rec_len ||
        invfs_ast_hdr_parse(rec + off, rec_len - off, &ah) != 0)
        return 1;   /* unparseable header: treat as broken */
    off += ah.hdr_len;
    for (i = 0; i < ah.num_blocks; i++) {
        invfs_ast_block_entry e;
        if (off + sizeof(e) > rec_len) { miss++; break; }
        memcpy(&e, rec + off, sizeof(e));
        off += sizeof(e);
        if (e.length == 0) continue;
        if (e.pba == 0 || e.pba >= total_blocks) {
            if (*miss_n < 4) {
                miss_off[*miss_n] = e.file_offset;
                miss_len[*miss_n] = e.length;
                (*miss_n)++;
            }
            miss++;
        }
    }
    return miss;
}
















/* read one block worth of raw bytes at pba */
int vol_read_block(invfs_volume *v, uint64_t pba, void *buf)
{
    if (io_seek(&v->io, pba * INVFS_BLOCK_SIZE) != 0 ||
        io_read(&v->io, buf, INVFS_BLOCK_SIZE) != 0) {
        /* WP25: a raw-zone block on an absent/failed dev0 is served by
         * its dev1 mirror block (mirror = 1:1 block copy) */
        uint64_t mpba = 0, mlen = 0;
        if (v->ndev == 2 &&
            pba >= v->sb.raw_zone_start &&
            pba < v->sb.raw_zone_start + v->sb.raw_zone_blocks &&
            wp25_rawm_lookup(v, pba, &mpba, &mlen) == 0 && mlen >= 1) {
            if (io_seek(&v->io, mpba * INVFS_BLOCK_SIZE) == 0 &&
                io_read(&v->io, buf, INVFS_BLOCK_SIZE) == 0)
                return 0;
        }
        return -1;
    }
    return 0;
}


/* Write one segment as whole blocks.
 *
 * phys_blocks is ceil(payload / block size) and alloc_blocks hands over that
 * many blocks exclusively, so the slack at the end of the last block belongs
 * to this segment and to nothing else. Writing only the payload left that
 * block partially covered, which forced the block layer to read it back first
 * to preserve bytes that were never anyone's data. On flash that read costs
 * about what the write costs: a full-tree copy issued 103418 reads against
 * 103466 writes, very nearly one wasted read per segment. Padding to the block
 * boundary makes the transfer aligned at both ends, so it needs no read at
 * all, and zeroing the slack beats leaving whatever the block held before.
 *
 * buf must have room for phys_blocks * INVFS_BLOCK_SIZE bytes.
 */
int write_segment_blocks(invfs_volume *v, uint64_t pba, uint8_t *buf,
                                size_t payload, uint64_t phys_blocks)
{
    size_t span = (size_t)phys_blocks * INVFS_BLOCK_SIZE;
    if (span > payload)
        memset(buf + payload, 0, span - payload);
    if (io_seek(&v->io, pba * INVFS_BLOCK_SIZE) != 0 ||
        io_write(&v->io, buf, span) != 0) {
        /* WP25 rule 3: with raw_mirror the segment's second copy lands on
         * dev1; a dev0 RAW write failure is logged and the mirror becomes
         * the surviving copy (reads fail over to it) -- NOT a full latch.
         * A dev1 (mirror) write failure latches. */
        if (v->ndev == 2 && v->st.raw_mirror && !v->st.degraded &&
            pba >= v->sb.raw_zone_start &&
            pba < v->sb.raw_zone_start + v->sb.raw_zone_blocks) {
            if (!v->st.rawio_logged) {
                v->st.rawio_logged = 1;
                fprintf(stderr, "vol: dev0 RAW write failed at pba %llu; "
                        "continuing on the dev1 mirror (raw_mirror=1)\n",
                        (unsigned long long)pba);
            }
            if (wp25_rawm_write(v, pba, buf, phys_blocks) != 0) {
                vol_io_error_latch(v, "raw mirror write (dev1)");
                return -1;
            }
            return 0;
        }
        return -1;
    }
    /* WP25: the RAW mirror -- every raw-zone segment is dual-written to
     * dev1 (SSD loss loses nothing). The mirror is an ordinary canonical
     * shadow allocation owned by "\x01rawm". */
    if (v->ndev == 2 && v->st.raw_mirror && !v->st.degraded &&
        pba >= v->sb.raw_zone_start &&
        pba < v->sb.raw_zone_start + v->sb.raw_zone_blocks) {
        if (wp25_rawm_write(v, pba, buf, phys_blocks) != 0) {
            vol_io_error_latch(v, "raw mirror write (dev1)");
            return -1;
        }
    }
    /* WP20b: overwriting occupied shadow blocks dirties their stripes */
    seal_dirty_mark(v, pba, phys_blocks);
    return 0;
}


/* ---- WP27: segment extents --------------------------------------------
 * The 32-byte AST entry carries the pba but no physical block count (the
 * wire format has no room); a framed segment's extent derives from its own
 * 8-byte header: [4B csize LE][4B crc32c] at pba, plen = ceil((csize+8)/
 * 4096). csize == 0 never names a written segment (an empty file has no
 * entries; blob creators refuse empty blobs), so it reads as "unknown". */
int seg_extent(invfs_volume *v, uint64_t pba, uint32_t *csize_out,
               uint64_t *plen_out)
{
    uint8_t hdr[8];
    uint32_t csize;
    uint64_t plen;
    if (!pba || pba >= v->sb.total_blocks) return -1;
    if (io_pread(&v->io, pba * (uint64_t)INVFS_BLOCK_SIZE, hdr, 8) != 0)
        return -1;
    memcpy(&csize, hdr, 4);
    if (!csize) return -1;
    plen = ((uint64_t)csize + 8 + INVFS_BLOCK_SIZE - 1) / INVFS_BLOCK_SIZE;
    if (plen > v->sb.total_blocks - pba) return -1;
    if (csize_out) *csize_out = csize;
    if (plen_out) *plen_out = plen;
    return 0;
}


/* The destructive-free gate: derive the extent AND prove the whole derived
 * run is still marked allocated in the in-memory bitmap (a segment's
 * blocks are one contiguous exclusively-owned run). A torn header almost
 * certainly fails one of the two checks; the failure mode is a leak
 * (fsck reclaims), never an over-free. */
int seg_extent_checked(invfs_volume *v, uint64_t pba, uint64_t *plen_out)
{
    uint64_t plen = 0, b;
    int ok = 1;
    if (seg_extent(v, pba, NULL, &plen) != 0)
        return -1;
    pthread_mutex_lock(&v->bitmap_mu);
    for (b = pba; b < pba + plen; b++) {
        if (!bit_get(v->bitmap, b)) {
            ok = 0;
            break;
        }
    }
    pthread_mutex_unlock(&v->bitmap_mu);
    if (!ok)
        return -1;
    *plen_out = plen;
    return 0;
}

void vol_set_skip_close_rebuild(invfs_volume *v, int skip)
{
    if (v) v->skip_close_rebuild = skip ? 1 : 0;
}


/* ---- WP27: pba reference map (PB7 without the L2P) --------------------
 * Counts, per segment pba, how many LIVE records' AST entries name it
 * (dedupe shares, WP4b session aliases, hardlink twin records). Only
 * non-owner records' non-TEXT entries count: owner records ("\x01...")
 * free through the owner WAL, and TEXT member entries name owner-owned
 * batch blocks the member's retire must never free (the WP10 §7 gate). */
static uint64_t pba_ref_hash(uint64_t pba)
{
    pba ^= pba >> 30; pba *= 0xbf58476d1ce4e5b9ULL;
    pba ^= pba >> 27; pba *= 0x94d049bb133111ebULL;
    return pba ^ (pba >> 31);
}

/* WP unlink-takes-map-after-dirent-drop: THE MAP'S MISSING LOCK.
 *
 * Every pba_ref primitive below is a read-modify-write of v->pba_ref, and
 * two of them REPLACE the array: pba_ref_free() does free(v->pba_ref), and
 * pba_ref_grow() does free(v->pba_ref); v->pba_ref = nt. A second writer is
 * therefore not a lost update, it is a use-after-free. The map was
 * single-writer by ACCIDENT -- it relied on every caller happening to be
 * under the FUSE daemon's one big mutex (g_io_lock, src/cli/fuse_fs.c:32),
 * which is a `static` in that translation unit. Nothing in src/core/ can
 * take it, and the offline tools are not linked against it: invf-sweep runs
 * its sweep on a worker thread (tools/invf-sweep.c) and holds nothing. They
 * are safe only because each is a single writer per volume, which is a
 * property of their structure and not a guarantee this code made or checked.
 *
 * So the lock lives here, next to the data it protects. File-static rather
 * than a volume member: it needs no init/destroy pairing on the
 * invfs_volume allocation and no ABI change, and a process opens one volume
 * at a time in every caller that exists (the daemon has exactly one g_vol),
 * so a process-wide lock costs nothing that a per-volume one would not.
 *
 * RECURSIVE, for two reasons that are both real: pba_ref_ensure walks the
 * namespace and calls pba_ref_modify once per block entry, and the retire
 * paths nest -- vol_unlink calls vol_delete_siblings, which calls
 * vol_unlink again. */
static pthread_mutex_t g_pba_ref_mu;
static pthread_once_t g_pba_ref_once = PTHREAD_ONCE_INIT;
static void pba_ref_mu_init(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_pba_ref_mu, &a);
    pthread_mutexattr_destroy(&a);
}
/* The ONLY way to take the map lock. It must be recursive from the first
 * take (walk callbacks re-enter it), however the first take arrives --
 * direct lock sites bypassed the once and deadlocked on a zero mutex
 * (walk_status_test, fault-injected verify). Never lock g_pba_ref_mu
 * directly. */
static inline void pba_ref_lock(void)
{
    pthread_once(&g_pba_ref_once, pba_ref_mu_init);
    pthread_mutex_lock(&g_pba_ref_mu);  /* NOT pba_ref_lock: this IS it */
}
/* Depth of the hold/release pairs below. A count and not a flag, so a
 * nested retire inside an outer one cannot unlock early. */
static int g_pba_ref_held;

/* Span a critical section that is not a single function: a retire has to
 * take the map, drop the name, drop the row, and subtract -- and all four
 * have to be one atomic thing with respect to the map, because a rebuild
 * that lands between the first and the last rebuilds against a live set the
 * pending -1 does not belong to. See vol_unlink. */
void vol_pba_ref_hold(invfs_volume *v)
{
    (void)v;
    pba_ref_lock();
    g_pba_ref_held++;
}

void vol_pba_ref_release(invfs_volume *v)
{
    (void)v;
    if (g_pba_ref_held > 0)
        g_pba_ref_held--;
    pthread_mutex_unlock(&g_pba_ref_mu);
}

static void pba_ref_free(invfs_volume *v)
{
    free(v->pba_ref);
    v->pba_ref = NULL;
    v->pba_ref_mask = 0;
    v->pba_ref_on = 0;
    v->pba_ref_stale = 0;
}

/* WP pba-ref-incremental: a recipe was published by a path that does not
 * adjust the map itself (vol_inode_delta_put with a new recipe_addr).
 * The next pba_ref_ensure rebuilds from the live set before any free gate
 * can read a count that predates that publish. */
void pba_ref_invalidate(invfs_volume *v)
{
    pba_ref_lock();
    if (v) {
        v->pba_ref_stale = 1;
        v->pba_ref_epoch++;
    }
    CD("PBAREF invalidate (next free gate rebuilds)");
    pthread_mutex_unlock(&g_pba_ref_mu);
}

/* The converse: the caller kept the map exact by hand (the sweep's segment
 * remap, dedupe's remap), so the recipe it just published is accounted for. */
void pba_ref_validate(invfs_volume *v)
{
    pba_ref_lock();
    /* The contract is the one the callers were written for: a publisher that
     * applied its own deltas says the map is exact, and the drain may then
     * replay -1s instead of rebuilding. (Tried making exactness come only from
     * a build; pbaref_test caught it at once -- "the drain freed the retired
     * block WITHOUT a rebuild" -- because the replay path is a documented
     * optimisation, not an accident.) */
    if (v) v->pba_ref_stale = 0;
    CD("PBAREF validate (map claimed exact by the publisher)");
    pthread_mutex_unlock(&g_pba_ref_mu);
}

/* drop the map (a path that rewrote records without the apply hooks --
 * the in-place sweep fallback, the fsck rebuild); the next retire/dedupe
 * rebuilds it lazily from the live set */
void pba_ref_reset(invfs_volume *v)
{
    pba_ref_lock();
    pba_ref_free(v);
    pthread_mutex_unlock(&g_pba_ref_mu);
}

/* grow to 2x and rehash; failure drops the whole map (the callers' free
 * decisions then run WITHOUT sharing knowledge -- the pre-PB7 leak
 * direction, never corruption: a refcount can only be lost, and a count
 * that reads 0 for a shared pba would over-free, so the map DEGRADES TO
 * "never free" instead: pba_ref_count returns 2 on a missing map). */
static int pba_ref_grow(invfs_volume *v)
{
    size_t ncap = (v->pba_ref_mask + 1) * 2, i;
    pba_ref_ent *nt = (pba_ref_ent *)calloc(ncap, sizeof *nt);
    if (!nt) { pba_ref_free(v); return -1; }
    for (i = 0; i <= v->pba_ref_mask; i++) {
        if (v->pba_ref[i].pba) {
            size_t k = (size_t)pba_ref_hash(v->pba_ref[i].pba) & (ncap - 1);
            while (nt[k].pba) k = (k + 1) & (ncap - 1);
            nt[k] = v->pba_ref[i];
        }
    }
    free(v->pba_ref);
    v->pba_ref = nt;
    v->pba_ref_mask = ncap - 1;
    return 0;
}

/* The body, called with g_pba_ref_mu held. Split out rather than unlocked
 * inline because it has an early return on a grow failure, and a return
 * that forgot an unlock is a deadlock rather than a wrong answer. */
static void pba_ref_modify_locked(invfs_volume *v, uint64_t pba, int delta)
{
    size_t k;
    if (!v->pba_ref_on || !v->pba_ref || !pba || pba >= v->sb.total_blocks)
        return;
    if (delta > 0 && v->pba_ref_n * 10 >= (v->pba_ref_mask + 1) * 7 &&
        pba_ref_grow(v) != 0)
        return;
    k = (size_t)pba_ref_hash(pba) & v->pba_ref_mask;
    while (v->pba_ref[k].pba && v->pba_ref[k].pba != pba)
        k = (k + 1) & v->pba_ref_mask;
    if (v->pba_ref[k].pba) {
        uint32_t was = v->pba_ref[k].n;
        if (delta > 0) v->pba_ref[k].n++;
        else if (v->pba_ref[k].n) v->pba_ref[k].n--;
        /* CORRUPT_DEBUG: only the TRANSITIONS are interesting and they are
         * rare -- 0->1 is a reference appearing, 1->0 is one disappearing.
         * A run of these next to a FREE of the same pba says which side
         * moved first, which is the whole leg5 question. */
        if ((was == 0) != (v->pba_ref[k].n == 0))
            CD("PBAREF count pba=%llu %u->%u (delta=%d)",
               (unsigned long long)pba, was, v->pba_ref[k].n, delta);
    } else if (delta > 0) {
        v->pba_ref[k].pba = pba;
        v->pba_ref[k].n = 1;
        v->pba_ref_n++;
        CD("PBAREF count pba=%llu 0->1 (new slot)",
           (unsigned long long)pba);
    }
}

void pba_ref_modify(invfs_volume *v, uint64_t pba, int delta)
{
    pba_ref_lock();
    pba_ref_modify_locked(v, pba, delta);
    pthread_mutex_unlock(&g_pba_ref_mu);
}

/* delta = +1 (record appended) / -1 (record killed). Owner records and
 * TEXT entries are skipped (see the section comment). Decrement floors at
 * 0: a record absent from the build (dead before the map existed) must not
 * drive counts negative. */
static void pba_ref_apply_locked(invfs_volume *v, const uint8_t *rec,
                                uint32_t rec_len, int delta)
{
    invfs_ast_hdr ah;
    const invfs_inode_rec *rh;
    size_t base, off;
    uint32_t i;

    if (!v->pba_ref_on || !v->pba_ref) return;
    if (rec_len < INVFS_REC_HDR_LEN + 1) return;
    rh = (const invfs_inode_rec *)rec;
    if (rh->magic != INODE_REC_MAGIC) return;
    if (rh->name_len && rh->name[0] == 0x01) return;   /* owner: WAL-owned */
    base = (size_t)(invfs_rec_cbody(rh) - rec);
    if (rec_len < base + INVFS_AST_HDR_V1_LEN) return;
    if (invfs_ast_hdr_parse(rec + base, rec_len - base, &ah) != 0) return;
    off = base + ah.hdr_len;
    if ((size_t)ah.num_blocks * sizeof(invfs_ast_block_entry) >
        rec_len - off)
        return;
    for (i = 0; i < ah.num_blocks; i++) {
        const invfs_ast_block_entry *e = (const invfs_ast_block_entry *)
            (rec + off + (size_t)i * sizeof(*e));
        if (e->zone == INVFS_ZONE_TEXT || !e->pba) continue;
        pba_ref_modify_locked(v, e->pba, delta);
    }
}

void pba_ref_apply(invfs_volume *v, const uint8_t *rec, uint32_t rec_len,
                   int delta)
{
    pba_ref_lock();
    pba_ref_apply_locked(v, rec, rec_len, delta);
    pthread_mutex_unlock(&g_pba_ref_mu);
}

uint32_t pba_ref_count(invfs_volume *v, uint64_t pba)
{
    size_t k;
    uint32_t n;
    pba_ref_lock();
    if (!v->pba_ref_on || !v->pba_ref) { pthread_mutex_unlock(&g_pba_ref_mu); return 2; }  /* unknown: never free */
    k = (size_t)pba_ref_hash(pba) & v->pba_ref_mask;
    n = 0;
    while (v->pba_ref[k].pba) {
        if (v->pba_ref[k].pba == pba) { n = v->pba_ref[k].n; break; }
        k = (k + 1) & v->pba_ref_mask;
    }
    pthread_mutex_unlock(&g_pba_ref_mu);
    return n;
}

/* Build the map from the live name-index set (one read per live record).
 * Idempotent. Runs lazily on the first retire/dedupe of a session; the
 * open path does not pay for it. */
/* WP48: single-pass pba reference build. The previous implementation
 * iterated the name index and called meta_read_record_by_id() per name;
 * on a mapper volume every record whose id-index hint sat in an older
 * extent was re-found by a FULL extent walk, i.e. O(N^2) reads (observed
 * as a 7-hour spin with ~1.3e10 read syscalls on a 66k-record volume).
 * The shared walker visits each live record exactly once. */
typedef struct { invfs_volume *v; } pba_ref_ensure_ctx;



typedef struct {
    pba_ref_ent *tab;
    size_t mask, n;
} pba_ref_tbl;

static int pba_ref_tbl_add(invfs_volume *v, pba_ref_tbl *t, uint64_t pba)
{
    size_t k;
    if (!pba || pba >= v->sb.total_blocks)
        return 0;
    if (t->n * 10 >= (t->mask + 1) * 7) {
        size_t ncap = (t->mask + 1) * 2, i;
        pba_ref_ent *nt = (pba_ref_ent *)calloc(ncap, sizeof *nt);
        if (!nt) { free(t->tab); t->tab = NULL; t->mask = t->n = 0; return -1; }
        for (i = 0; i <= t->mask; i++) {
            if (t->tab[i].pba) {
                size_t nk = (size_t)pba_ref_hash(t->tab[i].pba) & (ncap - 1);
                while (nt[nk].pba) nk = (nk + 1) & (ncap - 1);
                nt[nk] = t->tab[i];
            }
        }
        free(t->tab);
        t->tab = nt;
        t->mask = ncap - 1;
    }
    k = (size_t)pba_ref_hash(pba) & t->mask;
    while (t->tab[k].pba && t->tab[k].pba != pba)
        k = (k + 1) & t->mask;
    if (t->tab[k].pba) {
        t->tab[k].n++;
    } else {
        t->tab[k].pba = pba;
        t->tab[k].n = 1;
        t->n++;
    }
    return 0;
}

static int pba_ref_charge_recipe_tbl(invfs_volume *v, pba_ref_tbl *tbl,
                                     uint64_t inode_id,
                                     const uint8_t addr[INVFS_RECIPE_ADDR_LEN],
                                     unsigned depth)
{
    uint8_t *blob = NULL;
    size_t blen = 0;
    invfs_ast_hdr ah;
    const invfs_ast_block_entry *ents = NULL;
    const uint8_t *chld = NULL;
    uint32_t n_chld = 0;
    size_t n_ents = 0, i, k;
    uint64_t *seen = NULL;
    size_t seen_cap = 0;

    if (depth > INVFS_AST_CHILD_DEPTH_MAX) {
        fprintf(stderr, "pba_ref: inode %llu's recipe tree exceeds depth limit\n",
                (unsigned long long)inode_id);
        return -1;
    }
    if (vol_recipe_load(v, addr, &blob, &blen) != 0 || !blob) {
        fprintf(stderr, "pba_ref: inode %llu's recipe blob does not load; "
                "the reference map cannot be built exact, so no block will be "
                "freed through it this session\n",
                (unsigned long long)inode_id);
        return -1;
    }
    if (vol_ast_recipe_parse(blob, blen, &ah, &ents, &n_ents) != 0 || !ents ||
        vol_ast_recipe_children(blob, blen, &ah, &chld, &n_chld) != 0) {
        fprintf(stderr, "pba_ref: inode %llu's recipe blob does not parse; "
                "the reference map cannot be built exact, so no block will be "
                "freed through it this session\n",
                (unsigned long long)inode_id);
        vol_ast_recipe_parsed_free(&ah, ents);
        free(blob);
        return -1;
    }
    if (n_ents > 64) {
        seen_cap = 128;
        while (seen_cap < n_ents * 2) seen_cap *= 2;
        seen = (uint64_t *)calloc(seen_cap, sizeof(*seen));
        if (!seen) {
            vol_ast_recipe_parsed_free(&ah, ents);
            free(blob);
            return -1;
        }
    }
    for (i = 0; i < n_ents; i++) {
        uint64_t pba = ents[i].pba;
        int dup = 0;

        if (ents[i].algo == INVFS_ALGO_CHILD) {
            if (!chld || ents[i].block_id >= n_chld ||
                pba_ref_charge_recipe_tbl(v, tbl, inode_id,
                    chld + (size_t)ents[i].block_id * sizeof(invfs_ast_child_ref),
                    depth + 1) != 0) {
                free(seen);
                vol_ast_recipe_parsed_free(&ah, ents);
                free(blob);
                return -1;
            }
            continue;
        }
        if (ents[i].zone == INVFS_ZONE_TEXT || !pba)
            continue;
        /* Intra-recipe deduplication matches free_recipe_level() and
         * charge_recipe_refs(): one refcount per distinct PBA per level. */
        if (seen) {
            size_t h = (size_t)((pba * 11400714819323198485ull) & (seen_cap - 1));
            while (seen[h]) {
                if (seen[h] == pba) { dup = 1; break; }
                h = (h + 1) & (seen_cap - 1);
            }
            if (!dup) seen[h] = pba;
        } else {
            for (k = 0; k < i; k++) {
                if (ents[k].algo != INVFS_ALGO_CHILD &&
                    ents[k].zone != INVFS_ZONE_TEXT && ents[k].pba == pba) {
                    dup = 1;
                    break;
                }
            }
        }
        if (!dup) {
            if (tbl) {
                if (pba_ref_tbl_add(v, tbl, pba) != 0) {
                    free(seen);
                    vol_ast_recipe_parsed_free(&ah, ents);
                    free(blob);
                    return -1;
                }
            } else {
                pba_ref_modify(v, pba, +1);
            }
        }
    }
    free(seen);
    vol_ast_recipe_parsed_free(&ah, ents);
    free(blob);
    return 0;
}

static int pba_ref_charge_recipe(invfs_volume *v, uint64_t inode_id,
                                 const uint8_t addr[INVFS_RECIPE_ADDR_LEN],
                                 unsigned depth)
{
    return pba_ref_charge_recipe_tbl(v, NULL, inode_id, addr, depth);
}

static int pba_ref_walk_cb(void *ctx_, const char *path, uint64_t inode_id,
                              uint32_t type, uint64_t size, int64_t mtime)
{
    pba_ref_ensure_ctx *c = (pba_ref_ensure_ctx *)ctx_;
    invfs_volume *v = c->v;
    invfs_inode in;
    (void)path; (void)size; (void)mtime;

    if (type == INVFS_ITYP_DIR || !inode_id) return 0;
    if (path && (unsigned char)path[0] == 0x01) return 0;
    /* A symlink's blob is its target string, not an AST, so it names no
     * segment and must contribute no reference. Stated through the same
     * predicate the read path dispatches on (src/core/volume.h) rather
     * than left to the parse happening to fail.
     *
     * This one is not merely redundant. Every fabricated entry a symlink
     * donates lands here as a +1 on a block a live recipe owns, and
     * pba_ref_modify floors at 0, so the phantom reference is never given
     * back: the block reads as shared, and when its real owner goes the
     * count goes 2 -> 1 and vol_free_blocks' gate is never satisfied.
     * A leaked extent, from a name on a volume. Measured in
     * src/cli/dedupe_symlink_test leg F3 against a control volume
     * identical but for the symlink: pba_ref_count(canon) 3 vs 2.
     *
     * The LOAD is preserved for the same reason as in the checkers: this
     * walk is not a health check, but nothing downstream wants a missing
     * blob diagnosed here either -- the recipe audit in vol_btree.c
     * reports that, and it does its own load. The guard sits directly
     * above the parse, after the load, so the shape of this function
     * stays "load, then decide" like every sibling reader. */
    if (invfs_inode_content_is_raw_blob(type)) return 0;
    {
        int grc = vol_inode_get(v, inode_id, &in);
        if (grc != 1) {
            fprintf(stderr, "pba_ref: inode %llu's row is not readable "
                    "(rc=%d); the reference map cannot be built exact, so no "
                    "block will be freed through it this session\n",
                    (unsigned long long)inode_id, grc);
            return -1;
        }
    }
    if (in.size == 0) return 0;
    return pba_ref_charge_recipe(v, inode_id, in.recipe_addr, 0);
}

/* The body, called with g_pba_ref_mu held (see pba_ref_modify_locked for why
 * the early returns live in a separate function). */
static int pba_ref_ensure_locked(invfs_volume *v)
{
    pba_ref_ensure_ctx c;
    /* WP pba-ref-incremental: an existing map is only reused when nothing
     * has published a recipe behind its back.  has no per-record birth /
     * death hook (vol_inode_delta_put is the single choke point and it
     * used to be silent here), so a map built at vol_open over an EMPTY
     * volume stayed "on" and authoritative-looking for the rest of the
     * session: every inode created afterwards was invisible to it, and the
     * first count that reached 0 on a live pba freed a block a live recipe
     * still named. Rebuilding here costs one walk per recipe change -- the
     * write commit already paid exactly that (vol_write.c pba_ref_reset +
     * pba_ref_ensure) -- and a caller that forgets to invalidate can only
     * cost a walk, never a free on a stale count. */
    if (v->pba_ref_on && !v->pba_ref_stale) return 0;
    /* Test-only seam (src/core/vol_fault.h): stands in for a rebuild that
     * cannot be performed. It drops the map exactly the way a walk that
     * stopped does, so a caller which needs a rebuild lands in the map's own
     * "unknown: never free" state -- and a caller which must NOT need one is
     * unaffected. pbaref_test's replay leg arms it to prove the pba-form
     * drain frees without a rebuild. */
    if (invfs_vol_fault("pba_ref_rebuild")) {
        pba_ref_free(v);
        v->pba_ref_stale = 1;
        return -1;
    }
    /* WP-IO-LOCK: a REBUILD is a whole strict walk plus one recipe load per
     * live inode, and it lands inside whatever lock the caller holds -- for
     * the FUSE daemon that is g_io_lock, on the write path, via the retire
     * drain. These two counters are the measurement that decides moving it
     * off that path: rebuilds per publish, and the milliseconds each one
     * costs. */
    INVFS_PERF_ADD(PERF_PBAREF_REBUILDS, 1);
    pba_ref_free(v);
    v->pba_ref_mask = 1023;
    v->pba_ref = (pba_ref_ent *)calloc(v->pba_ref_mask + 1,
                                     sizeof *v->pba_ref);
    if (!v->pba_ref) { v->pba_ref_mask = 0; return -1; }
    v->pba_ref_n = 0;
    v->pba_ref_on = 1;
    c.v = v;
    /* vol_walk_STICT, and the status is CHECKED.
     *
     * Both halves of that are the fix. The walk is strict because a row it
     * cannot read is a live reference the map would not hold, and
     * pba_ref_walk_cb now aborts the walk when that happens (and when a
     * recipe blob will not load or parse, which is the same wrong free by a
     * different route). The status is checked because an unchecked walk
     * status is how the walk's answer was being thrown away: it returned 0
     * for "I saw everything" and 1 for "I stopped early", and both were
     * discarded, so the line below set pba_ref_stale = 0 -- the "this map is
     * exact" flag -- on a map built from a partial view of the namespace.
     *
     * A partial map is the one thing this function must never return. Every
     * reference it is missing is a block the four free gates will read as
     * unshared.
     *
     * So an incomplete build DISCARDS the map: pba_ref_free leaves
     * pba_ref_on = 0 and pba_ref = NULL, and that is a state the map's own
     * API already answers for -- pba_ref_count returns 2 ("unknown: never
     * free", :3469), pba_ref_modify is a no-op (:3416), pba_ref_apply is a
     * no-op (:3446). No caller has to learn a new state, and none of the
     * four free gates can be reached with it. They are also free to ignore
     * this function's return value, which they all do today
     * (vol_ast.c:177, vol_write.c:849, vol_sweep.c:1185, vol_dedupe.c:475,
     * vol_dirs.c:552, :649) -- with the map absent, "ignored" means
     * "never free", which is the safe direction and the reason the ignore is
     * tolerable rather than a second defect.
     *
     * pba_ref_stale is left 1 so the next call tries again: a row that could
     * not be read may well be readable a moment later (that is the whole
     * shape of a fold racing a read), and a permanent failure costs a walk
     * per attempt on a volume that is already damaged. */
    {
        uint64_t pt0 = INVFS_PERF_NOW_NS();
        int wrc = vol_walk_strict(v, pba_ref_walk_cb, &c);
        INVFS_PERF_ADD(PERF_PBAREF_REBUILD_NS, INVFS_PERF_NOW_NS() - pt0);
        if (wrc != 0) {
            pba_ref_free(v);
            v->pba_ref_stale = 1;
            return -1;
        }
    }
    v->pba_ref_stale = 0;
    return 0;
}

/* The door for a test in another translation unit to re-arm this TU's fault
 * state (the seam above). Same shape as invfs_vol_btree_fault_reload: the
 * arming state is a per-TU static, so unsetenv+setenv from the test is not a
 * change the pointer compare can see. Inert unless a test calls it. */
void invfs_vol_volume_fault_reload(void)
{
    invfs_vol_fault_reload();
}

int pba_ref_ensure(invfs_volume *v)
{
    int rc;
#ifdef INVFS_CORRUPT_DEBUG
    uint64_t was_n = v ? v->pba_ref_n : 0;
    int was_on = v ? v->pba_ref_on : 0;
#endif
    pba_ref_lock();
    rc = pba_ref_ensure_locked(v);
    pthread_mutex_unlock(&g_pba_ref_mu);
#ifdef INVFS_CORRUPT_DEBUG
    /* A rebuild that ran and did not count a row which names the block is the
     * leg5 shape; the number that says so is the reference count before and
     * after. `was_on` distinguishes "rebuilt" from "reused an exact map". */
    CD("PBAREF ensure rc=%d was_on=%d was_n=%llu now_on=%d now_n=%llu",
       rc, was_on, (unsigned long long)was_n, v ? v->pba_ref_on : 0,
       v ? (unsigned long long)v->pba_ref_n : 0ULL);
#endif
    return rc;
}

typedef struct {
    uint64_t ino;
    uint8_t  addr[INVFS_RECIPE_ADDR_LEN];
} pba_mt_item;

typedef struct {
    invfs_volume *v;
    pba_mt_item  *items;
    size_t        n, cap;
    int           oom;
} pba_mt_collect_ctx;

static int pba_mt_collect_cb(void *ctx_, const char *path, uint64_t inode_id,
                             uint32_t type, uint64_t size, int64_t mtime)
{
    pba_mt_collect_ctx *c = (pba_mt_collect_ctx *)ctx_;
    invfs_inode in;
    static const uint8_t zero_addr[INVFS_RECIPE_ADDR_LEN] = {0};
    (void)size; (void)mtime;
    if (type == INVFS_ITYP_DIR || !inode_id) return 0;
    if (path && (unsigned char)path[0] == 0x01) return 0;
    if (invfs_inode_content_is_raw_blob(type)) return 0;
    if (vol_inode_get(c->v, inode_id, &in) != 1) return -1;
    if (in.size == 0 || memcmp(in.recipe_addr, zero_addr, sizeof zero_addr) == 0)
        return 0;
    if (c->n == c->cap) {
        size_t nc = c->cap ? c->cap * 2 : 1024;
        pba_mt_item *ni = (pba_mt_item *)realloc(c->items, nc * sizeof *ni);
        if (!ni) { c->oom = 1; return -1; }
        c->items = ni;
        c->cap = nc;
    }
    c->items[c->n].ino = inode_id;
    memcpy(c->items[c->n].addr, in.recipe_addr, INVFS_RECIPE_ADDR_LEN);
    c->n++;
    return 0;
}

int vol_pba_ensure_mt(invfs_volume *v, const vol_sweep_lock_ops *ops)
{
    if (!v) return -1;
    if (!ops || !ops->unlock || !ops->lock)
        return pba_ref_ensure(v);

    for (int attempt = 0; attempt < 2; attempt++) {
        uint64_t epoch0;
        pba_mt_collect_ctx cc;
        pba_ref_tbl local;
        int stopped = 0, err = 0;

        pba_ref_lock();
        if (v->pba_ref_on && !v->pba_ref_stale) {
            pthread_mutex_unlock(&g_pba_ref_mu);
            return 0;
        }
        epoch0 = v->pba_ref_epoch;
        pthread_mutex_unlock(&g_pba_ref_mu);

        if (invfs_vol_fault("pba_ref_rebuild")) {
            pba_ref_reset(v);
            pba_ref_invalidate(v);
            return -1;
        }

        memset(&cc, 0, sizeof cc);
        cc.v = v;
        if (vol_walk_strict(v, pba_mt_collect_cb, &cc) != 0 || cc.oom) {
            free(cc.items);
            pba_ref_reset(v);
            pba_ref_invalidate(v);
            return -1;
        }

        memset(&local, 0, sizeof local);
        local.mask = 1023;
        local.tab = (pba_ref_ent *)calloc(local.mask + 1, sizeof *local.tab);
        if (!local.tab) {
            free(cc.items);
            return -1;
        }

        ops->unlock(ops->ctx);
        for (size_t i = 0; i < cc.n; i++) {
            if (ops->should_stop && ops->should_stop(ops->ctx)) {
                stopped = 1;
                break;
            }
            if (pba_ref_charge_recipe_tbl(v, &local, cc.items[i].ino,
                                          cc.items[i].addr, 0) != 0) {
                err = 1;
                break;
            }
            if (ops->progress && ((i + 1) % 256 == 0 || i + 1 == cc.n))
                ops->progress((uint64_t)(i + 1), (uint64_t)cc.n, ops->ctx);
        }
        ops->lock(ops->ctx);
        free(cc.items);

        if (stopped) {
            free(local.tab);
            return -1;
        }
        if (err) {
            free(local.tab);
            pba_ref_reset(v);
            pba_ref_invalidate(v);
            return -1;
        }

        pba_ref_lock();
        if (v->pba_ref_epoch == epoch0) {
            free(v->pba_ref);
            v->pba_ref = local.tab;
            v->pba_ref_mask = local.mask;
            v->pba_ref_n = local.n;
            v->pba_ref_on = 1;
            v->pba_ref_stale = 0;
            pthread_mutex_unlock(&g_pba_ref_mu);
            return 0;
        }
        pthread_mutex_unlock(&g_pba_ref_mu);
        free(local.tab);
    }
    return pba_ref_ensure(v);
}

/* ------------------------------------------------------------------ */
/* PBA warmup background worker                                       */
/* ------------------------------------------------------------------ */

static void *pba_warmup_worker(void *arg)
{
    invfs_volume *v = (invfs_volume *)arg;
    if (!v) return NULL;
#ifndef _WIN32
    (void)nice(19);
#endif
    pba_ref_ensure(v);

    pthread_mutex_lock(&v->pba_warmup_mu);
    v->pba_warmup_done = 1;
    pthread_cond_broadcast(&v->pba_warmup_cv);
    pthread_mutex_unlock(&v->pba_warmup_mu);
    return NULL;
}

int vol_pba_warmup_start(invfs_volume *v)
{
    if (!v) return -1;
    pthread_mutex_lock(&v->pba_warmup_mu);
    if (v->pba_warmup_started) {
        pthread_mutex_unlock(&v->pba_warmup_mu);
        return 0;
    }
    v->pba_warmup_started = 1;
    v->pba_warmup_done = 0;
    v->pba_warmup_stop = 0;
    if (pthread_create(&v->pba_warmup_th, NULL, pba_warmup_worker, v) != 0) {
        v->pba_warmup_started = 0;
        pthread_mutex_unlock(&v->pba_warmup_mu);
        return -1;
    }
    pthread_mutex_unlock(&v->pba_warmup_mu);
    return 0;
}

void vol_pba_warmup_wait(invfs_volume *v)
{
    if (!v) return;
    pthread_mutex_lock(&v->pba_warmup_mu);
    while (v->pba_warmup_started && !v->pba_warmup_done && !v->pba_warmup_stop) {
        pthread_cond_wait(&v->pba_warmup_cv, &v->pba_warmup_mu);
    }
    pthread_mutex_unlock(&v->pba_warmup_mu);
}

void vol_pba_warmup_stop(invfs_volume *v)
{
    if (!v) return;
    pthread_mutex_lock(&v->pba_warmup_mu);
    if (v->pba_warmup_started) {
        v->pba_warmup_stop = 1;
        pthread_cond_broadcast(&v->pba_warmup_cv);
        pthread_mutex_unlock(&v->pba_warmup_mu);
        pthread_join(v->pba_warmup_th, NULL);
        pthread_mutex_lock(&v->pba_warmup_mu);
        v->pba_warmup_started = 0;
    }
    pthread_mutex_unlock(&v->pba_warmup_mu);
}

int vol_pba_is_ready(invfs_volume *v)
{
    int ready = 0;
    if (!v) return 0;
    pba_ref_lock();
    ready = (v->pba_ref_on && !v->pba_ref_stale);
    pthread_mutex_unlock(&g_pba_ref_mu);
    return ready;
}


const invfs_superblock *vol_sb(invfs_volume *v)
{
    return &v->sb;
}


/* WP59: codec-policy accessors */
int vol_pck0_present(const invfs_volume *v)
{
    return v && v->pk_present;
}

const invfs_pck0 *vol_pck0(const invfs_volume *v)
{
    return (v && v->pk_present) ? &v->pk : NULL;
}

int vol_pck0_gate_failed(const invfs_volume *v)
{
    return v && v->pk_gate_failed;
}

const char *vol_pck0_gate_msg(const invfs_volume *v)
{
    return v ? v->pk_gate_msg : "";
}


const uint8_t *vol_bitmap(invfs_volume *v, uint64_t *blocks_out)
{
    if (blocks_out) *blocks_out = v->sb.total_blocks;
    return v->bitmap;
}



uint64_t vol_inode_area_pos(invfs_volume *v) { return v->inode_area_pos; }

uint64_t vol_inode_area_start(invfs_volume *v) { return v->inode_area_start * INVFS_BLOCK_SIZE; }

uint64_t vol_inode_area_end(invfs_volume *v) { return v->inode_area_end; }

uint64_t vol_journal_pos(invfs_volume *v)   { return v->journal_pos; }


/* Bytes left for new inode records. The area is append-only, so this is what
   stands between the volume and "create silently returns 0": callers that can
   still report an error to the application should check it before accepting
   data, not after. A record is INVFS_REC_HDR_LEN + the name + the AST recipe,
   so this is an upper bound on what will fit, not a file count. */
uint64_t vol_inode_area_free(invfs_volume *v)
{
    return v->inode_area_pos < v->inode_area_end
         ? v->inode_area_end - v->inode_area_pos : 0;
}



uint64_t vol_inode_next(invfs_volume *v, uint64_t pos, uint32_t *magic_out,
                        uint64_t *inode_out, uint64_t *size_out,
                        char *name_out, size_t name_cap, uint32_t *rec_len_out)
{
    invfs_inode_rec rec_h;
    /* WP30 (v0.3.0+): records live in dynamic metadata extents tracked by
     * the Mapper. The scan walks one extent at a time; bounds are defined
     * by the extent sizes, NOT by inode_area_end. inode_area_pos still
     * marks the CRC-validated tail of the active extent (vol_open trims at
     * the first torn record). */
    for (;;) {
        uint64_t end;
        size_t cur_ei = 0;
        int in_mapper = 0;
        if (v->met0_present && v->meta_mapper) {
            size_t ei;
            int found = 0;
            pthread_rwlock_rdlock(&v->meta_lock);
            for (ei = 0; ei < (size_t)v->met0.extent_count; ei++) {
                uint64_t entry = meta_mapper_get(v, ei);
                if (!entry) break;
                uint64_t pba = invfs_meta_ext_pba(entry);
                uint64_t sz = invfs_meta_ext_size(entry);
                uint64_t start = pba * INVFS_BLOCK_SIZE;
                uint64_t stop = start + sz;
                if ((int)ei == (int)v->met0.active_extent && stop > v->inode_area_pos)
                    stop = v->inode_area_pos;
                if (pos >= start && pos < stop) {
                    end = stop;
                    cur_ei = ei;
                    found = 1;
                    in_mapper = 1;
                    break;
                }
                if (pos < start) {
                    pos = start;
                    end = stop;
                    cur_ei = ei;
                    found = 1;
                    in_mapper = 1;
                    break;
                }
            }
            pthread_rwlock_unlock(&v->meta_lock);
            if (!found) return 0;
        } else {
            end = v->inode_area_pos;
        }
        while (pos + INVFS_REC_HDR_LEN <= end) {
            if (vol_read_raw(v, pos, &rec_h, sizeof(rec_h)) != 0)
                break;
            if (rec_h.magic != INODE_REC_MAGIC && rec_h.magic != TOMBSTONE_MAGIC)
                break;  /* end of valid records in this extent */
            if (rec_h.rec_len < INVFS_REC_HDR_LEN + 1 ||
                rec_h.rec_len > INVFS_MAX_REC_LEN)
                break;
            if (magic_out)  *magic_out = rec_h.magic;
            if (inode_out)  *inode_out = rec_h.inode_id;
            if (size_out)   *size_out = rec_h.file_size;
            if (rec_len_out) *rec_len_out = rec_h.rec_len;
            if (name_out && name_cap) {
                /* name_len comes off disk, so clamp against the field it
                   indexes, the bytes actually present before the body, and the
                   caller's buffer. The name is at offset INVFS_REC_HDR_LEN in
                   the on-disk record, not in the 36-byte prefix copy rec_h. */
                size_t n = rec_h.name_len;
                size_t present = (size_t)rec_h.rec_len - INVFS_REC_HDR_LEN - 1;
                if (n > INVFS_MAX_NAME) n = INVFS_MAX_NAME;
                if (n > present) n = present;
                if (n > name_cap - 1) n = name_cap - 1;
                if (vol_read_raw(v, pos + INVFS_REC_HDR_LEN, name_out, n) != 0)
                    n = 0;
                name_out[n] = 0;
            }
            return pos + rec_h.rec_len + 4;  /* +4: trailing CRC32C */
        }
        /* Out of records in this extent. Continue to next extent. */
        if (!in_mapper) return 0;
        size_t next_ei = cur_ei + 1;
        pthread_rwlock_rdlock(&v->meta_lock);
        uint64_t ne = (next_ei < (size_t)v->met0.extent_count)
                      ? meta_mapper_get(v, next_ei) : 0;
        uint64_t next_pos = ne ? invfs_meta_ext_pba(ne) * INVFS_BLOCK_SIZE : 0;
        pthread_rwlock_unlock(&v->meta_lock);
        if (!ne) return 0;
        pos = next_pos;
        /* loop and scan the next extent */
    }
}


/* Bug J companion: route any record-area append through the mapper.
 * On a v0.3.0+ mapper volume the append position comes from
 * meta_get_append_pos (extents grow automatically); on a legacy volume
 * the caller's inode_area_pos is the continue-position as before. The
 * callers then io_seek(*rec_pos_out), write, and bump active_offset /
 * inode_area_pos. rc 0 = ok, -1 = error, -2 = ENOSPC. */
int vol_append_slot(invfs_volume *v, uint64_t rec_size,
                    uint64_t *rec_pos_out)
{
    if (v->met0_present && v->meta_mapper) {
        uint64_t abs_pba, offset;
        int rc = meta_get_append_pos(v, rec_size, &abs_pba, &offset);
        if (rc != 0) return rc;
        /* WP52: never hand out a slot that runs past its extent. The
         * sizing in meta_get_append_pos must already guarantee this; the
         * check turns a silent cross-extent write (the owner-record
         * overflow class) into a clean, latched failure instead. */
        {
            uint64_t entry = meta_mapper_get(v, (size_t)v->met0.active_extent);
            uint64_t esz = entry ? invfs_meta_ext_size(entry) : 0;
            uint64_t epba = entry ? invfs_meta_ext_pba(entry) : 0;
            if (!entry || abs_pba != epba * INVFS_BLOCK_SIZE ||
                offset > esz || rec_size > esz - offset) {
                fprintf(stderr, "vol_append_slot: %llu-byte record does not "
                        "fit its metadata extent (off=%llu size=%llu); "
                        "refusing\n",
                        (unsigned long long)rec_size,
                        (unsigned long long)offset,
                        (unsigned long long)esz);
                return -1;
            }
        }
        *rec_pos_out = abs_pba + offset;
        v->met0.active_offset = offset + rec_size;
        /* bump the cursor so concurrent appends stay ahead of us */
        v->inode_area_pos = *rec_pos_out + rec_size;
        return 0;
    }
    *rec_pos_out = v->inode_area_pos;
    return 0;
}


/* WP52: append slot for the large owner records. On a mapper volume the
 * record gets its own dedicated, size-classed extent (meta_get_owner_append_pos)
 * and the shared file-record cursor is left untouched -- so the owner's
 * per-flush rewrite neither overflows an extent nor drags the record stream
 * into a flush storm. On a legacy volume this is the same contiguous-cursor
 * append as vol_append_slot. Never bumps inode_area_pos on a mapper volume:
 * that cursor is the file-record tail the walker trims the active extent at,
 * and the owner record no longer lives in the active extent. rc 0 = ok,
 * -1 = error, -2 = ENOSPC. */
int vol_append_owner_slot(invfs_volume *v, uint64_t rec_size,
                          uint64_t *ext_slot, uint64_t *rec_pos_out)
{
    if (v->met0_present && v->meta_mapper) {
        uint64_t pba = 0, offset = 0;
        int rc = meta_get_owner_append_pos(v, rec_size, ext_slot,
                                           &pba, &offset);
        if (rc != 0) return rc;
        *rec_pos_out = pba + offset;
        return 0;
    }
    *rec_pos_out = v->inode_area_pos;
    return 0;
}


/* raw byte-range read at absolute volume offset (for tools) */
int vol_read_raw(invfs_volume *v, uint64_t offset, void *buf, size_t len)
{
    if (io_seek(&v->io, offset) != 0 || io_read(&v->io, buf, len) != 0)
        return -1;
    return 0;
}


/* free n physical blocks (clear bitmap bits), bounded by volume size */
/* ENOSPC policy helpers */
int vol_write_enabled(invfs_volume *v)
{
    /* WP-M6: a  volume has no v2 record stream; the M5 backstop keeps
     * needs_recovery set for the whole session (vol_open sets it
     * unconditionally), so it cannot be the gate here -- an inherited DIRTY
     * state is replayed at open and the namespace must be writable through
     * FUSE. Only the READONLY latch applies.
     * WP-M19: a degraded  mount (dev0 absent) is read-only by
     * construction too -- it is serving from the dev1 metadata mirror.
     * WP80/A: io_latched is different from needs_recovery -- it means a
     * flush/sync barrier failed THIS session, so the append tail is past
     * unpersisted bytes. The  namespace must refuse mutations then just
     * like v2, or a latched volume keeps appending into the hole. */
    if (v->sb.vol_flags & VOLF_META)
        return !(v->sb.vol_flags & VOLF_READONLY) && !v->st.degraded &&
               !v->io_latched;
    /* A volume awaiting recovery is read-only for the same reason a
       READONLY-flagged one is: the callers that check this are the ones that
       would otherwise append records, and appending onto maps that were never
       finished is how a single crash becomes two. */
    if (v->needs_recovery) return 0;
    /* WP25: a degraded mount (dev0 absent) is read-only by construction */
    if (v->st.degraded) return 0;
    return !(v->sb.vol_flags & VOLF_READONLY);
}


/* flip the READONLY flag; persists on next vol_flush (caller flushes).
 * An operator hold (ro=1) is VOLF_READONLY ALONE -- never auto-released
 * (vol_readonly_unlatch only releases the space latch, VOLF_RO_SPACE).
 * A manual release (ro=0) clears both bits: it overrides either hold. */
void vol_set_readonly(invfs_volume *v, int ro)
{
    if (ro)
        v->sb.vol_flags |= VOLF_READONLY;
    else
        v->sb.vol_flags &= ~(VOLF_READONLY | VOLF_RO_SPACE);
}

/* H5: the hard_min READONLY latch has a return path. alloc_blocks sets
 * VOLF_READONLY|VOLF_RO_SPACE when the free count hits the floor; before
 * WP22a nothing ever cleared the flag (vol_set_readonly(v, 0) had zero
 * callers), so a volume that once touched the floor stayed read-only
 * forever -- including across remounts (the flag persists in the
 * superblock) and even after deletes freed half the volume. A SPACE latch
 * now auto-releases with hysteresis: when free space climbs back above
 * hard_min + 2% of the volume, both bits drop (logged; the next
 * vol_flush's superblock write persists it). The band keeps a workload
 * hovering at the trigger from flapping the flag. An operator hold
 * (VOLF_READONLY alone) is never auto-released. Runs from vol_free_blocks
 * (every real free), from the fsck bitmap rebuild, and at vol_open (a
 * volume freed while offline opens RW). */
void vol_readonly_unlatch(invfs_volume *v)
{
    uint64_t watermark = (uint64_t)v->sb.hard_min_blocks +
                         v->sb.total_blocks / 50;
    if ((v->sb.vol_flags & (VOLF_READONLY | VOLF_RO_SPACE)) ==
            (VOLF_READONLY | VOLF_RO_SPACE) &&
        v->free_blocks > watermark) {
        v->sb.vol_flags &= ~(VOLF_READONLY | VOLF_RO_SPACE);
        fprintf(stderr, "[alloc] RW again: free=%llu above hard_min+2%% "
                "(hard_min=%u); READONLY latch released\n",
                (unsigned long long)v->free_blocks,
                (unsigned)v->sb.hard_min_blocks);
    }
}

uint64_t vol_free_blocks_cached(invfs_volume *v)
{
    return v->free_blocks;
}


/* blocks that ordinary writes must leave untouched (reserve + floor) */
uint64_t vol_write_guard(invfs_volume *v)
{
    return (uint64_t)v->sb.reserved_blocks + v->sb.hard_min_blocks;
}


/* The real free of one CONTIGUOUS, wholly-unpinned run: clear the bits, give
 * the space back to its zone, mark the seal dirty, release the ENOSPC latch.
 * vol_free_blocks below is the entry point and the only place a block can be
 * freed; it splits a pinned run into its unpinned parts and calls this once
 * per part. Keeping the body in its own function (rather than recursing on
 * vol_free_blocks) is what makes that split non-recursive and the free
 * counters exact. */
#ifdef INVFS_CORRUPT_DEBUG
/* CORRUPT_DEBUG only: how many live recipes name this pba RIGHT NOW.
 * -1 = the map cannot answer (not built, or the rebuild was refused), which
 * is never a licence to free and never a number to print as zero. Used by
 * vol_free_run to catch the one class this instrument exists for: a free of a
 * block a live recipe still names. The map lock is recursive, so asking from
 * inside a free is safe even when the caller already holds it. */
static int pba_ref_owners_dbg(invfs_volume *v, uint64_t pba)
{
    size_t k;
    int n = -1;
    if (!v || !pba || pba >= v->sb.total_blocks) return -1;
    pba_ref_lock();
    if (v->pba_ref_on && v->pba_ref) {
        k = (size_t)pba_ref_hash(pba) & v->pba_ref_mask;
        while (v->pba_ref[k].pba && v->pba_ref[k].pba != pba)
            k = (k + 1) & v->pba_ref_mask;
        n = v->pba_ref[k].pba ? (int)v->pba_ref[k].n : 0;
    }
    pthread_mutex_unlock(&g_pba_ref_mu);
    return n;
}
#endif

/* A cached failed run remains valid if this free cannot create a run of
 * that length. Only the neighbours of the freed extent can join it; stop
 * looking as soon as the cached size is reached. */
static void invalidate_failed_run(invfs_volume *v, uint64_t pba, uint64_t end,
                                  uint64_t zone_start, uint64_t zone_end,
                                  uint64_t *fail_run)
{
    uint64_t left = pba, right = end;

    if (!*fail_run || end <= pba)
        return;
    if (pba < zone_start || end > zone_end) {
        *fail_run = 0;
        return;
    }
    while (right - left < *fail_run && left > zone_start &&
           !bit_get(v->bitmap, left - 1) &&
           !anchor_block_protected(v, left - 1))
        left--;
    while (right - left < *fail_run && right < zone_end &&
           !bit_get(v->bitmap, right) &&
           !anchor_block_protected(v, right))
        right++;
    if (right - left >= *fail_run)
        *fail_run = 0;
}

static void vol_free_run(invfs_volume *v, uint64_t pba, uint64_t nblocks)
{
    uint64_t i;
    uint64_t end = pba + nblocks;
    if (end > v->sb.total_blocks)
        end = v->sb.total_blocks;
#ifdef INVFS_CORRUPT_DEBUG
    /* owners > 0 is the defect this whole instrument was built to name: a
     * live recipe still names the block being handed back, so the next
     * allocation can overwrite it. -1 means the map could not answer. */
    CD("FREE pba=%llu n=%llu owners=%d owners_tail=%d",
       (unsigned long long)pba, (unsigned long long)(end - pba),
       pba_ref_owners_dbg(v, pba),
       end > pba ? pba_ref_owners_dbg(v, end - 1) : -1);
#else
    CD("FREE pba=%llu n=%llu", (unsigned long long)pba,
       (unsigned long long)(end - pba));
#endif
    /* WP25: a REAL free (retention above holds its blocks) drops the
     * redundant second copy: the dev1 mirror of a raw-zone run, or the
     * dev0 acceleration copy of a canonical dev1-shadow run. */
    if (v->ndev == 2)
        wp25_on_free(v, pba, end - pba);
    for (i = pba; i < end; i++)
        bit_clr(v->bitmap, i);
    if (end > pba) { vol_bm_dirty(v, pba); vol_bm_dirty(v, end - 1); }
    /* WP20b: a freed shadow block changes its stripes' membership */
    seal_dirty_mark(v, pba, end - pba);
    v->free_blocks += nblocks;

    /* Give the freed space back to its zone. Keep a failed-run hint when
     * the newly merged hole is too small to satisfy the cached request.
     * Rewind the cursor so later searches reach the freed space. */
    if (pba >= v->sb.shadow_zone_start) {
        v->shadow_free += nblocks;
        invalidate_failed_run(v, pba, end, v->sb.shadow_zone_start,
                              v->sb.shadow_zone_start + v->sb.shadow_zone_blocks,
                              &v->shadow_fail_run);
        if (pba < v->shadow_cursor) v->shadow_cursor = pba;
    } else if (v->ndev == 2 && pba >= v->st.dev0_blocks &&
               pba < v->sb.shadow_zone_start) {
        /* WP25 reserved dev1 span (metadata mirror): never allocated,
         * never freed -- defensive classification only */
    } else if (v->ndev == 2 && pba >= v->arena_start &&
               pba < v->st.dev0_blocks) {
        v->arena_free += nblocks;
        invalidate_failed_run(v, pba, end, v->arena_start,
                              v->arena_start + v->arena_blocks,
                              &v->arena_fail_run);
        if (pba < v->arena_cursor) v->arena_cursor = pba;
    } else if (pba >= v->sb.raw_zone_start) {
        v->raw_free += nblocks;
        invalidate_failed_run(v, pba, end, v->sb.raw_zone_start,
                              v->sb.raw_zone_start + v->sb.raw_zone_blocks,
                              &v->raw_fail_run);
        if (pba < v->raw_cursor) v->raw_cursor = pba;
    }
    /* H5: freeing is the way out of the space latch -- re-evaluate */
    vol_readonly_unlatch(v);
}

/* ---- freed blocks -> sparse holes on the backing FILE ----------------
 *
 * Freeing blocks only clears bitmap bits: the bytes stay in the image file
 * forever. Measured: `cp --sparse=always` of a swept volume produced 306 MB
 * for ~55 MiB of live data (impl_docs/BUG-RECLAIM-UNCLAIMED.md, BUG 2), so an
 * image never shrinks, `qemu-img`/sparse hosts keep paying for garbage, and a
 * copy of the volume carries it along.
 *
 * SAFETY -- this runs ONLY after the bitmap recording the frees is durable
 * (vol_close does the flush first, then marks the volume CLEAN). Punching
 * earlier would zero bytes that a crash can still resurrect through the
 * pre-free recipe: a recoverable volume would come back with silent zeros.
 * It never touches an allocated block, and a save-point-pinned block stays
 * ALLOCATED (that is what the pin is for), so it is never punched here either.
 *
 * Runs below VOL_PUNCH_MIN_BLOCKS are skipped: a sub-megabyte hole saves
 * little on most filesystems and costs one syscall each. Two-device volumes
 * are skipped for now -- the punch has to target the owning device's fd, and
 * the shadow split needs its own accounting; a block device rejects the call
 * anyway (EOPNOTSUPP), which is harmless for the mounted stand.
 */
#define VOL_PUNCH_MIN_BLOCKS 256ull   /* 1 MiB */

static void vol_punch_run(invfs_volume *v, uint64_t pba, uint64_t n)
{
    int fd;
    if (n < VOL_PUNCH_MIN_BLOCKS)
        return;
    fd = blkio_raw_fd(&v->io);
    if (fd < 0)
        return;
    (void)fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                    (off_t)(pba * (uint64_t)INVFS_BLOCK_SIZE),
                    (off_t)(n * (uint64_t)INVFS_BLOCK_SIZE));
}

void vol_punch_holes(invfs_volume *v)
{
    const char *e;
    uint64_t b, end, run = 0;
    if (!v || !v->io_open[0])
        return;
    e = getenv("INVFS_PUNCH_HOLE");
    if (e && e[0] == '0' && e[1] == '\0')
        return;                       /* explicit opt-out */
    if (v->ndev != 1)
        return;                       /* see the note above */
    b = v->sb.raw_zone_start;
    end = v->sb.total_blocks;
    while (b < end) {
        /* The anchor block is the device's LAST block and lies inside the
         * shadow zone's range, so a clear bit reads as "free" here for the
         * same reason it does in alloc_blocks (volume.c:2521). A punch is
         * WORSE than handing the block out: it does not give it to a file, it
         * ZEROES the volume's only other copy of the root descriptor. Measured
         * on a volume whose anchor bit had been cleared (what a bitmap rebuild
         * does to it): one `invf-anchor_test build` zeroed the block through
         * this path, and test-meta-anchor.sh leg 10 -- which exists to demand
         * that the exclusion be structural -- reported ANCHOR_STATE=absent with
         * an all-zero block. anchor_block_protected is that structural test;
         * the run simply stops one block short. */
        if (!(v->bitmap[b >> 3] & (1u << (b & 7))) &&
            !anchor_block_protected(v, b)) {
            run++;
            b++;
            continue;
        }
        if (run) {
            vol_punch_run(v, b - run, run);
            run = 0;
        }
        b++;
    }
    if (run)
        vol_punch_run(v, end - run, run);
}

void vol_free_blocks_locked(invfs_volume *v, uint64_t pba, uint64_t nblocks)
{
    uint64_t i;
    uint64_t end;
    if (!v)
        return;
    end = pba + nblocks;
    if (end > v->sb.total_blocks)
        end = v->sb.total_blocks;
    /* WP96: check retention pin without re-acquiring bitmap_mu */
    if (!v->retain_release && spt0_block_pinned_locked(v, pba, end - pba))
        return;
    if (v->retain_release || !spt0_block_pinned_locked(v, pba, end - pba)) {
        vol_free_run(v, pba, end - pba);
        return;
    }
    {
        uint64_t run = 0;
        for (i = pba; i < end; i++) {
            if (!spt0_block_pinned_locked(v, i, 1)) { run++; continue; }
            if (run) { vol_free_run(v, i - run, run); run = 0; }
        }
        if (run) vol_free_run(v, end - run, run);
    }
}

void vol_free_blocks(invfs_volume *v, uint64_t pba, uint64_t nblocks)
{
    if (!v)
        return;
    pthread_mutex_lock(&v->bitmap_mu);
    vol_free_blocks_locked(v, pba, nblocks);
    pthread_mutex_unlock(&v->bitmap_mu);
}



uint64_t vol_count_free(invfs_volume *v)
{
    uint64_t i, free = 0;
    for (i = 0; i < v->sb.total_blocks; i++)
        if (!bit_get(v->bitmap, i))
            free++;
    return free;
}

int vol_zone_free(invfs_volume *v, uint64_t *raw_free, uint64_t *raw_total,
                  uint64_t *shadow_free, uint64_t *shadow_total)
{
    if (!v) return -1;
    pthread_mutex_lock(&v->bitmap_mu);
    if (raw_free)    *raw_free = v->raw_free;
    if (raw_total)   *raw_total = v->sb.raw_zone_blocks;
    if (shadow_free) *shadow_free = v->shadow_free;
    if (shadow_total) *shadow_total = v->sb.shadow_zone_blocks;
    pthread_mutex_unlock(&v->bitmap_mu);
    return 0;
}


/* Free blocks inside one zone. Called once per mount (and after fsck
 * rewrites the bitmap) to seed the per-zone counters that alloc_blocks
 * then maintains incrementally. */
static uint64_t zone_count_free(invfs_volume *v, uint64_t start, uint64_t len)
{
    /* Counted a block at a time, this is the whole bitmap: 4 calls per open and
     * one bit_get() per block -- measured 1.7 s on a 300 GB volume against
     * 43 ms on 2 GB, i.e. the open cost scaling with the volume rather than
     * with the work. The same count is done 8 blocks per iteration here, with
     * popcount on a whole byte; the result is identical (INVFS_ALLOW... no
     * behaviour change), the loop is 8x shorter and reads the bitmap
     * sequentially instead of touching one byte per block. */
    uint64_t i, free = 0, end = start + len;

    if (end > v->sb.total_blocks) end = v->sb.total_blocks;
    if (start >= end) return 0;

    i = start;
    while (i < end && (i & 7u)) {              /* head: partial first byte */
        if (!bit_get(v->bitmap, i)) free++;
        i++;
    }
    while (i + 8 <= end) {                     /* body: one byte, eight blocks */
        uint8_t byte = __atomic_load_n(&v->bitmap[i >> 3], __ATOMIC_RELAXED);
        free += 8u - (uint64_t)__builtin_popcount((unsigned)byte);
        i += 8;
    }
    while (i < end) {                          /* tail */
        if (!bit_get(v->bitmap, i)) free++;
        i++;
    }
    return free;
}

void alloc_state_reset(invfs_volume *v)
{
    pthread_mutex_lock(&v->bitmap_mu);
    v->raw_cursor    = v->sb.raw_zone_start;
    v->shadow_cursor = v->sb.shadow_zone_start;
    v->raw_free    = zone_count_free(v, v->sb.raw_zone_start,
                                    v->sb.raw_zone_blocks);
    v->shadow_free = zone_count_free(v, v->sb.shadow_zone_start,
                                    v->sb.shadow_zone_blocks);
    /* WP25: the dev0 tier arena (0 blocks on single-device volumes) */
    v->arena_cursor = v->arena_start;
    v->arena_free = v->arena_blocks
                  ? zone_count_free(v, v->arena_start, v->arena_blocks) : 0;
    v->arena_fail_run = 0;
    v->raw_fail_run = v->shadow_fail_run = 0;
    /* WP52 Bug: meta_free_blocks/meta_type_bitmap were declared and mutated
     * (v->meta_free_blocks -= n in alloc_blocks, extend_meta_extent) but
     * NEVER initialized or allocated anywhere in the tree. meta_free_blocks
     * therefore started at 0 and underflowed on the first META allocation
     * (observed 18446744073709238208); meta_type_bitmap stayed NULL, so the
     * per-block META/DATA classification was silently a no-op. The counter
     * has no consumer today, so the only visible effect was the absur+
     * value; initialize both here so the metadata-accounting fields mean
     * what their comments say. Initializing meta_free_blocks is also what
     * keeps the deferred flush watermark path (vol_should_flush) from a
     * bogus value once metadata accounting is ever wired into a decision. */
    {
        uint64_t meta_lo = (uint64_t)v->sb.metadata_zone_start;
        uint64_t meta_hi = meta_lo + v->sb.metadata_zone_blocks;
        if (meta_hi > v->sb.total_blocks) meta_hi = v->sb.total_blocks;
        if (!v->meta_type_bitmap && v->bitmap)
            v->meta_type_bitmap = (uint8_t *)calloc(
                1, (size_t)v->bitmap_blocks * INVFS_BLOCK_SIZE);
        v->meta_free_blocks = (meta_hi > meta_lo)
                            ? zone_count_free(v, meta_lo, meta_hi - meta_lo) : 0;
    }
    v->bm_lo = 1; v->bm_hi = 0;   /* on-disk bitmap matches memory */
    if (getenv("INVFS_DEBUG"))
        fprintf(stderr, "[alloc_state_reset] raw_free=%llu/%llu shadow_free=%llu/%llu\n",
                (unsigned long long)v->raw_free, (unsigned long long)v->sb.raw_zone_blocks,
                (unsigned long long)v->shadow_free, (unsigned long long)v->sb.shadow_zone_blocks);
    if (getenv("INVFS_DEBUG_FILE")) {
        FILE *df = fopen(getenv("INVFS_DEBUG_FILE"), "a");
        if (df) { fprintf(df, "[alloc_state_reset] raw_free=%llu/%llu shadow_free=%llu/%llu\n",
                    (unsigned long long)v->raw_free, (unsigned long long)v->sb.raw_zone_blocks,
                    (unsigned long long)v->shadow_free, (unsigned long long)v->sb.shadow_zone_blocks);
                  fclose(df); }
    }
    pthread_mutex_unlock(&v->bitmap_mu);
}

void vol_bg_abort(invfs_volume *v)
{
    if (v)
        __atomic_store_n(&v->bg_abort, 1, __ATOMIC_RELEASE);
}

void vol_bg_abort_clear(invfs_volume *v)
{
    if (v)
        __atomic_store_n(&v->bg_abort, 0, __ATOMIC_RELEASE);
}

int vol_fold_is_active(const invfs_volume *v)
{
    if (!v)
        return 0;
    return __atomic_load_n(&v->fold_active, __ATOMIC_ACQUIRE) != 0;
}

void vol_mem_stats(invfs_volume *v, invfs_mem_stats *out)
{
    invfs_mem_stats st;
    memset(&st, 0, sizeof st);
    if (!out) return;
    if (!v) {
        *out = st;
        return;
    }
    pthread_mutex_lock(&v->bitmap_mu);
    if (v->bitmap)
        st.bitmap_bytes += (size_t)v->bitmap_blocks * INVFS_BLOCK_SIZE;
    if (v->bm_dirty)
        st.bitmap_bytes += (size_t)v->bm_dirty_cap;
    pthread_mutex_unlock(&v->bitmap_mu);
    if (v->spn_bitmap)
        st.bitmap_bytes += (size_t)v->bitmap_blocks * INVFS_BLOCK_SIZE;
    if (v->seal_dirty)
        st.bitmap_bytes += (size_t)((v->sb.shadow_zone_blocks + 7) / 8);
    if (v->meta_type_bitmap)
        st.bitmap_bytes += (size_t)v->bitmap_blocks * INVFS_BLOCK_SIZE;

    pba_ref_lock();
    if (v->pba_ref && v->pba_ref_mask) {
        st.pba_ref_bytes = (v->pba_ref_mask + 1) * sizeof(*v->pba_ref);
        st.pba_ref_entries = v->pba_ref_n;
    }
    pthread_mutex_unlock(&g_pba_ref_mu);

    st.delta_idx_bytes = vol_delta_mem_bytes(v, &st.delta_entries);

    pthread_mutex_lock(&v->heat_mu);
    if (v->heat_tab && v->heat_tab_mask) {
        st.heat_tab_bytes = (v->heat_tab_mask + 1) * sizeof(*v->heat_tab);
        st.heat_entries = v->heat_tab_n;
    }
    pthread_mutex_unlock(&v->heat_mu);

    st.tier_bytes = v->tier_cap * sizeof(*v->tier) +
                    v->rawm_cap * sizeof(*v->rawm);
    st.cpack_map_bytes = cpack_map_cache_mem_bytes(v);

    st.other_meta_bytes += sizeof(*v);
    if (v->meta_mapper)
        st.other_meta_bytes += (size_t)INVFS_META_EXT_BLOCKS * INVFS_BLOCK_SIZE;
    st.other_meta_bytes += v->cap_pending * sizeof(*v->pending);
    st.other_meta_bytes += v->tz_cap * sizeof(*v->tz) +
                           v->bz_cap * sizeof(*v->bz);
    pthread_mutex_lock(&v->rc_mu);
    st.other_meta_bytes += v->rcache[0].len + v->rcache[1].len;
    pthread_mutex_unlock(&v->rc_mu);

    st.total_bytes = st.bitmap_bytes + st.pba_ref_bytes + st.delta_idx_bytes +
                     st.heat_tab_bytes + st.tier_bytes + st.cpack_map_bytes +
                     st.other_meta_bytes;
    *out = st;
}
