/* vol_reflink.c — Zero-copy extent sharing (reflink) and recipe concatenation
 *
 * Implements intra-volume whole-file cloning (`vol_reflink_file`) and
 * ranged clone / append (`vol_clone_range`) over `VOLF_META` (v3) recipes:
 *
 *  - Whole-file reflink: copies the immutable content-addressed `recipe_addr`
 *    into a distinct inode row (`nlink=1`, preserving destination POSIX attrs),
 *    as long as the recipe is not name-coupled (`ast_owns_siblings`) or
 *    source-inode-coupled (`INVFS_ALGO_WINDOW_SRC`). Supports both flat and
 *    `CHLD` (>4 GiB) trees.
 *  - Append / concat (`off_in == 0 && off_out == dst.size`): concatenates
 *    per-segment (`RAW` NONE/LZ4/ZSTD, `BINARY` NONE/ZSTD, `TEXT` slices)
 *    entries from `dst` and `src` in a single combined recipe without
 *    decompressing or recompressing either side — including heterogeneous
 *    `RAW + SHADOW` or `SHADOW + RAW` mixes and unaligned split seams.
 *    If one side uses a whole-file/container codec or `CHLD` tree, only that
 *    side is decoded into `SEGMENT_SIZE` segments while keeping the other side
 *    zero-copy.
 *  - Arbitrary partial / mid-file ranges fall back to streaming
 *    `vol_read_range` + `vol_write_range`.
 */

#include "volume_internal.h"
#include "vol_delta.h"
#include "lz4.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t g_zero_addr[INVFS_RECIPE_ADDR_LEN] = {0};

static uint32_t reflink_child_segs(void)
{
    const char *e = getenv("INVFS_CHILD_SEGS");
    if (e && *e) {
        unsigned long v = strtoul(e, NULL, 10);
        if (v >= 1 && v <= INVFS_CHILD_SEGS_MAX)
            return (uint32_t)v;
    }
    return INVFS_CHILD_SEGS_DEFAULT;
}

static int is_sliceable_entry(const invfs_ast_block_entry *e)
{
    if (!e)
        return 0;
    if (e->algo == INVFS_ALGO_CHILD || e->algo == INVFS_ALGO_WINDOW_SRC)
        return 0;
    if (e->algo == INVFS_ALGO_HOLE)
        return e->pba == 0;
    if (e->zone == INVFS_ZONE_TEXT)
        return 1;
    return e->algo == INVFS_ALGO_NONE ||
           e->algo == INVFS_ALGO_LZ4 ||
           e->algo == INVFS_ALGO_ZSTD;
}

/* Recursively determine whether `addr` is safe to share O(1) across distinct
 * inode names/ids (`*cloneable_out`) and whether its leaf entries are purely
 * per-segment/hole/TEXT sliceable (`*sliceable_out`). */
static int inspect_recipe_addr(invfs_volume *v,
                               const uint8_t addr[INVFS_RECIPE_ADDR_LEN],
                               unsigned depth, int *cloneable_out,
                               int *sliceable_out)
{
    uint8_t *blob = NULL;
    size_t blen = 0, n_ents = 0, i;
    invfs_ast_hdr ah;
    const invfs_ast_block_entry *ents = NULL;
    const uint8_t *chld = NULL;
    uint32_t n_chld = 0;
    int cloneable = 1;
    int sliceable = 1;

    if (depth > INVFS_AST_CHILD_DEPTH_MAX) {
        if (cloneable_out) *cloneable_out = 0;
        if (sliceable_out) *sliceable_out = 0;
        return -1;
    }
    if (memcmp(addr, g_zero_addr, sizeof g_zero_addr) == 0) {
        if (cloneable_out) *cloneable_out = 1;
        if (sliceable_out) *sliceable_out = 1;
        return 0;
    }
    if (vol_recipe_load(v, addr, &blob, &blen) != 0 || !blob)
        return -1;
    if (vol_ast_recipe_parse(blob, blen, &ah, &ents, &n_ents) != 0 || !ents ||
        vol_ast_recipe_children(blob, blen, &ah, &chld, &n_chld) != 0) {
        vol_ast_recipe_parsed_free(&ah, ents);
        free(blob);
        return -1;
    }

    if (ah.num_children != 0 || n_chld != 0) {
        if (ah.num_children != 0)
            sliceable = 0;
        for (i = 0; i < n_ents; i++) {
            if (ents[i].algo == INVFS_ALGO_CHILD) {
                int cc = 0, cs = 0;
                if (!chld || ents[i].block_id >= n_chld ||
                    inspect_recipe_addr(v,
                        chld + (size_t)ents[i].block_id * sizeof(invfs_ast_child_ref),
                        depth + 1, &cc, &cs) != 0) {
                    cloneable = 0;
                    sliceable = 0;
                    break;
                }
                if (!cc) cloneable = 0;
                if (!cs) sliceable = 0;
            } else {
                if (ents[i].algo == INVFS_ALGO_WINDOW_SRC)
                    cloneable = 0;
                if (!is_sliceable_entry(&ents[i]))
                    sliceable = 0;
            }
        }
    } else {
        if (ast_owns_siblings(&ah, ents, n_ents))
            cloneable = 0;
        for (i = 0; i < n_ents; i++) {
            if (ents[i].algo == INVFS_ALGO_WINDOW_SRC)
                cloneable = 0;
            if (!is_sliceable_entry(&ents[i]))
                sliceable = 0;
        }
    }

    vol_ast_recipe_parsed_free(&ah, ents);
    free(blob);
    if (cloneable_out) *cloneable_out = cloneable;
    if (sliceable_out) *sliceable_out = sliceable;
    return 0;
}

/* O(1) top-level check for append targets: verifies `addr` has no container
 * children and only segment or CHLD entries without reloading closed leaves. */
static int inspect_append_target_top(invfs_volume *v,
                                     const uint8_t addr[INVFS_RECIPE_ADDR_LEN],
                                     int *can_append_out)
{
    uint8_t *blob = NULL;
    size_t blen = 0, n_ents = 0, i;
    invfs_ast_hdr ah;
    const invfs_ast_block_entry *ents = NULL;
    const uint8_t *chld = NULL;
    uint32_t n_chld = 0;
    int ok = 1;

    *can_append_out = 0;
    if (memcmp(addr, g_zero_addr, sizeof g_zero_addr) == 0) {
        *can_append_out = 1;
        return 0;
    }
    if (vol_recipe_load(v, addr, &blob, &blen) != 0 || !blob)
        return -1;
    if (vol_ast_recipe_parse(blob, blen, &ah, &ents, &n_ents) != 0 || !ents ||
        vol_ast_recipe_children(blob, blen, &ah, &chld, &n_chld) != 0) {
        vol_ast_recipe_parsed_free(&ah, ents);
        free(blob);
        return -1;
    }
    if (ah.num_children != 0)
        ok = 0;
    for (i = 0; i < n_ents && ok; i++) {
        if (ents[i].algo == INVFS_ALGO_CHILD) {
            if (!chld || ents[i].block_id >= n_chld)
                ok = 0;
        } else if (!is_sliceable_entry(&ents[i])) {
            ok = 0;
        }
    }
    vol_ast_recipe_parsed_free(&ah, ents);
    free(blob);
    *can_append_out = ok;
    return 0;
}

static int push_pba(uint64_t **arr, size_t *n, size_t *cap, uint64_t pba)
{
    if (!pba)
        return 0;
    if (*n >= *cap) {
        size_t nc = *cap ? (*cap * 2) : 64;
        uint64_t *na = (uint64_t *)realloc(*arr, nc * sizeof(*na));
        if (!na)
            return -1;
        *arr = na;
        *cap = nc;
    }
    (*arr)[(*n)++] = pba;
    return 0;
}

static int collect_recipe_pbas(invfs_volume *v,
                               const uint8_t addr[INVFS_RECIPE_ADDR_LEN],
                               unsigned depth, uint64_t **arr_io,
                               size_t *n_io, size_t *cap_io,
                               int *owns_sib_out)
{
    uint8_t *blob = NULL;
    size_t blen = 0, n_ents = 0, i;
    invfs_ast_hdr ah;
    const invfs_ast_block_entry *ents = NULL;
    const uint8_t *chld = NULL;
    uint32_t n_chld = 0;
    int rc = 0;

    if (depth == 0 && owns_sib_out)
        *owns_sib_out = 0;
    if (depth > INVFS_AST_CHILD_DEPTH_MAX)
        return -1;
    if (memcmp(addr, g_zero_addr, sizeof g_zero_addr) == 0)
        return 0;
    if (vol_recipe_load(v, addr, &blob, &blen) != 0 || !blob)
        return -1;
    if (vol_ast_recipe_parse(blob, blen, &ah, &ents, &n_ents) != 0 || !ents ||
        vol_ast_recipe_children(blob, blen, &ah, &chld, &n_chld) != 0) {
        vol_ast_recipe_parsed_free(&ah, ents);
        free(blob);
        return -1;
    }
    if (depth == 0 && owns_sib_out && ah.num_children == 0)
        *owns_sib_out = ast_owns_siblings(&ah, ents, n_ents);

    for (i = 0; i < n_ents; i++) {
        if (ents[i].algo == INVFS_ALGO_CHILD) {
            if (!chld || ents[i].block_id >= n_chld ||
                collect_recipe_pbas(v,
                    chld + (size_t)ents[i].block_id * sizeof(invfs_ast_child_ref),
                    depth + 1, arr_io, n_io, cap_io, NULL) != 0) {
                rc = -1;
                break;
            }
            continue;
        }
        if (ents[i].zone == INVFS_ZONE_TEXT || ents[i].algo == INVFS_ALGO_WINDOW_SRC)
            continue;
        if (push_pba(arr_io, n_io, cap_io, ents[i].pba) != 0) {
            rc = -1;
            break;
        }
    }

    vol_ast_recipe_parsed_free(&ah, ents);
    free(blob);
    return rc;
}

static int write_raw_segment(invfs_volume *v, const uint8_t *plain, size_t len,
                             uint64_t file_offset, uint32_t block_id,
                             invfs_ast_block_entry *out_ent)
{
    int cbound = LZ4_compressBound((int)len);
    uint8_t *cbuf = (uint8_t *)malloc((size_t)cbound + 8 + INVFS_BLOCK_SIZE);
    uint32_t csize = 0, seg_crc;
    uint64_t pba, phys_blocks;
    int zone = INVFS_ZONE_RAW, algo_used = INVFS_ALGO_NONE;

    if (!cbuf)
        return -ENOMEM;
    if (v->profile != INVFS_PROFILE_TURBO && !v->st.raw_nocompress && len > 0) {
        int cr = LZ4_compress_default((const char *)plain, (char *)(cbuf + 8),
                                      (int)len, cbound);
        if (cr > 0 && (size_t)cr < len) {
            csize = (uint32_t)cr;
            algo_used = INVFS_ALGO_LZ4;
        }
    }
    if (algo_used == INVFS_ALGO_NONE) {
        csize = (uint32_t)len;
        if (len > 0)
            memcpy(cbuf + 8, plain, len);
    }
    seg_crc = invfs_crc32c(cbuf + 8, csize);
    cbuf[0] = (uint8_t)(csize & 0xFF);
    cbuf[1] = (uint8_t)((csize >> 8) & 0xFF);
    cbuf[2] = (uint8_t)((csize >> 16) & 0xFF);
    cbuf[3] = (uint8_t)((csize >> 24) & 0xFF);
    cbuf[4] = (uint8_t)(seg_crc & 0xFF);
    cbuf[5] = (uint8_t)((seg_crc >> 8) & 0xFF);
    cbuf[6] = (uint8_t)((seg_crc >> 16) & 0xFF);
    cbuf[7] = (uint8_t)((seg_crc >> 24) & 0xFF);

    phys_blocks = ((uint64_t)csize + 8 + INVFS_BLOCK_SIZE - 1) / INVFS_BLOCK_SIZE;
    pba = alloc_raw_or_shadow(v, phys_blocks, &zone);
    if (!pba) {
        free(cbuf);
        return -ENOSPC;
    }
    if (write_segment_blocks(v, pba, cbuf, (size_t)csize + 8, phys_blocks) != 0) {
        vol_free_blocks(v, pba, phys_blocks);
        free(cbuf);
        return -EIO;
    }
    free(cbuf);

    memset(out_ent, 0, sizeof(*out_ent));
    out_ent->file_offset = file_offset;
    out_ent->length = len;
    out_ent->zone = (uint32_t)zone;
    out_ent->algo = (uint32_t)algo_used;
    out_ent->block_id = block_id;
    out_ent->block_offset = 0;
    out_ent->pba = pba;
    return 0;
}

static void free_allocated_segs(invfs_volume *v,
                                const invfs_ast_block_entry *ents, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint64_t plen = 0;
        if (ents[i].pba && seg_extent_checked(v, ents[i].pba, &plen) == 0 && plen > 0)
            vol_free_blocks(v, ents[i].pba, plen);
    }
}

static int materialize_range_to_ents(invfs_volume *v, uint64_t src_id,
                                     uint64_t src_off, uint64_t dst_off,
                                     uint64_t len, uint32_t start_block_id,
                                     invfs_ast_block_entry **ents_out,
                                     size_t *n_out)
{
    size_t count = len ? (size_t)((len + SEGMENT_SIZE - 1) / SEGMENT_SIZE) : 0;
    invfs_ast_block_entry *ents = NULL;
    uint8_t buf[SEGMENT_SIZE];
    size_t idx = 0;
    uint64_t pos = 0;

    *ents_out = NULL;
    *n_out = 0;
    if (count == 0)
        return 0;
    ents = (invfs_ast_block_entry *)calloc(count, sizeof(*ents));
    if (!ents)
        return -ENOMEM;

    while (pos < len) {
        size_t chunk = (len - pos > SEGMENT_SIZE) ? SEGMENT_SIZE : (size_t)(len - pos);
        int rr = vol_read_range(v, src_id, src_off + pos, chunk, buf);
        if (rr != (int)chunk) {
            free_allocated_segs(v, ents, idx);
            free(ents);
            return -EIO;
        }
        int wr = write_raw_segment(v, buf, chunk, dst_off + pos,
                                   start_block_id + (uint32_t)idx, &ents[idx]);
        if (wr != 0) {
            free_allocated_segs(v, ents, idx);
            free(ents);
            return wr;
        }
        idx++;
        pos += chunk;
    }

    *ents_out = ents;
    *n_out = idx;
    return 0;
}

static int publish_recipe(invfs_volume *v, const char *dst, int dst_exists,
                          uint64_t dst_id, invfs_inode *dst_in,
                          uint64_t new_size,
                          const uint8_t new_addr[INVFS_RECIPE_ADDR_LEN],
                          const uint64_t *keep_pbas, size_t n_keep,
                          const uint64_t *old_pbas, size_t n_old,
                          const uint8_t old_addr[INVFS_RECIPE_ADDR_LEN],
                          int old_owns_siblings)
{
    if (!dst_exists) {
        vol_ensure_path(v, dst);
        if (!vol_create_content_node(v, dst, new_size, new_addr))
            return -ENOSPC;
        pba_ref_invalidate(v);
        return 0;
    }

    dst_in->size = new_size;
    memcpy(dst_in->recipe_addr, new_addr, INVFS_RECIPE_ADDR_LEN);
    memset(&dst_in->recipe, 0, sizeof(dst_in->recipe));
    if (dst_in->nlink == 0)
        dst_in->nlink = 1;
    dst_in->mtime = invfs_now_packed();
    if (vol_inode_delta_put(v, dst_id, dst_in) != 0)
        return -EIO;

    pba_ref_invalidate(v);
    if (n_old > 0 && memcmp(old_addr, new_addr, INVFS_RECIPE_ADDR_LEN) != 0)
        vol_retire_pbas(v, dst_id, old_pbas, n_old, keep_pbas, n_keep);
    if (old_owns_siblings && memcmp(old_addr, new_addr, INVFS_RECIPE_ADDR_LEN) != 0)
        vol_delete_siblings(v, dst);
    return 0;
}

static ssize_t fallback_copy_via_wsession(invfs_volume *v, uint64_t src_id,
                                          uint64_t off_in, const char *dst,
                                          int dst_exists, uint64_t off_out,
                                          size_t copy_len)
{
    invfs_wsession *ws = NULL;
    uint8_t buf[SEGMENT_SIZE];
    size_t pos = 0;

    if (!dst_exists) {
        vol_ensure_path(v, dst);
        if (!vol_create_node(v, dst, NULL))
            return -ENOSPC;
    }
    if (vol_write_begin(v, dst, 0, &ws) == 0 || !ws)
        return -EIO;

    while (pos < copy_len) {
        size_t chunk = (copy_len - pos > SEGMENT_SIZE) ? SEGMENT_SIZE : (copy_len - pos);
        int rr = vol_read_range(v, src_id, off_in + pos, chunk, buf);
        if (rr != (int)chunk) {
            vol_write_abort(ws);
            return -EIO;
        }
        int wr = vol_write_range(ws, off_out + pos, buf, chunk);
        if (wr != 0) {
            vol_write_abort(ws);
            return (wr == -2) ? -ENOSPC : -EIO;
        }
        pos += chunk;
    }

    if (vol_write_commit(ws) != 0) {
        vol_write_abort(ws);
        return -EIO;
    }
    vol_write_abort(ws);
    return (ssize_t)copy_len;
}

ssize_t vol_clone_range(invfs_volume *v, const char *src, uint64_t off_in,
                        const char *dst, uint64_t off_out, size_t len)
{
    uint64_t src_id = 0, dst_id = 0;
    invfs_inode src_in, dst_in;
    int frc, dst_exists = 0;
    uint64_t avail, copy_len;
    int src_cloneable = 0, src_sliceable = 0;
    int dst_appendable = 0;
    uint8_t old_addr[INVFS_RECIPE_ADDR_LEN] = {0};
    uint64_t *old_pbas = NULL;
    size_t n_old = 0, cap_old = 0;
    int old_owns_sib = 0;

    if (!v || !src || !src[0] || !dst || !dst[0])
        return -EINVAL;
    if (!vol_write_enabled(v))
        return -EROFS;
    if (vol_name_uses_internal_suffix(src) || vol_name_uses_internal_suffix(dst))
        return -EINVAL;

    frc = vol_find_rc(v, src, &src_id);
    if (frc < 0)
        return -EIO;
    if (frc == 0 || !src_id)
        return -ENOENT;
    if (vol_inode_get(v, src_id, &src_in) != 1)
        return -EIO;
    if (src_in.type == INVFS_ITYP_DIR)
        return -EISDIR;
    if (src_in.type != 0 && src_in.type != INVFS_ITYP_REG)
        return -EINVAL;

    frc = vol_find_rc(v, dst, &dst_id);
    if (frc < 0)
        return -EIO;
    if (frc == 1 && dst_id) {
        if (vol_inode_get(v, dst_id, &dst_in) != 1)
            return -EIO;
        if (dst_in.type == INVFS_ITYP_DIR)
            return -EISDIR;
        if (dst_in.type != 0 && dst_in.type != INVFS_ITYP_REG)
            return -EINVAL;
        dst_exists = 1;
        memcpy(old_addr, dst_in.recipe_addr, sizeof old_addr);
    }

    if (len == 0 || off_in >= src_in.size)
        return 0;
    avail = src_in.size - off_in;
    copy_len = ((uint64_t)len < avail) ? (uint64_t)len : avail;
    if (off_out > MAX_FILE_SIZE || copy_len > MAX_FILE_SIZE - off_out)
        return -EFBIG;

    if (inspect_recipe_addr(v, src_in.recipe_addr, 0, &src_cloneable,
                            &src_sliceable) != 0)
        return -EIO;

    /* Fast Path A: O(1) whole-file recipe sharing (cp --reflink / concat first leg). */
    if (off_in == 0 && copy_len == src_in.size && off_out == 0 &&
        (!dst_exists || dst_in.size <= copy_len) && src_cloneable) {
        uint64_t *keep_pbas = NULL;
        size_t n_keep = 0, cap_keep = 0;
        int rc;

        if (dst_exists && src_id == dst_id)
            return (ssize_t)copy_len;
        if (dst_exists && dst_in.size > 0 &&
            collect_recipe_pbas(v, old_addr, 0, &old_pbas, &n_old, &cap_old,
                                &old_owns_sib) != 0) {
            free(old_pbas);
            return -EIO;
        }
        if (dst_exists && n_old > 0 &&
            collect_recipe_pbas(v, src_in.recipe_addr, 0, &keep_pbas, &n_keep,
                                &cap_keep, NULL) != 0) {
            free(keep_pbas);
            free(old_pbas);
            return -EIO;
        }
        rc = publish_recipe(v, dst, dst_exists, dst_id, &dst_in, copy_len,
                            src_in.recipe_addr, keep_pbas, n_keep,
                            old_pbas, n_old, old_addr, old_owns_sib);
        free(keep_pbas);
        free(old_pbas);
        return (rc == 0) ? (ssize_t)copy_len : rc;
    }

    /* Fast Path B: zero-copy append / concat (`off_in == 0`, `off_out == dst.size`).
     * Supports flat recipes and depth-1 CHLD trees across RAW/SHADOW/HOLE
     * segments; keeps closed CHLD leaves untouched so appends stay O(src). */
    if (off_in == 0 && copy_len == src_in.size && dst_exists &&
        dst_in.size > 0 && off_out == dst_in.size &&
        inspect_append_target_top(v, dst_in.recipe_addr, &dst_appendable) == 0 &&
        dst_appendable) {
        typedef struct {
            invfs_ast_block_entry *top_ents;
            size_t n_top, cap_top;
            invfs_ast_child_ref *chld;
            size_t n_chld, cap_chld;
            invfs_ast_block_entry *leaf_ents;
            size_t leaf_n, leaf_cap;
            uint32_t leaf_max;
        } concat_tree_t;

        concat_tree_t tr;
        memset(&tr, 0, sizeof tr);
        tr.leaf_max = reflink_child_segs();

        uint8_t *dblob = NULL;
        size_t dblen = 0, d_ents_n = 0;
        invfs_ast_hdr dah;
        const invfs_ast_block_entry *d_ents = NULL;
        const uint8_t *d_chld = NULL;
        uint32_t d_n_chld = 0;
        int src_alloc_fresh = 0;
        invfs_ast_block_entry *mat_ents = NULL;
        size_t mat_n = 0;
        uint8_t *sblob = NULL;
        size_t sblen = 0, s_ents_n = 0;
        invfs_ast_hdr sah;
        const invfs_ast_block_entry *s_ents = NULL;
        const uint8_t *s_chld = NULL;
        uint32_t s_n_chld = 0;
        int ok = 1, tree_mode = 0;
        int err_rc = -EIO;

        if (vol_recipe_load(v, dst_in.recipe_addr, &dblob, &dblen) != 0 || !dblob ||
            vol_ast_recipe_parse(dblob, dblen, &dah, &d_ents, &d_ents_n) != 0 ||
            !d_ents ||
            vol_ast_recipe_children(dblob, dblen, &dah, &d_chld, &d_n_chld) != 0) {
            vol_ast_recipe_parsed_free(&dah, d_ents);
            free(dblob);
            return -EIO;
        }

        if (src_sliceable) {
            if (vol_recipe_load(v, src_in.recipe_addr, &sblob, &sblen) != 0 || !sblob ||
                vol_ast_recipe_parse(sblob, sblen, &sah, &s_ents, &s_ents_n) != 0 ||
                !s_ents ||
                vol_ast_recipe_children(sblob, sblen, &sah, &s_chld, &s_n_chld) != 0) {
                vol_ast_recipe_parsed_free(&sah, s_ents);
                free(sblob);
                vol_ast_recipe_parsed_free(&dah, d_ents);
                free(dblob);
                return -EIO;
            }
        } else {
            int mrc = materialize_range_to_ents(v, src_id, 0, 0, copy_len, 0,
                                                &mat_ents, &mat_n);
            if (mrc != 0) {
                vol_ast_recipe_parsed_free(&dah, d_ents);
                free(dblob);
                return mrc;
            }
            src_alloc_fresh = 1;
        }

        /* Seed accumulator from dst: keep closed CHLD leaves as-is; open only
         * the last leaf if it still has room below leaf_max. */
        if (d_n_chld > 0) {
            tree_mode = 1;
            tr.cap_top = d_ents_n + 16;
            tr.top_ents = (invfs_ast_block_entry *)malloc(tr.cap_top * sizeof(*tr.top_ents));
            tr.cap_chld = (size_t)d_n_chld + 16;
            tr.chld = (invfs_ast_child_ref *)malloc(tr.cap_chld * sizeof(*tr.chld));
            if (!tr.top_ents || !tr.chld) {
                ok = 0;
                err_rc = -ENOMEM;
            } else {
                memcpy(tr.top_ents, d_ents, d_ents_n * sizeof(*tr.top_ents));
                memcpy(tr.chld, d_chld, (size_t)d_n_chld * sizeof(*tr.chld));
                tr.n_top = d_ents_n;
                tr.n_chld = d_n_chld;
                /* If the last top entry is an under-full CHLD leaf, pull its
                 * entries into the working leaf so tail chunks merge cleanly. */
                if (tr.n_top > 0 && tr.top_ents[tr.n_top - 1].algo == INVFS_ALGO_CHILD) {
                    uint32_t lid = tr.top_ents[tr.n_top - 1].block_id;
                    uint8_t *lblob = NULL;
                    size_t lblen = 0, ln = 0;
                    invfs_ast_hdr lah;
                    const invfs_ast_block_entry *lents = NULL;
                    if (lid == tr.n_chld - 1 &&
                        vol_recipe_load(v, tr.chld[lid].addr, &lblob, &lblen) == 0 &&
                        lblob &&
                        vol_ast_recipe_parse(lblob, lblen, &lah, &lents, &ln) == 0 &&
                        lents && ln < tr.leaf_max) {
                        tr.leaf_cap = tr.leaf_max;
                        tr.leaf_ents = (invfs_ast_block_entry *)malloc(
                            tr.leaf_cap * sizeof(*tr.leaf_ents));
                        if (!tr.leaf_ents) {
                            ok = 0;
                            err_rc = -ENOMEM;
                        } else {
                            memcpy(tr.leaf_ents, lents, ln * sizeof(*tr.leaf_ents));
                            tr.leaf_n = ln;
                            tr.n_top--;
                            tr.n_chld--;
                        }
                    }
                    vol_ast_recipe_parsed_free(&lah, lents);
                    free(lblob);
                }
            }
        } else {
            size_t est_src = src_alloc_fresh ? mat_n : (s_n_chld == 0 ? s_ents_n : tr.leaf_max + 1);
            tree_mode = (s_n_chld > 0) || (d_ents_n + est_src > tr.leaf_max);
            tr.leaf_cap = tree_mode ? tr.leaf_max : (d_ents_n + est_src);
            if (tr.leaf_cap < d_ents_n) tr.leaf_cap = d_ents_n;
            tr.leaf_ents = (invfs_ast_block_entry *)malloc(
                (tr.leaf_cap ? tr.leaf_cap : 1) * sizeof(*tr.leaf_ents));
            if (!tr.leaf_ents) {
                ok = 0;
                err_rc = -ENOMEM;
            } else {
                if (d_ents_n > 0)
                    memcpy(tr.leaf_ents, d_ents, d_ents_n * sizeof(*tr.leaf_ents));
                tr.leaf_n = d_ents_n;
            }
        }

        /* Helper macro-free inline block for flushing tr.leaf_ents as one CHLD leaf. */
        #define CONCAT_FLUSH_LEAF() do {                                        \
            if (tr.leaf_n > 0) {                                                \
                uint64_t lstart = tr.leaf_ents[0].file_offset;                  \
                uint64_t lend = tr.leaf_ents[tr.leaf_n - 1].file_offset +       \
                                tr.leaf_ents[tr.leaf_n - 1].length;             \
                uint8_t *lb = NULL;                                             \
                size_t lbl = 0;                                                 \
                uint8_t la[INVFS_RECIPE_ADDR_LEN];                              \
                for (size_t li = 0; li < tr.leaf_n; li++)                       \
                    tr.leaf_ents[li].block_id = (uint32_t)li;                   \
                if (vol_ast_recipe_serialize(lend, tr.leaf_ents,                \
                                             (uint32_t)tr.leaf_n, &lb, &lbl) != 0 || \
                    vol_recipe_store(v, lb, lbl, la) != 0) {                    \
                    free(lb);                                                   \
                    ok = 0;                                                     \
                    break;                                                      \
                }                                                               \
                free(lb);                                                       \
                if (tr.n_top >= tr.cap_top) {                                   \
                    size_t nc = tr.cap_top ? tr.cap_top * 2 : 16;               \
                    invfs_ast_block_entry *nt = (invfs_ast_block_entry *)realloc(\
                        tr.top_ents, nc * sizeof(*nt));                         \
                    if (!nt) { ok = 0; err_rc = -ENOMEM; break; }               \
                    tr.top_ents = nt; tr.cap_top = nc;                          \
                }                                                               \
                if (tr.n_chld >= tr.cap_chld) {                                 \
                    size_t nc = tr.cap_chld ? tr.cap_chld * 2 : 16;             \
                    invfs_ast_child_ref *nch = (invfs_ast_child_ref *)realloc(  \
                        tr.chld, nc * sizeof(*nch));                            \
                    if (!nch) { ok = 0; err_rc = -ENOMEM; break; }              \
                    tr.chld = nch; tr.cap_chld = nc;                            \
                }                                                               \
                invfs_ast_block_entry *te = &tr.top_ents[tr.n_top];             \
                memset(te, 0, sizeof(*te));                                     \
                te->file_offset = lstart;                                       \
                te->length = lend - lstart;                                     \
                te->algo = INVFS_ALGO_CHILD;                                    \
                te->zone = INVFS_ZONE_RAW;                                      \
                te->block_id = (uint32_t)tr.n_chld;                             \
                memcpy(tr.chld[tr.n_chld].addr, la, INVFS_RECIPE_ADDR_LEN);     \
                tr.n_top++;                                                     \
                tr.n_chld++;                                                    \
                tr.leaf_n = 0;                                                  \
            }                                                                   \
        } while (0)

        #define CONCAT_PUSH_SEG(ent_ptr) do {                                   \
            if (tree_mode && tr.leaf_n >= tr.leaf_max) {                        \
                CONCAT_FLUSH_LEAF();                                            \
                if (!ok) break;                                                 \
            }                                                                   \
            if (tr.leaf_n >= tr.leaf_cap) {                                     \
                size_t nc = tr.leaf_cap ? tr.leaf_cap * 2 : 64;                 \
                if (tree_mode && nc > tr.leaf_max) nc = tr.leaf_max;            \
                invfs_ast_block_entry *nl = (invfs_ast_block_entry *)realloc(   \
                    tr.leaf_ents, nc * sizeof(*nl));                            \
                if (!nl) { ok = 0; err_rc = -ENOMEM; break; }                   \
                tr.leaf_ents = nl; tr.leaf_cap = nc;                            \
            }                                                                   \
            tr.leaf_ents[tr.leaf_n] = *(ent_ptr);                               \
            tr.leaf_ents[tr.leaf_n].file_offset += dst_in.size;                 \
            tr.leaf_ents[tr.leaf_n].block_id = (uint32_t)tr.leaf_n;             \
            tr.leaf_n++;                                                        \
        } while (0)

        if (ok) {
            if (src_alloc_fresh) {
                for (size_t i = 0; i < mat_n && ok; i++)
                    CONCAT_PUSH_SEG(&mat_ents[i]);
            } else if (s_n_chld == 0) {
                for (size_t i = 0; i < s_ents_n && ok; i++)
                    CONCAT_PUSH_SEG(&s_ents[i]);
            } else {
                for (size_t si = 0; si < s_ents_n && ok; si++) {
                    if (s_ents[si].algo == INVFS_ALGO_CHILD) {
                        uint8_t *scblob = NULL;
                        size_t scblen = 0, scn = 0;
                        invfs_ast_hdr scah;
                        const invfs_ast_block_entry *scents = NULL;
                        if (!s_chld || s_ents[si].block_id >= s_n_chld ||
                            vol_recipe_load(v,
                                s_chld + (size_t)s_ents[si].block_id * sizeof(invfs_ast_child_ref),
                                &scblob, &scblen) != 0 || !scblob ||
                            vol_ast_recipe_parse(scblob, scblen, &scah, &scents, &scn) != 0 ||
                            !scents) {
                            vol_ast_recipe_parsed_free(&scah, scents);
                            free(scblob);
                            ok = 0;
                            break;
                        }
                        for (size_t ci = 0; ci < scn && ok; ci++)
                            CONCAT_PUSH_SEG(&scents[ci]);
                        vol_ast_recipe_parsed_free(&scah, scents);
                        free(scblob);
                    } else {
                        CONCAT_PUSH_SEG(&s_ents[si]);
                    }
                }
            }
        }

        if (ok && tree_mode) {
            do {
                CONCAT_FLUSH_LEAF();
            } while (0);
        } else if (ok) {
            for (size_t li = 0; li < tr.leaf_n; li++)
                tr.leaf_ents[li].block_id = (uint32_t)li;
        }

        #undef CONCAT_PUSH_SEG
        #undef CONCAT_FLUSH_LEAF

        if (ok) {
            uint8_t *new_blob = NULL;
            size_t new_blen = 0;
            uint8_t new_addr[INVFS_RECIPE_ADDR_LEN];
            int sres = tree_mode
                ? vol_ast_recipe_serialize_tree(dst_in.size + copy_len,
                                                tr.top_ents, (uint32_t)tr.n_top,
                                                tr.chld, (uint32_t)tr.n_chld,
                                                &new_blob, &new_blen)
                : vol_ast_recipe_serialize(dst_in.size + copy_len,
                                           tr.leaf_ents, (uint32_t)tr.leaf_n,
                                           &new_blob, &new_blen);
            if (sres == 0 && vol_recipe_store(v, new_blob, new_blen, new_addr) == 0) {
                /* All existing dst segments remain live in new_addr, so no old
                 * data PBAs are retired on pure append. */
                int prc = publish_recipe(v, dst, 1, dst_id, &dst_in,
                                         dst_in.size + copy_len, new_addr,
                                         NULL, 0, NULL, 0, old_addr, 0);
                free(new_blob);
                free(tr.leaf_ents);
                free(tr.top_ents);
                free(tr.chld);
                if (src_alloc_fresh) {
                    if (prc != 0) free_allocated_segs(v, mat_ents, mat_n);
                    free(mat_ents);
                } else {
                    vol_ast_recipe_parsed_free(&sah, s_ents);
                    free(sblob);
                }
                vol_ast_recipe_parsed_free(&dah, d_ents);
                free(dblob);
                if (prc == 0)
                    return (ssize_t)copy_len;
                return prc;
            }
            free(new_blob);
        }

        free(tr.leaf_ents);
        free(tr.top_ents);
        free(tr.chld);
        if (src_alloc_fresh) {
            free_allocated_segs(v, mat_ents, mat_n);
            free(mat_ents);
        } else {
            vol_ast_recipe_parsed_free(&sah, s_ents);
            free(sblob);
        }
        vol_ast_recipe_parsed_free(&dah, d_ents);
        free(dblob);
        if (!ok && err_rc == -ENOMEM)
            return -ENOMEM;
    }

    /* General fallback for partial / mid-file / container ranges */
    if ((size_t)copy_len != copy_len)
        return -E2BIG;
    return fallback_copy_via_wsession(v, src_id, off_in, dst, dst_exists,
                                      off_out, (size_t)copy_len);
}

int vol_reflink_file(invfs_volume *v, const char *src, const char *dst)
{
    uint64_t src_id = 0, dst_id = 0;
    invfs_inode src_in;
    int frc;

    if (!v || !src || !src[0] || !dst || !dst[0])
        return -EINVAL;
    if (!vol_write_enabled(v))
        return -EROFS;
    frc = vol_find_rc(v, src, &src_id);
    if (frc < 0)
        return -EIO;
    if (frc == 0 || !src_id)
        return -ENOENT;
    if (vol_inode_get(v, src_id, &src_in) != 1)
        return -EIO;
    if (src_in.type == INVFS_ITYP_DIR)
        return -EISDIR;
    if (src_in.type != 0 && src_in.type != INVFS_ITYP_REG)
        return -EINVAL;

    if (src_in.size == 0) {
        int drc = vol_find_rc(v, dst, &dst_id);
        if (drc < 0)
            return -EIO;
        if (drc == 1 && dst_id == src_id)
            return 0;
        if (vol_name_uses_internal_suffix(dst))
            return -EINVAL;
        vol_ensure_path(v, dst);
        return vol_replace_file(v, dst, NULL, 0) ? 0 : -ENOSPC;
    }

    if ((size_t)src_in.size == src_in.size) {
        ssize_t got = vol_clone_range(v, src, 0, dst, 0, (size_t)src_in.size);
        if (got < 0)
            return (int)got;
        /* If dst already existed and was larger than src, clamp size down. */
        if (vol_find_rc(v, dst, &dst_id) == 1 && dst_id) {
            invfs_inode dst_in;
            if (vol_inode_get(v, dst_id, &dst_in) == 1 && dst_in.size > src_in.size) {
                invfs_wsession *ws = NULL;
                if (vol_write_begin(v, dst, 0, &ws) != 0 && ws) {
                    if (vol_write_truncate(ws, src_in.size) != 0 ||
                        vol_write_commit(ws) != 0) {
                        vol_write_abort(ws);
                        return -EIO;
                    }
                    vol_write_abort(ws);
                }
            }
        }
        return 0;
    }

    /* Files >= 4 GiB on 32-bit size_t aren't expected on 64-bit, but guard anyway. */
    {
        ssize_t got = vol_clone_range(v, src, 0, dst, 0, (size_t)-1);
        return (got < 0) ? (int)got : 0;
    }
}
