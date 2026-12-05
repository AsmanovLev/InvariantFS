/*
 * ntfs.c — the ntfs containerpack helper (InvariantFS WP16a/WP16b).
 *
 * Decomposes an NTFS filesystem image into per-file members: every
 * non-resident unnamed $DATA stream of a plain user file becomes one
 * member (idx = the MFT record number); everything else — boot sectors,
 * the whole $MFT (all FILE records, verbatim, fixup trailers included),
 * $Bitmap/$LogFile/$Boot/$BadClus/$Secure/$Upcase/$Extend payloads,
 * directory indexes, resident $DATA, file-content slack tails and all
 * unallocated clusters — lands in the recipe byte-exactly.
 *
 * Build:  cc -std=c11 -O2 -Wall -Wextra -Werror -o bin/ntfs ntfs.c
 * libc only; no third-party code.
 *
 * Commands (fixed argv, no shell; exit 0 = ok, 3 = decline this image,
 * 1 = hard error, 2 = usage):
 *   enumerate <in> <out>            "idx<TAB>sname<TAB>usize" per member
 *   extract   <in> <idx> <out>      member idx's logical content (usize B)
 *   extract_batch <in> <table> <dir> requested members, named by index
 *   strip     <in> <out>            the recipe (NTRC format, below)
 *   rebuild   <recipe> <dir> <out>  original image, bit-exact
 *   map       <in> <out> [recipe]   member map (MRMP, MRK2 or MRL2)
 *   estimate  <in>                  prints sum(member usize) + 64 MiB
 *
 * All commands stream: the image is never mapped or slurped; copies run
 * in <= 4 MiB windows (the ABI asks for <= 8 MiB).
 *
 * --------------------------------------------------------------------
 * SUPPORT MATRIX (v1)
 * --------------------------------------------------------------------
 *   bytes/sector            512 only            (others: DECLINE)
 *   sectors/cluster         1..128 power of two (else DECLINE)
 *   MFT record size         512..65536, multiple of the sector size
 *   $MFT $DATA              non-resident; reachable extent records are followed
 *   $DATA resident          content stays in the record -> recipe (never
 *                           a member)
 *   $DATA non-resident      member (idx = MFT record number, usize = the
 *                           attribute's real size)
 *   sparse $DATA            SUPPORTED: hole runs (LCN delta 0) extract as
 *                           zeros and have no disk bytes, so the map has
 *                           no entries for them
 *   hardlinks (n x $FILE_NAME) one member; sname = the best name,
 *                           Win32(1) > Win32&DOS(3) > POSIX(0) > DOS(2)
 *   directories             never members; their $INDEX_ROOT/$INDEX_
 *                           ALLOCATION bytes are recipe verbatim (the
 *                           pack never parses INDX blocks — it scans FILE
 *                           records instead of walking trees)
 *   system files            records 0..15 and any name starting with '$'
 *                           are never members (their non-resident streams
 *                           — $LogFile, $Bitmap, $Secure:$SDS, $BadClus:
 *                           $Bad, $Extend\$UsnJrnl:$J ... — are recipe)
 *   image size              <= 1 TiB (pack gate; engine walls below apply
 *                           first: dense content caps at the 64 MiB recipe
 *                           stream cap, sparse content at holes/RMC2, both
 *                           WP634's beat, not this pack's)
 *   members                 <= 1048576 and every idx <= 1048575 (FS ABI caps)
 *
 * --------------------------------------------------------------------
 * HONEST DECLINES (exit 3; the FS then stores the image generically)
 * --------------------------------------------------------------------
 *   - bad boot sector (magic/jump), sector size != 512, bad cluster
 *     factor, bad MFT record size, image > 1 TiB, truncated image
 *   - fixup (update-sequence-array) mismatch on any IN-USE FILE record
 *   - unresolved $MFT extents
 *   - an invalid unnamed $DATA runlist or LZNT1 stream
 *
 * Named streams, encrypted streams and unresolved attribute-list data
 * stay opaque in the recipe. LZNT1 is decoded for 64 KiB compression units
 * on 4 KiB clusters. Only a reproduced prefix that matches disk byte for
 * byte is replaced by a map entry. Any other stored bytes remain opaque.
 *   - two members whose content clusters overlap (corrupt image)
 *
 * An in-use record >= 16 with non-resident data but NO $FILE_NAME at all
 * is NOT a decline: its bytes are provably recipe (it simply never
 * becomes a member — a member needs a name to be useful). Records 12..15
 * on a fresh mkntfs image are exactly this shape (nameless, in use).
 *
 * --------------------------------------------------------------------
 * FIXUP HANDLING (why rebuild needs no fixup logic at all)
 * --------------------------------------------------------------------
 * NTFS protects every multi-sector record (FILE, INDX, RSTR/RCRD log
 * pages) with an update-sequence array: the last two bytes of each
 * sector are replaced on disk by a sequence number; the originals live
 * in the USA. The READ side here (parse for enumerate/extract/strip/
 * map/estimate) verifies each sector trailer against the USN and
 * restores the original bytes IN MEMORY before interpreting a record.
 * NOTHING is ever written back into an NTFS structure: the recipe stores
 * ON-DISK bytes verbatim, i.e. with the USN trailers already in place,
 * and rebuild splices those same bytes back at their original offsets —
 * the fixups are correct by construction. Member content clusters carry
 * no fixups: fixups exist only inside record structures ($MFT FILE
 * records, INDX index blocks, $LogFile pages), and every one of those
 * ranges is recipe, never a member. Hence rebuild is a pure byte splice
 * of recipe ranges and member payloads; it does not parse NTFS at all.
 *
 * --------------------------------------------------------------------
 * RECIPE FORMAT ("NTRC", pack-owned; the FS never parses it)
 * --------------------------------------------------------------------
 * All integers little-endian.
 *    0   4   "NTRC"
 *    4   4   u32 version (= 1)
 *    8   8   u64 image_size
 *   16   8   u64 recipe_blob_size (sum of the range lengths)
 *   24   4   u32 cluster_size       (informational)
 *   28   4   u32 mft_record_size    (informational)
 *   32   4   u32 n_members
 *   36   4   u32 n_recipe_ranges
 *   40  24   reserved (zero)
 *   64  ..   member table: n_members x
 *              { u32 idx, u32 nruns, u64 usize,
 *                nruns x { u64 lcn, u64 len_clusters, u64 content_off } }
 *              (non-sparse runs only; content_off counts the sparse
 *              holes too, so rebuild can slice the member file directly)
 *        ..   recipe range table: n_recipe_ranges x
 *              { u64 orig_off, u64 len }   (sorted, disjoint)
 *        ..   recipe blob: the concatenated original bytes of every
 *              recipe range, in range-table order
 *
 * member ranges (the map's MEMBER entries) are, per member, per
 * non-sparse run: orig_off = lcn*cs, src_off = content_off, len =
 * min(len_clusters*cs, usize - content_off) — the real-size clip means
 * the last cluster's slack tail is NOT member bytes; it is recipe like
 * any other non-content byte. Recipe ranges are the exact complement:
 * [0, image_size) minus all member ranges. Union = the whole image, no
 * overlaps (checked at build time; the FS re-validates the same
 * partition on the map).
 *
 * The map command renders the same partition as MRMP:
 *   [4B "MRMP"][u32 n] n x { u64 orig_off, u64 len, u8 kind
 *                            (0=RECIPE/1=MEMBER), u32 idx, u64 src_off }
 * RECIPE src_off = the range's offset inside the WHOLE NTRC file (the FS
 * stores the strip output as-is and reads RECIPE sources from it);
 * MEMBER src_off = content_off. strip and map run the same deterministic
 * builder over the same frozen input, so the layouts agree.
 *
 * Diagnostics: the ABI swallows stdout/stderr (except estimate's
 * stdout); NTFS_PACK_DEBUG=1 in the environment re-enables stderr
 * reasons for hand debugging.
 */
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

/* ADR-007: this file doubles as a .so plugin (lib<name>.so, built with
 * -fPIC -shared -DIVPACK_SHARED_LIB). The plugin glue below is compiled in
 * BOTH builds -- the CLI build simply never calls it, and main() is what
 * -DIVPACK_SHARED_LIB drops -- so the .so and the CLI can never drift apart.
 * The headers are declarations + macros only: no new dependencies, no -ldl,
 * and the pack still builds with plain `cc -std=c11 -Wall -Wextra -Werror`. */
#if __has_include("ivpack_api.h")
#include "ivpack_api.h"
#elif __has_include("../../../src/include/ivpack_api.h")
#include "../../../src/include/ivpack_api.h"
#endif
#if __has_include("ivpack_impl.h")
#include "ivpack_impl.h"
#elif __has_include("../../../src/include/ivpack_impl.h")
#include "../../../src/include/ivpack_impl.h"
#endif


#if __has_include("ivpack_lznt1.h")
#include "ivpack_lznt1.h"
#else
#include "../../../src/include/ivpack_lznt1.h"
#endif

#define EXIT_DECLINE 3

#define COPY_BUF_SZ   (4u << 20)     /* streaming window: <= 8 MiB (ABI) */
#define MAX_IMAGE     (1ull << 40)   /* WP640: pack gate at 1 TiB.
                       * The old 4 GiB read "u32-sized" but the NTRC
                       * format is already u64 where size matters
                       * (image_size, orig_off/len, usize, runs); u32
                       * counts only small domains (idx, nruns, table
                       * counts). The pack streams (COPY_BUF windows),
                       * so RAM does not grow with the image. Above 1 TiB
                       * the AST block_id wall binds (needs WP635/WP639
                       * wide ids); below it the engine walls bind first
                       * (recipe stream cap, no holes yet -- WP634). */
#define MAX_MEMBERS   1048576u       /* FS ABI: CPACK_MAX_MEMBERS */
#define MAX_IDX       1048575u       /* FS ABI: CPACK_MAX_IDX */
#define MAX_MAP_ENTS  (4u * MAX_MEMBERS + 4u)   /* FS ABI cap */
#define ESTIMATE_SLACK (64ull << 20) /* estimate = sum(usize) + 64 MiB */

/* attribute types */
#define AT_END        0xFFFFFFFFu
#define AT_STANDINFO  0x10u
#define AT_ATTRLIST   0x20u
#define AT_FILENAME   0x30u
#define AT_DATA       0x80u
#define AT_LOGGED     0x100u

/* attribute header flags */
#define AF_COMPRESSED 0x0001u
#define AF_ENCRYPTED  0x4000u
#define AF_SPARSE     0x8000u

/* FILE record flags */
#define FF_INUSE      0x0001u
#define FF_DIR        0x0002u

static int dbg;   /* NTFS_PACK_DEBUG */

#define DBG(...) do { if (dbg) fprintf(stderr, "ntfs: " __VA_ARGS__); } while (0)

/* ---- little-endian field reads (byte assembly: endian-safe, no
 * alignment assumptions) ---- */
static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wr64(uint8_t *p, uint64_t v)
{
    wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32));
}

/* ---- I/O helpers ---- */
static int pread_full(int fd, void *buf, size_t len, uint64_t off)
{
    uint8_t *b = (uint8_t *)buf;
    while (len) {
        ssize_t r = pread(fd, b, len, (off_t)off);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;   /* short read */
        b += r; len -= (size_t)r; off += (uint64_t)r;
    }
    return 0;
}

static int pwrite_full(int fd, const void *buf, size_t len, uint64_t off)
{
    const uint8_t *b = (const uint8_t *)buf;
    while (len) {
        ssize_t w = pwrite(fd, b, len, (off_t)off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        b += w; len -= (size_t)w; off += (uint64_t)w;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t len)
{
    const uint8_t *b = (const uint8_t *)buf;
    while (len) {
        ssize_t w = write(fd, b, len);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        b += w; len -= (size_t)w;
    }
    return 0;
}

/* ---- run lists ---- */
typedef struct {
    uint64_t lcn;            /* absolute LCN (meaningless when sparse) */
    uint64_t len;            /* run length in clusters */
    int      sparse;         /* LCN delta 0: a hole — content is zeros */
} run;

/* Parse a runlist from buf[off .. end). On success *runs_out/n_out are
 * malloc'd (empty runlist -> *runs_out NULL, n 0). Returns 0 or -1. */
static int runlist_parse(const uint8_t *buf, size_t off, size_t end,
                         run **runs_out, size_t *n_out)
{
    run *runs = NULL;
    size_t n = 0, cap = 0, pos = off;
    uint64_t lcn = 0;

    *runs_out = NULL;
    *n_out = 0;
    for (;;) {
        uint8_t h;
        uint64_t rlen = 0;
        int64_t dlcn = 0;
        size_t llen, olen, i;

        if (pos >= end) goto fail;               /* unterminated */
        h = buf[pos++];
        if (!h) break;                           /* terminator */
        llen = h & 0x0F;
        olen = h >> 4;
        if (!llen || llen > 8 || olen > 8) goto fail;
        if (pos + llen + olen > end) goto fail;
        for (i = 0; i < llen; i++)
            rlen |= (uint64_t)buf[pos + i] << (8 * i);
        pos += llen;
        for (i = 0; i < olen; i++)
            dlcn |= (int64_t)((uint64_t)buf[pos + i] << (8 * i));
        pos += olen;
        if (olen > 0 && olen < 8 && (buf[pos - 1] & 0x80)) /* sign-extend */
            dlcn -= (int64_t)(1ULL << (8 * olen));
        if (!rlen) goto fail;
        if (olen == 0) {
            /* sparse hole: the delta is absent (=0), the accumulator
             * stays at the previous LCN by the encoding's rules */
            if (n == cap) {
                size_t nc = cap ? cap * 2 : 8;
                run *nr = (run *)realloc(runs, nc * sizeof *nr);
                if (!nr) goto fail;
                runs = nr; cap = nc;
            }
            runs[n].lcn = lcn;   /* unused */
            runs[n].len = rlen;
            runs[n].sparse = 1;
            n++;
            continue;
        }
        if (dlcn < 0) {
            uint64_t delta = (uint64_t)(-(dlcn + 1)) + 1;
            if (delta > lcn) goto fail;
            lcn -= delta;
        } else {
            if ((uint64_t)dlcn > UINT64_MAX - lcn) goto fail;
            lcn += (uint64_t)dlcn;
        }
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 8;
            run *nr = (run *)realloc(runs, nc * sizeof *nr);
            if (!nr) goto fail;
            runs = nr; cap = nc;
        }
        runs[n].lcn = lcn;
        runs[n].len = rlen;
        runs[n].sparse = 0;
        n++;
        if (UINT64_MAX - lcn < rlen) goto fail;  /* lcn+len overflow */
    }
    *runs_out = runs;
    *n_out = n;
    return 0;
fail:
    free(runs);
    return -1;
}

/* ---- the parsed volume ---- */
typedef struct {
    uint32_t idx;            /* MFT record number */
    uint64_t usize;          /* $DATA real size */
    char    *name;           /* malloc'd UTF-8 basename (never NULL) */
    run     *runs;           /* non-resident $DATA runlist (holes incl.) */
    size_t   nruns;
    int      compressed;
} member;

typedef struct {
    int      fd;
    const ivpack_host_io *io;
    uint64_t file_size;      /* the image file's size */
    uint32_t bps;            /* bytes per sector (512 only) */
    uint64_t cs;             /* cluster size in bytes */
    uint64_t recsz;          /* MFT record size in bytes */
    uint64_t mft_lcn;
    run     *mft_runs;
    size_t   mft_nruns;
    uint64_t mft_real;       /* $MFT $DATA real size */
    uint64_t nrec;           /* mft_real / recsz */
    member  *mem;
    size_t   nmem;
    uint8_t *recbuf;         /* recsz scratch */
    uint8_t *mft_cache;      /* 1 MiB sequential MFT extent cache */
    uint64_t mft_cache_off;  /* disk offset of cached window */
    size_t   mft_cache_len;
} vol;

static void vol_close(vol *v)
{
    size_t i;
    if (v->fd >= 0) close(v->fd);
    free(v->mft_runs);
    for (i = 0; i < v->nmem; i++) {
        free(v->mem[i].name);
        free(v->mem[i].runs);
    }
    free(v->mem);
    free(v->recbuf);
    free(v->mft_cache);
    memset(v, 0, sizeof *v);
    v->fd = -1;
}

static int vol_pread(const vol *v, void *buf, size_t len, uint64_t off)
{
    if (off > v->file_size || len > v->file_size - off) return -1;
    if (v->io)
        return v->io->pread(v->io->user, buf, len, off) == (ssize_t)len ? 0 : -1;
    return pread_full(v->fd, buf, len, off);
}

/* Read MFT record rn and apply its fixup (verify USN, restore sector
 * tails in the buffer). Returns 1 ok, 0 = not a live FILE record (bad
 * magic), -1 = corrupt (decline-worthy). */
static int record_read(vol *v, uint64_t rn)
{
    uint64_t logical = rn * v->recsz;
    uint8_t *r = v->recbuf;
    uint16_t usa_off, usa_n, usn;
    size_t nsec, i, done = 0;

    while (done < v->recsz) {
        uint64_t off, vcn, within, pos = 0, run_bytes;
        size_t take = (size_t)(v->cs - (logical + done) % v->cs);
        size_t ri;
        if (take > v->recsz - done) take = (size_t)(v->recsz - done);
        vcn = (logical + done) / v->cs;
        within = (logical + done) % v->cs;
        run_bytes = 0;
        off = 0;
        for (ri = 0; ri < v->mft_nruns; ri++) {
            const run *mr = &v->mft_runs[ri];
            if (vcn - pos < mr->len) {
                if (mr->sparse || vcn - pos > UINT64_MAX - mr->lcn ||
                    mr->lcn + (vcn - pos) > (UINT64_MAX - within) / v->cs)
                    return -1;
                off = (mr->lcn + (vcn - pos)) * v->cs + within;
                run_bytes = (mr->len - (vcn - pos)) * v->cs - within;
                break;
            }
            pos += mr->len;
        }
        if (!run_bytes || off >= v->file_size) {
            DBG("record %llu: unreadable MFT extent\n", (unsigned long long)rn);
            return -1;
        }
        if (v->mft_cache && off >= v->mft_cache_off &&
            off - v->mft_cache_off < v->mft_cache_len &&
            take <= v->mft_cache_len - (size_t)(off - v->mft_cache_off)) {
            memcpy(r + done, v->mft_cache + (off - v->mft_cache_off), take);
        } else if (v->mft_cache && run_bytes >= take) {
            size_t cap = 1u << 20;
            size_t want = run_bytes < cap ? (size_t)run_bytes : cap;
            if (want > v->file_size - off) want = (size_t)(v->file_size - off);
            if (want < take) want = take;
            if (vol_pread(v, v->mft_cache, want, off) != 0) {
                DBG("record %llu: unreadable MFT extent\n", (unsigned long long)rn);
                return -1;
            }
            v->mft_cache_off = off;
            v->mft_cache_len = want;
            memcpy(r + done, v->mft_cache, take);
        } else if (vol_pread(v, r + done, take, off) != 0) {
            DBG("record %llu: unreadable MFT extent\n", (unsigned long long)rn);
            return -1;
        }
        done += take;
    }
    if (memcmp(r, "FILE", 4) != 0)
        return 0;                      /* BAAD/scratch: not a live record */
    usa_off = rd16(r + 4);
    usa_n = rd16(r + 6);
    nsec = (size_t)(v->recsz / v->bps);
    if ((size_t)usa_n != nsec + 1 ||
        (uint64_t)usa_off + (uint64_t)usa_n * 2 > v->recsz) {
        /* a FREE record with a stale/torn USA is just dead bytes (recipe);
         * in-use => the image is damaged */
        if (!(rd16(r + 22) & FF_INUSE)) return 0;
        DBG("record %llu: bad USA geometry (in use)\n",
            (unsigned long long)rn);
        return -1;
    }
    usn = rd16(r + usa_off);
    for (i = 0; i < nsec; i++) {
        size_t tail = (i + 1) * v->bps - 2;
        if (rd16(r + tail) != usn) {
            /* a stale trailer on a FREE record (a deleted file's record
             * keeps whatever bytes it died with on some media) is not
             * corruption the pack must prove against: the record's bytes
             * are recipe verbatim either way. In-use + bad fixup = the
             * image is damaged: decline. The flags word sits below the
             * first trailer, so the raw bytes are readable. */
            if (rd16(r + 22) & FF_INUSE) {
                DBG("record %llu: fixup mismatch sector %zu (in use)\n",
                    (unsigned long long)rn, i);
                return -1;
            }
            return 0;
        }
        r[tail] = r[usa_off + 2 + 2 * i];
        r[tail + 1] = r[usa_off + 3 + 2 * i];
    }
    return 1;
}

/* ---- attribute walking ---- */
typedef struct {
    const uint8_t *base;     /* attribute header start */
    uint32_t type;
    uint32_t len;            /* total attribute length */
    int      nonres;
    uint8_t  namelen;        /* in UTF-16 chars */
    uint16_t nameoff;
    uint16_t aflags;
} attr;

/* Advance *aoff to the next attribute; fills *a. Returns 1 ok, 0 = the
 * END marker, -1 = corrupt. recno is for diagnostics only. */
static uint64_t g_attr_rec;      /* current record, for DBG */
static int attr_next(const vol *v, uint32_t *aoff, attr *a)
{
    const uint8_t *r = v->recbuf;
    uint32_t o = *aoff;

    if ((uint64_t)o + 4 > v->recsz) goto bad;
    a->type = rd32(r + o);
    if (a->type == AT_END) return 0;   /* the END marker is 4 bytes only;
                                        * it may live in the record tail */
    if ((uint64_t)o + 16 > v->recsz) goto bad;
    a->base = r + o;
    a->len = rd32(r + o + 4);
    if (a->len < 16 || (uint64_t)o + a->len > v->recsz) goto bad;
    a->nonres = r[o + 8] ? 1 : 0;
    a->namelen = r[o + 9];
    a->nameoff = rd16(r + o + 10);
    a->aflags = rd16(r + o + 12);
    if ((uint32_t)a->nameoff + (uint32_t)a->namelen * 2 > a->len) goto bad;
    if (a->nonres) {
        if (a->len < 64) goto bad;
    } else {
        uint32_t clen;
        if (a->len < 24) goto bad;
        clen = rd32(r + o + 16);
        if ((uint64_t)rd16(r + o + 20) + clen > a->len) goto bad;
    }
    *aoff = o + a->len;
    return 1;
bad:
    DBG("record %llu: bad attribute bounds (off %u)\n",
        (unsigned long long)g_attr_rec, o);
    return -1;
}

/* UTF-16LE -> UTF-8 (BMP + surrogate pairs), sanitized for the member
 * table: bytes < 0x20, 0x7F and '\t' fold to '_' (the FS sanitizes to
 * [A-Za-z0-9._-] on top of this; the pack's own job is only to keep the
 * table line-shaped). Returns NULL on garbage. */
static char *name_utf8(const uint8_t *p, size_t nchars)
{
    size_t cap = nchars * 3 + 1, w = 0, i;
    char *s = (char *)malloc(cap);

    if (!s) return NULL;
    for (i = 0; i < nchars; i++) {
        uint32_t cp = rd16(p + 2 * i);
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            uint32_t lo;
            if (i + 1 >= nchars) { free(s); return NULL; }
            lo = rd16(p + 2 * i + 2);
            if (lo < 0xDC00 || lo > 0xDFFF) { free(s); return NULL; }
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            i++;
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            free(s); return NULL;              /* lone low surrogate */
        }
        if (cp < 0x20 || cp == 0x7F) cp = '_';
        if (cp < 0x80) {
            if (w + 1 >= cap) break;
            s[w++] = (char)cp;
        } else if (cp < 0x800) {
            if (w + 2 >= cap) break;
            s[w++] = (char)(0xC0 | (cp >> 6));
            s[w++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            if (w + 3 >= cap) break;
            s[w++] = (char)(0xE0 | (cp >> 12));
            s[w++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            s[w++] = (char)(0x80 | (cp & 0x3F));
        } else {
            /* cap is nchars*3+1: a 4-byte UTF-8 sequence comes from a
             * surrogate PAIR (2 chars -> 6 bytes of budget), so w+4
             * always fits; keep the guard for defense in depth */
            if (w + 4 >= cap) break;
            s[w++] = (char)(0xF0 | (cp >> 18));
            s[w++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            s[w++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            s[w++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    s[w] = 0;
    return s;
}

/* $FILE_NAME namespace preference: Win32(1) > Win32&DOS(3) > POSIX(0) >
 * DOS(2); lower score wins. */
static int ns_score(uint8_t ns)
{
    switch (ns) {
    case 1: return 0;
    case 3: return 1;
    case 0: return 2;
    default: return 3;   /* 2 = DOS, anything else: last */
    }
}

/* Add a member; 0 ok, -1 decline (caps). */
static int member_add(vol *v, uint32_t idx, uint64_t usize, char *name,
                      run *runs, size_t nruns, int compressed)
{
    member *nm;
    if (idx > MAX_IDX) {
        DBG("record %u: idx exceeds the FS ABI cap\n", idx);
        return -1;
    }
    if (v->nmem == MAX_MEMBERS) {
        DBG("member count exceeds the FS ABI cap\n");
        return -1;
    }
    nm = (member *)realloc(v->mem, (v->nmem + 1) * sizeof *nm);
    if (!nm) return -1;
    v->mem = nm;
    v->mem[v->nmem].idx = idx;
    v->mem[v->nmem].usize = usize;
    v->mem[v->nmem].name = name ? name : strdup("noname");
    v->mem[v->nmem].runs = runs;
    v->mem[v->nmem].nruns = nruns;
    v->mem[v->nmem].compressed = compressed;
    if (!v->mem[v->nmem].name) return -1;
    v->nmem++;
    return 0;
}

/* Read a resident or simply mapped attribute list. Unresolved metadata
 * leaves the entire stream in the recipe. */
static uint8_t *read_attr_list(const vol *v, const attr *a, size_t *size)
{
    uint8_t *buf;
    uint64_t len;

    if (!a->nonres) {
        *size = rd32(a->base + 16);
        buf = (uint8_t *)malloc(*size ? *size : 1);
        if (buf) memcpy(buf, a->base + rd16(a->base + 20), *size);
        return buf;
    }
    len = rd64(a->base + 48);
    if (rd64(a->base + 16) != 0 || !len || len > (16u << 20) ||
        rd64(a->base + 56) != len || a->aflags)
        return NULL;
    {
        run *runs = NULL;
        size_t n = 0, i;
        uint64_t done = 0;
        if (runlist_parse(a->base, rd16(a->base + 32), a->len, &runs, &n) != 0)
            return NULL;
        buf = (uint8_t *)malloc((size_t)len);
        if (!buf) { free(runs); return NULL; }
        for (i = 0; i < n && done < len; i++) {
            uint64_t avail;
            size_t take;
            if (runs[i].sparse || runs[i].lcn > UINT64_MAX / v->cs ||
                runs[i].len > UINT64_MAX / v->cs)
                break;
            avail = runs[i].len * v->cs;
            take = (size_t)(len - done < avail ? len - done : avail);
            if (vol_pread(v, buf + done, take, runs[i].lcn * v->cs) != 0)
                break;
            done += take;
        }
        free(runs);
        if (done != len) { free(buf); return NULL; }
    }
    *size = (size_t)len;
    return buf;
}

static int data_stream_info(const vol *v, const attr *a, uint64_t *len,
                            int *compressed)
{
    uint16_t comp_unit;
    if (!a->nonres || (a->aflags & AF_ENCRYPTED) || rd64(a->base + 16) != 0)
        return -1;
    *len = rd64(a->base + 48);
    comp_unit = rd16(a->base + 34);
    *compressed = !!(a->aflags & AF_COMPRESSED) && comp_unit > 0;
    if (*compressed && (v->cs != 4096 || comp_unit != 4 ||
                        rd64(a->base + 56) != *len))
        return -1;
    return 0;
}

/* Attribute-list entries bind a VCN, a record sequence and an attribute
 * instance. Join only a contiguous, fully resolved unnamed DATA stream. */
static int resolve_data_extents(const vol *v, uint64_t owner, const attr *list,
                                run **out, size_t *out_n, uint64_t *real,
                                int *compressed)
{
    const uint64_t ref_mask = (UINT64_C(1) << 48) - 1;
    uint64_t base_ref = owner | ((uint64_t)rd16(v->recbuf + 16) << 48);
    uint64_t next_vcn = 0;
    size_t len = 0, pos = 0, nruns = 0;
    uint8_t *data = read_attr_list(v, list, &len);
    uint8_t *record = (uint8_t *)malloc((size_t)v->recsz);
    run *runs = NULL;
    int rc = -1;
    vol view = *v;

    if (!data || !record) goto done;
    while (pos < len) {
        const uint8_t *e = data + pos;
        uint16_t elen, instance;
        uint64_t lowest, ref, rn, covered = 0, highest;
        uint32_t aoff;
        attr a;
        run *part = NULL, *grown;
        size_t n = 0, i;
        int arc;

        if (len - pos < 26) goto done;
        elen = rd16(e + 4);
        if (elen < 26 || elen > len - pos) goto done;
        pos += elen;
        if (rd32(e) != AT_DATA || e[6]) continue;
        lowest = rd64(e + 8);
        ref = rd64(e + 16);
        rn = ref & ref_mask;
        instance = rd16(e + 24);
        if (lowest != next_vcn || rn >= v->nrec) goto done;

        view = *v;
        view.mft_cache = NULL;
        view.recbuf = v->recbuf;
        if (rn != owner) {
            view.recbuf = record;
            /* The base MFT runlist bootstraps its own extensions. A record
             * must be reachable through extents already established. */
            if (owner == 0 && nruns) {
                view.mft_runs = runs;
                view.mft_nruns = nruns;
            }
            if (record_read(&view, rn) != 1 || !(rd16(record + 22) & FF_INUSE) ||
                rd64(record + 32) != base_ref)
                goto done;
        }
        if ((ref >> 48) != rd16(view.recbuf + 16)) goto done;
        aoff = rd16(view.recbuf + 20);
        while ((arc = attr_next(&view, &aoff, &a)) == 1)
            if (a.type == AT_DATA && !a.namelen && rd16(a.base + 14) == instance)
                break;
        if (arc != 1 || !a.nonres || rd64(a.base + 16) != lowest ||
            (a.aflags & AF_ENCRYPTED))
            goto done;
        if (!lowest) {
            if (data_stream_info(v, &a, real, compressed) != 0) goto done;
        } else if (*compressed ? !(a.aflags & AF_COMPRESSED)
                               : ((a.aflags & AF_COMPRESSED) && rd16(a.base + 34) > 0)) {
            goto done;
        }
        highest = rd64(a.base + 24);
        if (highest < lowest || highest == UINT64_MAX ||
            runlist_parse(a.base, rd16(a.base + 32), a.len, &part, &n) != 0)
            goto done;
        for (i = 0; i < n; i++) {
            if (part[i].len > highest + 1 - lowest - covered) break;
            covered += part[i].len;
        }
        if (i != n || covered != highest + 1 - lowest || n > MAX_MAP_ENTS - nruns) {
            free(part);
            goto done;
        }
        grown = (run *)realloc(runs, (nruns + n) * sizeof *runs);
        if (!grown) { free(part); goto done; }
        runs = grown;
        memcpy(runs + nruns, part, n * sizeof *runs);
        free(part);
        nruns += n;
        next_vcn = highest + 1;
    }
    if (!nruns) goto done;
    *out = runs;
    *out_n = nruns;
    runs = NULL;
    rc = 0;
done:
    free(runs);
    free(record);
    free(data);
    return rc;
}

/* Inspect one live FILE record; on decline return -1. */
static int record_scan(vol *v, uint64_t rn64)
{
    const uint8_t *r = v->recbuf;
    uint16_t flags = rd16(r + 22);
    uint32_t aoff;
    attr a, attrlist = {0};
    int arc;
    /* pass-1 collects */
    char *best = NULL;
    int best_score = 99;
    int have_name = 0, have_attrlist = 0, have_efs = 0;
    /* pass-2 collects */
    int n_undata = 0;              /* unnamed $DATA count */
    int undata_nonres = 0, compressed = 0;
    uint64_t undata_real = 0;
    run *undata_runs = NULL;
    size_t undata_nruns = 0;
    int rc = -1;

    g_attr_rec = rn64;
    if (!(flags & FF_INUSE)) return 0;               /* free record */
    if (rd64(r + 32) != 0) {
        DBG("record %llu: extension record (attribute extents)\n",
            (unsigned long long)rn64);
        return 0;       /* Extents of an opaque base stream stay in the recipe. */
    }

    /* pass 1: names, attribute lists, EFS */
    aoff = rd16(r + 20);
    while ((arc = attr_next(v, &aoff, &a)) == 1) {
        if (a.type == AT_ATTRLIST) {
            have_attrlist++;
            attrlist = a;
        } else if (a.type == AT_FILENAME && !a.nonres) {
            const uint8_t *c = a.base + rd16(a.base + 20);
            uint32_t clen = rd32(a.base + 16);
            uint8_t nl, ns;
            char *utf;
            if (clen < 66) {
                DBG("record %llu: $FILE_NAME content %u < 66\n",
                    (unsigned long long)rn64, clen);
                goto out;
            }
            nl = c[64];
            ns = c[65];
            if ((uint64_t)66 + (uint64_t)nl * 2 > clen) {
                DBG("record %llu: $FILE_NAME name overruns content\n",
                    (unsigned long long)rn64);
                goto out;
            }
            utf = name_utf8(c + 66, nl);
            if (!utf) {
                DBG("record %llu: $FILE_NAME not valid UTF-16\n",
                    (unsigned long long)rn64);
                goto out;
            }
            have_name = 1;
            if (ns_score(ns) < best_score) {
                free(best);
                best = utf;
                best_score = ns_score(ns);
            } else {
                free(utf);
            }
        } else if (a.type == AT_LOGGED && a.namelen == 4) {
            const uint8_t *n = a.base + a.nameoff;
            if (rd16(n) == '$' && rd16(n + 2) == 'E' &&
                rd16(n + 4) == 'F' && rd16(n + 6) == 'S')
                have_efs = 1;
        }
    }
    if (arc < 0) goto out;
    if (rn64 < 16 || (flags & FF_DIR) || !have_name || !best || best[0] == '$' ||
        have_efs) {
        rc = 0;
        goto out;
    }
    if (have_attrlist) {
        if (have_attrlist != 1 ||
            resolve_data_extents(v, rn64, &attrlist, &undata_runs,
                                 &undata_nruns, &undata_real, &compressed) != 0) {
            rc = 0;
            goto out;
        }
        undata_nonres = 1;
    } else {
        aoff = rd16(r + 20);
        while ((arc = attr_next(v, &aoff, &a)) == 1) {
            if (a.type != AT_DATA || a.namelen) continue;
            if (++n_undata > 1) goto out;
            if (!a.nonres) continue;
            if (data_stream_info(v, &a, &undata_real, &compressed) != 0) {
                rc = 0;
                goto out;
            }
            undata_nonres = 1;
            {
                uint16_t roff = rd16(a.base + 32);
                if ((uint32_t)roff >= a.len) goto out;
                if (runlist_parse(a.base, roff, a.len,
                                  &undata_runs, &undata_nruns) != 0) {
                    DBG("record %llu: bad runlist\n", (unsigned long long)rn64);
                    goto out;
                }
            }
        }
        if (arc < 0) goto out;
    }
    if (undata_nonres) {
        /* a plain user file with cluster-backed content: a member */
        uint64_t cover = 0;
        size_t i;
        for (i = 0; i < undata_nruns; i++) {
            if (UINT64_MAX - cover < undata_runs[i].len) goto out;
            cover += undata_runs[i].len;
            if (!undata_runs[i].sparse) {
                uint64_t b0 = undata_runs[i].lcn, b1;
                if (b0 > UINT64_MAX / v->cs) goto out;
                b1 = b0 + undata_runs[i].len;
                if (b1 < b0 || b1 > UINT64_MAX / v->cs) goto out;
                if (b1 * v->cs > v->file_size) {
                    DBG("record %llu: run past the image end\n",
                        (unsigned long long)rn64);
                    goto out;
                }
            }
        }
        if (cover > UINT64_MAX / v->cs || (cover && undata_real > cover * v->cs)) {
            DBG("record %llu: runlist cannot cover real size\n",
                (unsigned long long)rn64);
            goto out;
        }
        if (!cover && undata_real) goto out;
        if (member_add(v, (uint32_t)rn64, undata_real, best,
                       undata_runs, undata_nruns, compressed) != 0)
            goto out;
        best = NULL;             /* owned by the member now */
        undata_runs = NULL;
    }
    rc = 0;
out:
    free(best);
    free(undata_runs);
    return rc;
}

/* Full image parse: boot sector, record 0 ($MFT runlist), every FILE
 * record. Returns 0 ok; the member list is in v. */
static int vol_parse(vol *v)
{
    uint8_t bs[512];
    uint64_t rn;
    int8_t rec_shift;
    uint32_t spc;

    /* boot sector */
    if (vol_pread(v, bs, sizeof bs, 0) != 0) {
        DBG("short boot sector\n");
        return -1;
    }
    if (memcmp(bs + 3, "NTFS    ", 8) != 0) {
        DBG("bad magic\n");
        return -1;
    }
    v->bps = rd16(bs + 11);
    if (v->bps != 512) {
        DBG("bytes/sector %u: v1 supports 512 only\n", v->bps);
        return -1;
    }
    spc = bs[13];
    if (!spc || (spc & (spc - 1)) || spc > 128) {
        DBG("sectors/cluster %u: not a small power of two\n", spc);
        return -1;
    }
    v->cs = (uint64_t)v->bps * spc;
    v->mft_lcn = rd64(bs + 48);
    rec_shift = (int8_t)bs[64];
    if (rec_shift > 0)
        v->recsz = (uint64_t)rec_shift * v->cs;
    else if (rec_shift < 0 && rec_shift > -31)
        v->recsz = 1ull << (-rec_shift);
    else {
        DBG("bad MFT record shift %d\n", rec_shift);
        return -1;
    }
    if (v->recsz < 512 || v->recsz > 65536 || v->recsz % v->bps) {
        DBG("MFT record size %llu unsupported\n",
            (unsigned long long)v->recsz);
        return -1;
    }
    if (v->mft_lcn > UINT64_MAX / v->cs ||
        v->mft_lcn * v->cs + v->recsz > v->file_size) {
        DBG("MFT LCN past the image end\n");
        return -1;
    }
    v->recbuf = (uint8_t *)malloc((size_t)v->recsz);
    if (!v->recbuf) return -1;

    /* record 0 ($MFT): the runlist that maps every other record */
    if (vol_pread(v, v->recbuf, (size_t)v->recsz,
                   v->mft_lcn * v->cs) != 0) {
        DBG("record 0 unreadable\n");
        return -1;
    }
    if (memcmp(v->recbuf, "FILE", 4) != 0) {
        DBG("record 0 is not a FILE record\n");
        return -1;
    }
    {
        /* fixup on record 0 (same rules as record_read) */
        uint16_t usa_off = rd16(v->recbuf + 4), usa_n = rd16(v->recbuf + 6);
        size_t nsec = (size_t)(v->recsz / v->bps), i;
        uint16_t usn;
        if ((size_t)usa_n != nsec + 1 ||
            (uint64_t)usa_off + (uint64_t)usa_n * 2 > v->recsz) {
            DBG("record 0: bad USA\n");
            return -1;
        }
        usn = rd16(v->recbuf + usa_off);
        for (i = 0; i < nsec; i++) {
            size_t tail = (i + 1) * v->bps - 2;
            if (rd16(v->recbuf + tail) != usn) {
                DBG("record 0: fixup mismatch\n");
                return -1;
            }
            v->recbuf[tail] = v->recbuf[usa_off + 2 + 2 * i];
            v->recbuf[tail + 1] = v->recbuf[usa_off + 3 + 2 * i];
        }
    }
    {
        uint32_t aoff = rd16(v->recbuf + 20);
        attr a, list = {0};
        int arc, found = 0, extensions = 0;
        while ((arc = attr_next(v, &aoff, &a)) == 1) {
            if (a.type == AT_ATTRLIST) {
                if (list.base) return -1;
                list = a;
            }
            if (a.type != AT_DATA || a.namelen) continue;
            if (!a.nonres || a.aflags & (AF_COMPRESSED | AF_ENCRYPTED))
                return -1;
            if (rd64(a.base + 16) != 0) {
                extensions = 1;
                continue;
            }
            if (found) return -1;
            found = 1;
            v->mft_real = rd64(a.base + 48);
            if (v->mft_real < v->recsz || v->mft_real > v->file_size ||
                runlist_parse(a.base, rd16(a.base + 32), a.len,
                              &v->mft_runs, &v->mft_nruns) != 0)
                return -1;
        }
        if (arc < 0 || !found || (extensions && !list.base)) return -1;
        v->nrec = v->mft_real / v->recsz;
        if (list.base) {
            run *resolved = NULL;
            size_t resolved_n = 0;
            uint64_t real = 0;
            int compressed = 0;
            if (resolve_data_extents(v, 0, &list, &resolved, &resolved_n,
                                     &real, &compressed) != 0 ||
                compressed || real != v->mft_real) {
                free(resolved);
                DBG("cannot resolve the MFT attribute list\n");
                return -1;
            }
            free(v->mft_runs);
            v->mft_runs = resolved;
            v->mft_nruns = resolved_n;
        }
    }
    {
        uint64_t cover = 0;
        size_t i;
        for (i = 0; i < v->mft_nruns; i++) {
            if (v->mft_runs[i].sparse) {
                DBG("$MFT is sparse: impossible\n");
                return -1;
            }
            if (UINT64_MAX - cover < v->mft_runs[i].len) return -1;
            cover += v->mft_runs[i].len;
            if (v->mft_runs[i].lcn > UINT64_MAX / v->cs ||
                v->mft_runs[i].len > UINT64_MAX / v->cs - v->mft_runs[i].lcn)
                return -1;
            if ((v->mft_runs[i].lcn + v->mft_runs[i].len) * v->cs >
                v->file_size) {
                DBG("$MFT run past the image end\n");
                return -1;
            }
        }
        if (!cover || cover > UINT64_MAX / v->cs ||
            v->mft_real > cover * v->cs) {
            DBG("$MFT runlist cannot cover its real size\n");
            return -1;
        }
    }
    /* every FILE record */
    v->mft_cache = (uint8_t *)malloc(1u << 20);
    for (rn = 0; rn < v->nrec; rn++) {
        int rrc = record_read(v, rn);
        if (rrc < 0) {
            DBG("record %llu: unreadable/corrupt\n", (unsigned long long)rn);
            return -1;
        }
        if (rrc == 0) continue;         /* not a live FILE record */
        if (record_scan(v, rn) != 0) return -1;
    }
    return 0;
}

static int vol_open(const char *path, const ivpack_host_io *io, vol *v)
{
    memset(v, 0, sizeof *v);
    v->fd = -1;
    if (io && io->pread && io->size) {
        v->io = io;
        v->file_size = io->size;
    } else {
        struct stat st;
        if (!path) return -1;
        v->fd = open(path, O_RDONLY);
        if (v->fd < 0) return -1;
        if (fstat(v->fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
            vol_close(v);
            return -1;
        }
        v->file_size = (uint64_t)st.st_size;
    }
    if (v->file_size < 1024 || v->file_size > MAX_IMAGE || vol_parse(v) != 0) {
        vol_close(v);
        return -1;
    }
    return 0;
}

static int member_find(const vol *v, uint32_t idx)
{
    size_t lo = 0, hi = v->nmem;
    while (lo < hi) {                   /* members are idx-ascending */
        size_t mid = (lo + hi) / 2;
        if (v->mem[mid].idx == idx) return (int)mid;
        if (v->mem[mid].idx < idx) lo = mid + 1; else hi = mid;
    }
    return -1;
}

/* ---- the disk-range partition (member ranges + recipe complement) ---- */
typedef struct {
    uint64_t off, len;
    uint32_t idx;        /* member idx (MEMBER) or 0 (RECIPE) */
    uint64_t src_off;    /* MEMBER: content offset in the member */
    uint32_t raw_len;
    uint16_t encoded_off;
    uint8_t  engine;     /* LZNT1: 0 = Windows STD, 1 = ntfs-3g 0x1e35a7bd */
    uint8_t  pad64;      /* 1 = zero-pad raw_len to 64 KiB unit before LZNT1 */
    uint8_t  kind;       /* 0 = RECIPE, 1 = MEMBER, 5 = LZNT1 */
} range;

typedef struct {
    range  *r;
    size_t  n, cap;
    uint64_t recipe_blob_size;
    int lznt1;
    int zeros;
} partition;

static int part_push_range(partition *p, const range *r)
{
    range *nr;
    if (!r->len) return 0;
    if (r->kind == 1 && p->n && p->r[p->n - 1].kind == 1 &&
        p->r[p->n - 1].idx == r->idx &&
        p->r[p->n - 1].off + p->r[p->n - 1].len == r->off &&
        p->r[p->n - 1].src_off + p->r[p->n - 1].len == r->src_off) {
        p->r[p->n - 1].len += r->len;
        return 0;
    }
    if (p->n == MAX_MAP_ENTS) return -1;
    if (p->n == p->cap) {
        size_t nc = p->cap ? p->cap * 2 : 64;
        nr = (range *)realloc(p->r, nc * sizeof *nr);
        if (!nr) return -1;
        p->r = nr;
        p->cap = nc;
    }
    p->r[p->n++] = *r;
    return 0;
}

static int part_push(partition *p, uint64_t off, uint64_t len,
                     uint8_t kind, uint32_t idx, uint64_t src_off)
{
    range r;
    memset(&r, 0, sizeof r);
    r.off = off;
    r.len = len;
    r.kind = kind;
    r.idx = idx;
    r.src_off = src_off;
    return part_push_range(p, &r);
}

/* Walk the VCN stream in 64 KiB units. A compressed unit has allocated
 * clusters at the start and sparse clusters after them. Fragmented
 * allocated runs are reassembled in VCN order before decoding. */
static int compressed_member(const vol *v, const member *m, partition *p, int fd)
{
    uint8_t disk[INVFS_LZNT1_UNIT], raw[INVFS_LZNT1_UNIT];
    uint8_t encoded[INVFS_LZNT1_BOUND];
    size_t ri = 0;
    uint64_t used = 0, off = 0;
    while (off < m->usize) {
        struct { uint64_t off; size_t len; } ext[16];
        size_t count = 0, storage = 0, logical = 0, i;
        size_t want = m->usize - off < sizeof raw ? (size_t)(m->usize - off) : sizeof raw;
        size_t target = (want + 4095u) & ~(size_t)4095u;
        size_t prefix = 0;
        unsigned kind = 0;
        uint8_t eng_used = 0, pad_used = 0;
        int sparse = 0;
        while (logical < sizeof raw && ri < m->nruns) {
            const run *r = &m->runs[ri];
            uint64_t avail = r->len - used;
            size_t clusters = (sizeof raw - logical) / 4096u;
            size_t bytes;
            if (avail < clusters) clusters = (size_t)avail;
            bytes = clusters * 4096u;
            if (r->sparse) {
                sparse = 1;
            } else {
                if (sparse || count == sizeof ext / sizeof ext[0]) return -1;
                ext[count].off = (r->lcn + used) * 4096u;
                ext[count++].len = bytes;
                storage += bytes;
            }
            logical += bytes;
            used += clusters;
            if (used == r->len) { ri++; used = 0; }
        }
        if (logical < target) return -1;
        if (!storage) {
            memset(raw, 0, want);
        } else if (storage >= target) {
            kind = 1;
            prefix = want;
            if (fd >= 0) {
                size_t got = 0;
                for (i = 0; i < count && got < want; i++) {
                    size_t take = ext[i].len < want - got ? ext[i].len : want - got;
                    if (vol_pread(v, raw + got, take, ext[i].off) != 0)
                        return -1;
                    got += take;
                }
            }
        } else {
            size_t got = 0;
            for (i = 0; i < count; i++) {
                if (vol_pread(v, disk + got, ext[i].len, ext[i].off) != 0)
                    return -1;
                got += ext[i].len;
            }
            if (invfs_lznt1_decode(disk, storage, raw, want) != 0) return -1;
        }
        if (fd >= 0 && write_full(fd, raw, want) != 0) return -1;
        if (p && storage && storage < target) {
            unsigned pad, max_pad = want < sizeof raw ? 1u : 0u;
            if (max_pad) memset(raw + want, 0, sizeof raw - want);
            for (pad = 0; pad <= max_pad && kind != 5; pad++) {
                size_t in_len = pad ? sizeof raw : want;
                unsigned eng;
                for (eng = 0; eng <= 1; eng++) {
                    size_t enc_len = invfs_lznt1_encode_ex(raw, in_len, encoded,
                                                           sizeof encoded, eng);
                    if (enc_len && enc_len <= storage &&
                        !memcmp(encoded, disk, enc_len)) {
                        kind = 5;
                        prefix = enc_len;
                        eng_used = (uint8_t)eng;
                        pad_used = (uint8_t)pad;
                        break;
                    }
                }
            }
        }
        for (i = 0, logical = 0; p && i < count && logical < prefix; i++) {
            size_t len = ext[i].len < prefix - logical ? ext[i].len : prefix - logical;
            uint64_t src = kind == 5 ? off : off + logical;
            if (part_push(p, ext[i].off, len, (uint8_t)kind, m->idx, src) != 0)
                return -1;
            if (kind == 5) {
                p->r[p->n-1].raw_len = (uint32_t)want;
                p->r[p->n-1].encoded_off = (uint16_t)logical;
                p->r[p->n-1].engine = eng_used;
                p->r[p->n-1].pad64 = pad_used;
            }
            logical += len;
        }
        off += want;
    }
    return 0;
}

/* Split verified zero windows from opaque recipe bytes. If a very
 * fragmented image fills the map budget, keep its original recipe layout. */
static int part_elide_zeros(const vol *v, partition *p)
{
    enum { WINDOW = 1u << 20 };
    static const uint8_t zeros[WINDOW];
    uint8_t *buf = (uint8_t *)malloc(WINDOW);
    partition q = {0};
    size_t i;
    int rc = 0;

    if (!buf) return 0;
    q.lznt1 = p->lznt1;
    for (i = 0; i < p->n; i++) {
        const range *r = &p->r[i];
        uint64_t pos = r->off, end = pos + r->len;
        if (r->kind != 0) {
            if (part_push(&q, pos, r->len, r->kind, r->idx, r->src_off) != 0)
                goto done;
            q.r[q.n-1] = *r;
            continue;
        }
        while (pos < end) {
            size_t take = WINDOW - (size_t)(pos % WINDOW);
            uint8_t kind;
            if (take > end - pos) take = (size_t)(end - pos);
            if (vol_pread(v, buf, take, pos) != 0) { rc = -1; goto done; }
            kind = memcmp(buf, zeros, take) == 0 ? 3 : 0;
            if (q.n && q.r[q.n-1].kind == kind)
                q.r[q.n-1].len += take;
            else if (part_push(&q, pos, take, kind, 0, 0) != 0)
                goto done;
            q.zeros |= kind == 3;
            pos += take;
        }
    }
    if (q.zeros) {
        free(p->r);
        *p = q;
        q.r = NULL;
    }
done:
    free(q.r);
    free(buf);
    return rc;
}

static int range_cmp(const void *a, const void *b)
{
    uint64_t x = ((const range *)a)->off, y = ((const range *)b)->off;
    return x < y ? -1 : x > y;
}

/* Build the exact partition of [0, file_size): one MEMBER range per
 * non-sparse member run (clipped at usize), RECIPE ranges = the sorted
 * complement. Returns 0; -1 = overlapping member ranges (corrupt) or
 * the map entry cap exceeded. */
static int part_build(const vol *v, partition *p)
{
    size_t i, j;
    uint64_t pos = 0;

    memset(p, 0, sizeof *p);
    for (i = 0; i < v->nmem; i++) {
        const member *m = &v->mem[i];
        uint64_t coff = 0;
        if (m->compressed) {
            p->lznt1 = 1;
            if (compressed_member(v, m, p, -1) != 0) goto fail;
            continue;
        }
        for (j = 0; j < m->nruns; j++) {
            const run *rn = &m->runs[j];
            uint64_t bytes;
            if (rn->len > UINT64_MAX / v->cs) goto fail;
            bytes = rn->len * v->cs;
            if (!rn->sparse && coff < m->usize) {
                uint64_t slice = bytes;
                if (slice > m->usize - coff) slice = m->usize - coff;
                if (slice && rn->lcn <= UINT64_MAX / v->cs &&
                    rn->lcn * v->cs <= v->file_size &&
                    slice <= v->file_size - rn->lcn * v->cs) {
                    if (part_push(p, rn->lcn * v->cs, slice, 1,
                                  m->idx, coff) != 0)
                        goto fail;
                } else if (slice) {
                    goto fail;          /* run outside the image */
                }
            }
            if (UINT64_MAX - coff < bytes) goto fail;
            coff += bytes;
        }
    }
    /* complement: sort the member ranges, verify disjoint, coalesce adjacent
     * raw member runs (e.g. consecutive uncompressed 64 KiB CUs), fill gaps */
    if (p->n) {
        size_t w = 1;
        qsort(p->r, p->n, sizeof *p->r, range_cmp);
        for (i = 1; i < p->n; i++) {
            if (p->r[i].off < p->r[w - 1].off + p->r[w - 1].len)
                goto fail;              /* overlapping members: corrupt */
            if (p->r[i].kind == 1 && p->r[w - 1].kind == 1 &&
                p->r[i].idx == p->r[w - 1].idx &&
                p->r[w - 1].off + p->r[w - 1].len == p->r[i].off &&
                p->r[w - 1].src_off + p->r[w - 1].len == p->r[i].src_off) {
                p->r[w - 1].len += p->r[i].len;
            } else {
                p->r[w++] = p->r[i];
            }
        }
        p->n = w;
    }
    {
        size_t nmem_ranges = p->n;
        uint64_t rpos = 0;
        /* weave the recipe gaps in (the member ranges are already
         * sorted; recipe ranges come out sorted too) */
        partition tmp = *p;
        range *mem_ranges = tmp.r;
        p->r = NULL; p->n = 0; p->cap = 0;
        for (i = 0; i < nmem_ranges; i++) {
            if (mem_ranges[i].off > rpos) {
                if (part_push(p, rpos, mem_ranges[i].off - rpos,
                              0, 0, 0) != 0) {
                    free(mem_ranges);
                    goto fail;
                }
            }
            rpos = mem_ranges[i].off + mem_ranges[i].len;
            if (part_push_range(p, &mem_ranges[i]) != 0) {
                free(mem_ranges);
                goto fail;
            }
        }
        if (rpos < v->file_size)
            if (part_push(p, rpos, v->file_size - rpos, 0, 0, 0) != 0) {
                free(mem_ranges);
                goto fail;
            }
        free(mem_ranges);
    }
    if (part_elide_zeros(v, p) != 0) goto fail;
    /* the partition is sorted and disjoint by construction; assign the
     * recipe blob offsets (blob = recipe ranges concatenated in order) */
    pos = 0;
    for (i = 0; i < p->n; i++) {
        if (p->r[i].kind == 0) {
            p->r[i].src_off = pos;
            if (UINT64_MAX - pos < p->r[i].len) goto fail;
            pos += p->r[i].len;
        }
    }
    p->recipe_blob_size = pos;
    return 0;
fail:
    free(p->r);
    memset(p, 0, sizeof *p);
    return -1;
}

/* ---- commands ---- */

static int cmd_enumerate(const char *in, const char *out,
                         const ivpack_host_io *io)
{
    vol v;
    FILE *f;
    size_t i;
    int rc = EXIT_DECLINE;

    if (vol_open(in, io, &v) != 0) return EXIT_DECLINE;
    f = fopen(out, "w");
    if (!f) { vol_close(&v); return 1; }
    for (i = 0; i < v.nmem; i++) {
        if (fprintf(f, "%u\t%s\t%llu\n", v.mem[i].idx, v.mem[i].name,
                    (unsigned long long)v.mem[i].usize) < 0) {
            fclose(f);
            vol_close(&v);
            return 1;
        }
    }
    if (fclose(f) != 0) { vol_close(&v); return 1; }
    rc = 0;
    vol_close(&v);
    return rc;
}

static int extract_member(const vol *v, const member *m, int fd, uint8_t *buf)
{
    uint64_t remaining = m->usize;
    size_t j;

    if (m->compressed) return compressed_member(v, m, NULL, fd) != 0;
    for (j = 0; j < m->nruns && remaining; j++) {
        const run *rn = &m->runs[j];
        uint64_t slice = rn->len * v->cs;
        uint64_t done = 0;
        if (slice > remaining) slice = remaining;
        while (done < slice) {
            size_t want = slice - done > COPY_BUF_SZ ? COPY_BUF_SZ
                                                     : (size_t)(slice - done);
            if (rn->sparse)
                memset(buf, 0, want);
            else if (vol_pread(v, buf, want, rn->lcn * v->cs + done) != 0)
                return 1;
            if (write_full(fd, buf, want) != 0) return 1;
            done += want;
        }
        remaining -= slice;
    }
    return remaining ? EXIT_DECLINE : 0;
}

static int cmd_extract(const char *in, const char *idx_s, const char *out,
                       const ivpack_host_io *io)
{
    vol v;
    char *end;
    unsigned long idx;
    int mi, fd, rc = EXIT_DECLINE;
    uint8_t *buf;

    errno = 0;
    idx = strtoul(idx_s, &end, 10);
    if (errno || end == idx_s || *end || idx > MAX_IDX) return EXIT_DECLINE;
    if (vol_open(in, io, &v) != 0) return EXIT_DECLINE;
    mi = member_find(&v, (uint32_t)idx);
    if (mi < 0) goto out;
    rc = 1;
    buf = (uint8_t *)malloc(COPY_BUF_SZ);
    if (!buf) goto out;
    fd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        rc = extract_member(&v, &v.mem[mi], fd, buf);
        if (close(fd) != 0) rc = 1;
    }
    free(buf);
out:
    vol_close(&v);
    return rc;
}

/* Parse the volume once for the requested slice of the enumeration table. */
static int cmd_extract_batch(const char *in, const char *table, const char *out,
                             const ivpack_host_io *io)
{
    vol v;
    FILE *rows = NULL;
    int dirfd = -1, rc = 1;
    uint8_t *buf = NULL, *seen = NULL;
    char line[2048];

    if (vol_open(in, io, &v) != 0) return EXIT_DECLINE;
    rows = fopen(table, "r");
    dirfd = open(out, O_RDONLY | O_DIRECTORY);
    buf = (uint8_t *)malloc(COPY_BUF_SZ);
    seen = (uint8_t *)calloc(v.nmem ? v.nmem : 1, 1);
    if (!rows || dirfd < 0 || !buf || !seen) goto done;
    while (fgets(line, sizeof line, rows)) {
        char *end, file[16], expected[sizeof line];
        unsigned long idx;
        int mi, fd, n, copy_rc;
        const member *m;

        errno = 0;
        idx = strtoul(line, &end, 10);
        if (errno || end == line || *end != '\t' || idx > MAX_IDX) goto done;
        mi = member_find(&v, (uint32_t)idx);
        if (mi < 0 || seen[mi]) goto done;
        m = &v.mem[mi];
        n = snprintf(expected, sizeof expected, "%u\t%s\t%" PRIu64 "\n",
                     m->idx, m->name, m->usize);
        if (n < 0 || (size_t)n >= sizeof expected || strcmp(expected, line))
            goto done;
        seen[mi] = 1;
        snprintf(file, sizeof file, "%u", m->idx);
        fd = openat(dirfd, file, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
        if (fd < 0) goto done;
        copy_rc = extract_member(&v, m, fd, buf);
        if (close(fd) != 0 || copy_rc != 0) goto done;
    }
    if (!ferror(rows)) rc = 0;
done:
    if (rows) fclose(rows);
    if (dirfd >= 0) close(dirfd);
    free(buf);
    free(seen);
    vol_close(&v);
    return rc;
}

/* Offset of the blob section inside the NTRC recipe file: 64-byte header
 * + member table (16 B + 24 B per non-sparse run) + range table (16 B per
 * recipe range). strip and map MUST agree on it: the FS stores the strip
 * output whole and reads RECIPE map sources at src_off inside that whole
 * file, so map's RECIPE src_off = ntrc_blob_off + the range's cumulative
 * blob offset. */
static uint64_t ntrc_blob_off(const vol *v, const partition *p)
{
    uint64_t off = 64;
    size_t i, j;
    if (p->lznt1 || p->zeros) return off + 40 * (uint64_t)p->n;
    for (i = 0; i < v->nmem; i++) {
        off += 16;
        for (j = 0; j < v->mem[i].nruns; j++)
            if (!v->mem[i].runs[j].sparse) off += 24;
    }
    for (i = 0; i < p->n; i++)
        if (p->r[i].kind == 0) off += 16;
    return off;
}

/* Version 2 uses the same range encoding as the v2 seekable map. */
static void encode_range(uint8_t e[40], const range *r, uint64_t blob_base)
{
    memset(e, 0, 40);
    wr64(e, r->off);
    wr64(e + 8, r->len);
    e[16] = r->kind;
    wr32(e + 17, r->idx);
    wr64(e + 21, r->src_off + (r->kind == 0 ? blob_base : 0));
    wr32(e + 29, r->raw_len);
    e[33] = r->engine;
    e[34] = (uint8_t)r->encoded_off;
    e[35] = (uint8_t)(r->encoded_off >> 8);
    e[37] = r->pad64;
}

/* Write the NTRC header + tables; returns the blob offset. */
static int strip_write_tables(int ofd, const vol *v, const partition *p,
                              uint64_t *blob_off_out)
{
    uint8_t hdr[64];
    uint64_t blob_off;
    size_t i, j;

    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, "NTRC", 4);
    wr32(hdr + 4, p->lznt1 || p->zeros ? 2 : 1);
    wr64(hdr + 8, v->file_size);
    wr64(hdr + 16, p->recipe_blob_size);
    wr32(hdr + 24, (uint32_t)v->cs);
    wr32(hdr + 28, (uint32_t)v->recsz);
    wr32(hdr + 32, (uint32_t)v->nmem);
    wr32(hdr + 36, (uint32_t)0);                   /* n_ranges: patched */
    /* count recipe ranges */
    {
        uint32_t nrec_ranges = 0;
        for (i = 0; i < p->n; i++)
            if (p->r[i].kind == 0) nrec_ranges++;
        wr32(hdr + 36, nrec_ranges);
    }
    if (p->lznt1 || p->zeros) {
        wr32(hdr + 36, (uint32_t)p->n);
        wr32(hdr + 40, (uint32_t)p->lznt1);
    }
    if (write_full(ofd, hdr, sizeof hdr) != 0) return -1;
    if (p->lznt1 || p->zeros) {
        blob_off = ntrc_blob_off(v, p);
        for (i = 0; i < p->n; i++) {
            uint8_t e[40];
            encode_range(e, &p->r[i], blob_off);
            if (write_full(ofd, e, sizeof e) != 0) return -1;
        }
        *blob_off_out = blob_off;
        return 0;
    }
    blob_off = sizeof hdr;
    for (i = 0; i < v->nmem; i++) {
        const member *m = &v->mem[i];
        uint8_t rec[16];
        uint64_t coff = 0;
        uint32_t nreal = 0;
        for (j = 0; j < m->nruns; j++)
            if (!m->runs[j].sparse) nreal++;
        wr32(rec, m->idx);
        wr32(rec + 4, nreal);
        wr64(rec + 8, m->usize);
        if (write_full(ofd, rec, sizeof rec) != 0) return -1;
        blob_off += sizeof rec;
        for (j = 0; j < m->nruns; j++) {
            uint8_t rb[24];
            uint64_t bytes = m->runs[j].len * v->cs;
            if (!m->runs[j].sparse) {
                wr64(rb, m->runs[j].lcn);
                wr64(rb + 8, m->runs[j].len);
                wr64(rb + 16, coff);
                if (write_full(ofd, rb, sizeof rb) != 0) return -1;
                blob_off += sizeof rb;
            }
            coff += bytes;
        }
    }
    for (i = 0; i < p->n; i++) {
        if (p->r[i].kind == 0) {
            uint8_t rb[16];
            wr64(rb, p->r[i].off);
            wr64(rb + 8, p->r[i].len);
            if (write_full(ofd, rb, sizeof rb) != 0) return -1;
            blob_off += sizeof rb;
        }
    }
    *blob_off_out = blob_off;
    return 0;
}

static int cmd_strip(const char *in, const char *out,
                     const ivpack_host_io *io)
{
    vol v;
    partition p;
    int ofd = -1, rc = EXIT_DECLINE;
    uint8_t *buf = NULL;
    uint64_t blob_off = 0;
    size_t i;

    if (vol_open(in, io, &v) != 0) return EXIT_DECLINE;
    if (part_build(&v, &p) != 0) {
        DBG("strip: cannot partition the image\n");
        vol_close(&v);
        return EXIT_DECLINE;
    }
    ofd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (ofd < 0) { rc = 1; goto out; }
    if (strip_write_tables(ofd, &v, &p, &blob_off) != 0) { rc = 1; goto out; }
    buf = (uint8_t *)malloc(COPY_BUF_SZ);
    if (!buf) { rc = 1; goto out; }
    for (i = 0; i < p.n; i++) {
        if (p.r[i].kind != 0) continue;
        uint64_t done = 0;
        while (done < p.r[i].len) {
            size_t want = (size_t)((p.r[i].len - done) > COPY_BUF_SZ
                                   ? COPY_BUF_SZ : (p.r[i].len - done));
            if (vol_pread(&v, buf, want, p.r[i].off + done) != 0 ||
                write_full(ofd, buf, want) != 0) {
                rc = 1;
                goto out;
            }
            done += want;
        }
    }
    if (close(ofd) != 0) { ofd = -1; rc = 1; goto out; }
    ofd = -1;
    rc = 0;
out:
    if (ofd >= 0) close(ofd);
    free(buf);
    free(p.r);
    vol_close(&v);
    return rc;
}

/* During sweep, strip has already written a v2 range table. Reuse it
 * instead of scanning image gaps and recompressing units a second time. */
static int map_from_recipe(const char *recipe, const char *out)
{
    uint8_t hdr[64], map[12] = {0}, buf[64 * 1024];
    const uint64_t header_size = sizeof hdr;
    uint64_t done = 0, bytes, blob;
    uint32_t n, engine;
    struct stat st;
    int ofd = -1, rc = 1;
    int rfd = open(recipe, O_RDONLY);
    if (rfd < 0) return 1;
    if (pread_full(rfd, hdr, sizeof hdr, 0) != 0 ||
        memcmp(hdr, "NTRC", 4) != 0)
        goto done;
    if (rd32(hdr + 4) == 1) { rc = EXIT_DECLINE; goto done; }
    if (rd32(hdr + 4) != 2) goto done;
    n = rd32(hdr + 36);
    engine = rd32(hdr + 40);
    bytes = (uint64_t)n * 40;
    blob = rd64(hdr + 16);
    if (!n || n > MAX_MAP_ENTS || engine > 1 || blob > MAX_IMAGE ||
        fstat(rfd, &st) != 0 || st.st_size < 0 ||
        (uint64_t)st.st_size != header_size + bytes + blob)
        goto done;
    ofd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (ofd < 0) goto done;
    memcpy(map, engine ? "MRL2" : "MRK2", 4);
    wr32(map + 4, n);
    if (write_full(ofd, map, sizeof map) != 0) goto done;
    while (done < bytes) {
        size_t take = bytes - done < sizeof buf ? (size_t)(bytes - done) : sizeof buf;
        if (pread_full(rfd, buf, take, header_size + done) != 0 ||
            write_full(ofd, buf, take) != 0)
            goto done;
        done += take;
    }
    rc = 0;
done:
    if (ofd >= 0 && close(ofd) != 0) rc = 1;
    close(rfd);
    return rc;
}

static int cmd_map(const char *in, const char *out, const char *recipe,
                   const ivpack_host_io *io)
{
    vol v;
    partition p;
    int ofd = -1, rc = EXIT_DECLINE;
    uint8_t hdr[12] = {0};
    size_t i;
    if (recipe) {
        rc = map_from_recipe(recipe, out);
        if (rc != EXIT_DECLINE) return rc;
    }

    if (vol_open(in, io, &v) != 0) return EXIT_DECLINE;
    if (part_build(&v, &p) != 0) {
        DBG("map: cannot partition the image\n");
        vol_close(&v);
        return EXIT_DECLINE;
    }
    if (!p.n) goto out;                 /* cannot happen: size > 0 */
    {
        uint64_t blob_base = ntrc_blob_off(&v, &p);
        ofd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (ofd < 0) { rc = 1; goto out; }
        memcpy(hdr, p.lznt1 ? "MRL2" : p.zeros ? "MRK2" : "MRMP", 4);
        wr32(hdr + 4, (uint32_t)p.n);
        if (write_full(ofd, hdr, p.lznt1 || p.zeros ? sizeof hdr : 8) != 0) { rc = 1; goto out; }
        for (i = 0; i < p.n; i++) {
            uint8_t e[40];
            encode_range(e, &p.r[i], blob_base);
            if (write_full(ofd, e, p.lznt1 || p.zeros ? sizeof e : 29) != 0)
                { rc = 1; goto out; }
        }
    }
    if (close(ofd) != 0) { ofd = -1; rc = 1; goto out; }
    ofd = -1;
    rc = 0;
out:
    if (ofd >= 0) close(ofd);
    free(p.r);
    vol_close(&v);
    return rc;
}

static int cmd_estimate(const char *in)
{
    vol v;
    uint64_t sum = 0;
    size_t i;

    if (vol_open(in, NULL, &v) != 0) return EXIT_DECLINE;
    for (i = 0; i < v.nmem; i++) {
        if (UINT64_MAX - sum < v.mem[i].usize) {
            vol_close(&v);
            return EXIT_DECLINE;
        }
        sum += v.mem[i].usize;
    }
    if (UINT64_MAX - sum < ESTIMATE_SLACK) {
        vol_close(&v);
        return EXIT_DECLINE;
    }
    printf("%llu\n", (unsigned long long)(sum + ESTIMATE_SLACK));
    vol_close(&v);
    return 0;
}

/* ---- rebuild: splice the NTRC recipe + the member files back into the
 * original image. Parses NO NTFS at all (the recipe is self-contained);
 * fixup bytes are inside the recipe's verbatim ranges (see the header
 * comment). ---- */
typedef struct {
    uint32_t idx;
    uint32_t nruns;
    uint64_t usize;
    uint8_t *runs;         /* nruns x 24: {lcn, len_clusters, content_off} */
} rmember;

static int rread(int fd, uint64_t *pos, void *buf, size_t len)
{
    if (pread_full(fd, buf, len, *pos) != 0) return -1;
    *pos += len;
    return 0;
}

static int rebuild_v2(int rfd, const uint8_t hdr[64], const char *dir, const char *out)
{
    uint8_t raw[INVFS_LZNT1_UNIT], encoded[INVFS_LZNT1_BOUND];
    uint64_t image_size = rd64(hdr + 8), blob_size = rd64(hdr + 16);
    uint32_t n = rd32(hdr + 36), current_idx = UINT32_MAX, i;
    uint64_t blob_base = 64 + (uint64_t)n * 40, blob_pos = blob_base, end = 0;
    uint64_t recipe_size;
    struct stat st;
    int ofd = -1, mfd = -1, rc = EXIT_DECLINE;

    if (!image_size || image_size > MAX_IMAGE || !n || n > MAX_MAP_ENTS ||
        blob_size > image_size || fstat(rfd, &st) != 0 || st.st_size < 0)
        return EXIT_DECLINE;
    recipe_size = blob_base + blob_size;
    if ((uint64_t)st.st_size != recipe_size) return EXIT_DECLINE;
    ofd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (ofd < 0) return 1;
    for (i = 0; i < n; i++) {
        uint8_t e[40];
        uint64_t off, len, src;
        unsigned kind;
        if (pread_full(rfd, e, sizeof e, 64 + (uint64_t)i * 40) != 0) goto done;
        off = rd64(e);
        len = rd64(e + 8);
        kind = e[16];
        src = rd64(e + 21);
        if (off != end || !len || len > image_size - end) goto done;
        if (kind == 0) {
            if (src != blob_pos || len > recipe_size - blob_pos) goto done;
            blob_pos += len;
        } else if (kind == 1 || kind == 5) {
            uint32_t idx = rd32(e + 17);
            if (idx > MAX_IDX || src > MAX_IMAGE) goto done;
            if (idx != current_idx) {
                char path[4096];
                int pn = snprintf(path, sizeof path, "%s/%u", dir, idx);
                if (pn < 0 || (size_t)pn >= sizeof path) goto done;
                if (mfd >= 0) close(mfd);
                mfd = open(path, O_RDONLY);
                if (mfd < 0) goto done;
                current_idx = idx;
            }
        } else if (kind != 3) {
            goto done;
        }

        if (kind == 3) {
            if (rd32(e + 17) || src ||
                lseek(ofd, (off_t)(off + len), SEEK_SET) == (off_t)-1)
                goto done;
        } else if (kind == 5) {
            uint32_t raw_len = rd32(e + 29);
            unsigned skip = rd16(e + 34);
            size_t in_len = e[37] ? sizeof raw : raw_len;
            size_t enc_len;
            if (!raw_len || raw_len > sizeof raw || e[33] > 1 || e[36] ||
                e[37] > 1 || (e[37] && raw_len >= sizeof raw) ||
                pread_full(mfd, raw, raw_len, src) != 0)
                goto done;
            if (e[37]) memset(raw + raw_len, 0, sizeof raw - raw_len);
            enc_len = invfs_lznt1_encode_ex(raw, in_len, encoded, sizeof encoded, e[33]);
            if (skip > enc_len || len > enc_len - skip ||
                write_full(ofd, encoded + skip, (size_t)len) != 0)
                goto done;
        } else {
            uint64_t left = len;
            while (left) {
                size_t take = left < sizeof raw ? (size_t)left : sizeof raw;
                if (pread_full(kind == 0 ? rfd : mfd, raw, take, src) != 0 ||
                    write_full(ofd, raw, take) != 0)
                    goto done;
                src += take;
                left -= take;
            }
        }
        end += len;
    }
    if (end == image_size && blob_pos == recipe_size &&
        ftruncate(ofd, (off_t)image_size) == 0) rc = 0;
done:
    if (mfd >= 0) close(mfd);
    if (close(ofd) != 0) rc = 1;
    return rc;
}

static int cmd_rebuild(const char *recipe, const char *dir, const char *out)
{
    int rfd = -1, ofd = -1, rc = EXIT_DECLINE;
    uint8_t hdr[64];
    uint64_t pos = 0, image_size, blob_size, blob_off;
    uint32_t version, n_members, n_ranges;
    rmember *mem = NULL;
    uint8_t *ranges = NULL;            /* n_ranges x 16: {orig_off, len} */
    uint8_t *buf = NULL;
    size_t i;
    uint64_t expect_size;

    rfd = open(recipe, O_RDONLY);
    if (rfd < 0) return EXIT_DECLINE;
    if (rread(rfd, &pos, hdr, sizeof hdr) != 0) goto out;
    if (memcmp(hdr, "NTRC", 4) != 0) { DBG("rebuild: bad magic\n"); goto out; }
    version = rd32(hdr + 4);
    if (version == 2) {
        rc = rebuild_v2(rfd, hdr, dir, out);
        goto out;
    }
    if (version != 1) { DBG("rebuild: version %u\n", version); goto out; }
    image_size = rd64(hdr + 8);
    blob_size = rd64(hdr + 16);
    n_members = rd32(hdr + 32);
    n_ranges = rd32(hdr + 36);
    if (!image_size || image_size > MAX_IMAGE) goto out;
    if (n_members > MAX_MEMBERS || n_ranges > MAX_MAP_ENTS) goto out;

    mem = (rmember *)calloc(n_members ? n_members : 1, sizeof *mem);
    if (!mem) { rc = 1; goto out; }
    for (i = 0; i < n_members; i++) {
        uint8_t rec[16];
        if (rread(rfd, &pos, rec, sizeof rec) != 0) goto out;
        mem[i].idx = rd32(rec);
        mem[i].nruns = rd32(rec + 4);
        mem[i].usize = rd64(rec + 8);
        if (mem[i].nruns > (MAX_MAP_ENTS + 1u)) goto out;
        mem[i].runs = (uint8_t *)malloc((size_t)mem[i].nruns * 24 + 1);
        if (!mem[i].runs) { rc = 1; goto out; }
        if (rread(rfd, &pos, mem[i].runs, (size_t)mem[i].nruns * 24) != 0)
            goto out;
    }
    ranges = (uint8_t *)malloc((size_t)n_ranges * 16 + 1);
    if (!ranges) { rc = 1; goto out; }
    if (rread(rfd, &pos, ranges, (size_t)n_ranges * 16) != 0) goto out;
    blob_off = pos;
    /* the recipe file must be exactly header + tables + blob */
    {
        struct stat st;
        if (fstat(rfd, &st) != 0) { rc = 1; goto out; }
        if ((uint64_t)st.st_size != blob_off + blob_size) {
            DBG("rebuild: recipe size mismatch\n");
            goto out;
        }
    }
    /* range sanity: sorted, disjoint, inside the image, blob-consistent */
    {
        uint64_t rpos = 0, bpos = 0;
        for (i = 0; i < n_ranges; i++) {
            uint64_t off = rd64(ranges + i * 16);
            uint64_t len = rd64(ranges + i * 16 + 8);
            if (!len || off < rpos || len > image_size - off) goto out;
            rpos = off + len;
            if (UINT64_MAX - bpos < len) goto out;
            bpos += len;
        }
        if (bpos != blob_size) goto out;
    }
    buf = (uint8_t *)malloc(COPY_BUF_SZ);
    if (!buf) { rc = 1; goto out; }

    ofd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (ofd < 0) { rc = 1; goto out; }
    if (ftruncate(ofd, (off_t)image_size) != 0) { rc = 1; goto out; }

    /* recipe ranges verbatim (they carry the on-disk bytes, fixup
     * trailers included — nothing is recomputed) */
    {
        uint64_t bpos = 0;
        for (i = 0; i < n_ranges; i++) {
            uint64_t off = rd64(ranges + i * 16);
            uint64_t len = rd64(ranges + i * 16 + 8);
            uint64_t done = 0;
            while (done < len) {
                size_t want = (size_t)((len - done) > COPY_BUF_SZ
                                       ? COPY_BUF_SZ : (len - done));
                if (pread_full(rfd, buf, want, blob_off + bpos + done) != 0 ||
                    pwrite_full(ofd, buf, want, off + done) != 0) {
                    rc = 1;
                    goto out;
                }
                done += want;
            }
            bpos += len;
        }
    }
    /* members: slice each member file into its run clusters */
    for (i = 0; i < n_members; i++) {
        char path[4096];
        int mfd;
        struct stat st;
        uint32_t j;
        int n = snprintf(path, sizeof path, "%s/%u", dir, mem[i].idx);
        if (n <= 0 || (size_t)n >= sizeof path) goto out;
        mfd = open(path, O_RDONLY);
        if (mfd < 0) { DBG("rebuild: member %u missing\n", mem[i].idx); goto out; }
        if (fstat(mfd, &st) != 0 || (uint64_t)st.st_size != mem[i].usize) {
            DBG("rebuild: member %u size mismatch\n", mem[i].idx);
            close(mfd);
            goto out;
        }
        for (j = 0; j < mem[i].nruns; j++) {
            uint64_t lcn = rd64(mem[i].runs + j * 24);
            uint64_t lencl = rd64(mem[i].runs + j * 24 + 8);
            uint64_t coff = rd64(mem[i].runs + j * 24 + 16);
            uint64_t slice, done = 0, cs = rd32(hdr + 24);
            /* the writer's slice rule (part_build): min(len*cs,
             * usize - coff); cs rides in the header and is validated
             * here — the FS's byte-exact guard proves the result */
            if (!cs || (cs & (cs - 1)) || cs > (64u << 20)) {
                close(mfd); goto out;
            }
            if (lencl > UINT64_MAX / cs) { close(mfd); goto out; }
            if (coff > mem[i].usize) { close(mfd); goto out; }
            slice = lencl * cs;
            if (slice > mem[i].usize - coff) slice = mem[i].usize - coff;
            if (lcn > UINT64_MAX / cs) { close(mfd); goto out; }
            {
                uint64_t doff = lcn * cs;
                if (doff > image_size || slice > image_size - doff) {
                    close(mfd); goto out;
                }
                while (done < slice) {
                    size_t want = (size_t)((slice - done) > COPY_BUF_SZ
                                           ? COPY_BUF_SZ : (slice - done));
                    if (pread_full(mfd, buf, want, coff + done) != 0 ||
                        pwrite_full(ofd, buf, want, doff + done) != 0) {
                        close(mfd);
                        rc = 1;
                        goto out;
                    }
                    done += want;
                }
            }
        }
        close(mfd);
    }
    /* every byte must have been written: recipe union member slices is
     * the whole image by construction, but verify the cheap invariant —
     * the output size — and let the FS's memcmp guard be the proof */
    expect_size = image_size;
    {
        struct stat st;
        if (fstat(ofd, &st) != 0 || (uint64_t)st.st_size != expect_size) {
            rc = 1;
            goto out;
        }
    }
    if (close(ofd) != 0) { ofd = -1; rc = 1; goto out; }
    ofd = -1;
    rc = 0;
out:
    if (ofd >= 0) close(ofd);
    if (rfd >= 0) close(rfd);
    if (mem) {
        for (i = 0; i < n_members; i++) free(mem[i].runs);
        free(mem);
    }
    free(ranges);
    free(buf);
    return rc;
}


/* ---- ivpack plugin C ABI export (ADR-007) --------------------------------
 * Built as libntfs.so with -DIVPACK_SHARED_LIB -fPIC -shared; the fork
 * guard in ivpack_impl.h keeps the CLI's exit(3)=decline / exit(1)=error
 * contract intact inside a long-lived worker. See ivpack_impl.h. */
static const ivpack_desc s_ntfs_desc = {
    IVPACK_API_VERSION, "ntfs", "1.1.0", "containerpack", IVPACK_F_HOST_IO
};

const ivpack_desc *ivpack_get_desc(void) { return &s_ntfs_desc; }

static int ntfs_iv_body(void *user)
{
    const ivpack_container_args *a = (const ivpack_container_args *)user;
    int has_in = a->in_path || (a->io && a->io->pread && a->io->size);

    switch (a->cmd) {
    case 1:
        if (has_in && a->out_path)
            return cmd_enumerate(a->in_path, a->out_path, a->io);
        break;
    case 2:
        if (has_in && a->extract_idx && a->out_path)
            return cmd_extract(a->in_path, a->extract_idx, a->out_path, a->io);
        break;
    case 3:
        if (has_in && a->out_path)
            return cmd_strip(a->in_path, a->out_path, a->io);
        break;
    case 4:
        if (a->recipe_path && a->mbr_dir && a->out_path)
            return cmd_rebuild(a->recipe_path, a->mbr_dir, a->out_path);
        break;
    case 5:
        if ((has_in || a->recipe_path) && a->out_path)
            return cmd_map(a->in_path, a->out_path, a->recipe_path, a->io);
        break;
    case IVPACK_CMD_EXTRACT_BATCH:
        if (has_in && a->mbr_dir && a->out_path)
            return cmd_extract_batch(a->in_path, a->mbr_dir, a->out_path, a->io);
        break;
    }
    return IVPACK_RC_USAGE;
}

int ivpack_container_cmd(const ivpack_container_args *args)
{
    int has_in;
    if (!args) return -IVPACK_RC_ERROR;
    has_in = (args->in_path || (args->io && args->io->pread && args->io->size));
    switch (args->cmd) {
    case 1:
    case 3:
        if (!has_in || !args->out_path) return -IVPACK_RC_USAGE;
        break;
    case 2:
        if (!has_in || !args->extract_idx || !args->out_path)
            return -IVPACK_RC_USAGE;
        break;
    case 4:
        if (!args->recipe_path || !args->mbr_dir || !args->out_path)
            return -IVPACK_RC_USAGE;
        break;
    case 5:
        if ((!has_in && !args->recipe_path) || !args->out_path)
            return -IVPACK_RC_USAGE;
        break;
    case IVPACK_CMD_EXTRACT_BATCH:
        if (!has_in || !args->mbr_dir || !args->out_path)
            return -IVPACK_RC_USAGE;
        break;
    default:
        return -IVPACK_RC_USAGE;
    }
    return ivpack_run_child(ntfs_iv_body, (void *)args, NULL, 0);
}

IVPACK_DEFINE_CONTAINER_ESTIMATE(ntfs, IVPACK_GLUE_NONE(),
                             rc = (int)cmd_estimate(a);)

#ifndef IVPACK_SHARED_LIB
int main(int argc, char **argv)
{
    dbg = getenv("NTFS_PACK_DEBUG") != NULL;
    if (argc < 2) return 2;
    if (strcmp(argv[1], "enumerate") == 0 && argc == 4)
        return cmd_enumerate(argv[2], argv[3], NULL);
    if (strcmp(argv[1], "extract") == 0 && argc == 5)
        return cmd_extract(argv[2], argv[3], argv[4], NULL);
    if (strcmp(argv[1], "extract_batch") == 0 && argc == 5)
        return cmd_extract_batch(argv[2], argv[3], argv[4], NULL);
    if (strcmp(argv[1], "strip") == 0 && argc == 4)
        return cmd_strip(argv[2], argv[3], NULL);
    if (strcmp(argv[1], "rebuild") == 0 && argc == 5)
        return cmd_rebuild(argv[2], argv[3], argv[4]);
    if (strcmp(argv[1], "map") == 0 && (argc == 4 || argc == 5))
        return cmd_map(argv[2], argv[3], argc == 5 ? argv[4] : NULL, NULL);
    if (strcmp(argv[1], "estimate") == 0 && argc == 3)
        return cmd_estimate(argv[2]);
    return 2;
}
#endif /* !IVPACK_SHARED_LIB */
