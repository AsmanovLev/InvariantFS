/*
 * concat_reflink_test.c — unit & engine verification for vol_reflink_file,
 * vol_clone_range, CHLD pba_ref, and mixed RAW/SHADOW concatenation + sweep.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "invarifs.h"
#include "volume_internal.h"

static int checks = 0, failures = 0;
static const char *g_dir = "/tmp";
static char g_img[400];

static void ok(int cond, const char *msg)
{
    checks++;
    printf("  %s  %s\n", cond ? "OK  " : "FAIL", msg);
    if (!cond) failures++;
}

static void mkfs_fresh(void)
{
    char cmd[600];
    unlink(g_img);
    snprintf(cmd, sizeof cmd, "./bin/invf-mkfs %s 64 >/dev/null 2>&1", g_img);
    if (system(cmd) != 0) {
        fprintf(stderr, "mkfs failed\n");
        exit(2);
    }
}

static invfs_volume *open_vol(void)
{
    int err = 0;
    invfs_volume *v = vol_open(g_img, &err);
    if (!v) {
        fprintf(stderr, "vol_open(%s) failed: %d\n", g_img, err);
        exit(2);
    }
    return v;
}

static uint8_t *make_raw_pattern(size_t len, uint32_t seed)
{
    uint8_t *buf = (uint8_t *)malloc(len ? len : 1);
    uint32_t x = seed ? seed : 0x12345678u;
    for (size_t i = 0; i < len; i++) {
        x = x * 1664525u + 1013904223u;
        buf[i] = (uint8_t)(x >> 24);
    }
    return buf;
}

static uint8_t *make_text_pattern(size_t len)
{
    static const char line[] =
        "InvariantFS concatenated text-zone line with predictable ASCII content 0123456789.\n";
    size_t l = sizeof(line) - 1;
    uint8_t *buf = (uint8_t *)malloc(len ? len : 1);
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)line[(i + (i / l) * 3) % l];
    return buf;
}

static uint8_t *make_comp_binary(size_t len)
{
    uint8_t *buf = (uint8_t *)malloc(len ? len : 1);
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(((i & 15) == 0) ? (i >> 8) : ((i * 5) & 0x3F));
    return buf;
}

static int verify_bytes(invfs_volume *v, const char *name, const uint8_t *want,
                        size_t want_len, const char *tag)
{
    uint64_t id = 0;
    uint8_t *buf = NULL;
    size_t got_len = 0;
    int match = 0;
    if (vol_find_rc(v, name, &id) == 1 && id &&
        vol_read_inode(v, id, 0, &buf, &got_len) == 0 && buf) {
        match = (got_len == want_len) && memcmp(buf, want, want_len) == 0;
    }
    free(buf);
    ok(match, tag);
    return match;
}

static int recipe_inspect_zones(invfs_volume *v, const char *name,
                                int *has_raw, int *has_text, int *has_bin,
                                uint64_t *text_pba_out, size_t *n_ents_out)
{
    uint64_t id = 0;
    invfs_inode in;
    uint8_t *blob = NULL;
    size_t blen = 0, n = 0;
    invfs_ast_hdr ah;
    const invfs_ast_block_entry *ents = NULL;
    int mono_ok = 1;

    *has_raw = *has_text = *has_bin = 0;
    if (text_pba_out) *text_pba_out = 0;
    if (n_ents_out) *n_ents_out = 0;
    if (vol_find_rc(v, name, &id) != 1 || !id) return -1;
    if (vol_inode_get(v, id, &in) != 1) return -1;
    if (vol_recipe_load(v, in.recipe_addr, &blob, &blen) != 0 || !blob) return -1;
    if (vol_ast_recipe_parse(blob, blen, &ah, &ents, &n) != 0 || !ents) {
        free(blob);
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if (n > 1 && ents[i].block_id != i) mono_ok = 0;
        if (ents[i].zone == INVFS_ZONE_RAW) *has_raw = 1;
        else if (ents[i].zone == INVFS_ZONE_TEXT) {
            *has_text = 1;
            if (text_pba_out && *text_pba_out == 0) *text_pba_out = ents[i].pba;
        } else if (ents[i].zone == INVFS_ZONE_BINARY) {
            *has_bin = 1;
        }
    }
    if (n_ents_out) *n_ents_out = n;
    vol_ast_recipe_parsed_free(&ah, ents);
    free(blob);
    return mono_ok ? 0 : -2;
}

int main(int argc, char **argv)
{
    invfs_volume *v;
    const size_t raw_len = 100003;   /* non-4K and non-64K aligned */
    const size_t txt_len = 49263;    /* non-4K and non-64K aligned */
    const size_t bin_len = 98526;
    uint8_t *raw_d, *txt_d, *bin_d, *ab_want, *ba_want, *abc_want, *aa_want;
    invfs_inode in_src, in_dst;
    uint64_t id_src = 0, id_dst = 0, free_before = 0, free_after = 0;
    uint64_t txt_pba = 0, mix_txt_pba = 0;
    int has_raw = 0, has_text = 0, has_bin = 0;
    size_t mix_n = 0;

    if (argc > 1 && argv[1][0])
        g_dir = argv[1];
    snprintf(g_img, sizeof g_img, "%s/concat_reflink_%d.img", g_dir, (int)getpid());
    mkfs_fresh();

    raw_d = make_raw_pattern(raw_len, 0xCAFEBABEu);
    txt_d = make_text_pattern(txt_len);
    bin_d = make_comp_binary(bin_len);

    ab_want = (uint8_t *)malloc(raw_len + txt_len);
    memcpy(ab_want, raw_d, raw_len);
    memcpy(ab_want + raw_len, txt_d, txt_len);

    ba_want = (uint8_t *)malloc(txt_len + raw_len);
    memcpy(ba_want, txt_d, txt_len);
    memcpy(ba_want + txt_len, raw_d, raw_len);

    abc_want = (uint8_t *)malloc(raw_len + txt_len + bin_len);
    memcpy(abc_want, raw_d, raw_len);
    memcpy(abc_want + raw_len, txt_d, txt_len);
    memcpy(abc_want + raw_len + txt_len, bin_d, bin_len);

    aa_want = (uint8_t *)malloc(raw_len * 2);
    memcpy(aa_want, raw_d, raw_len);
    memcpy(aa_want + raw_len, raw_d, raw_len);

    printf("=== concat_reflink_test ===\n");
    v = open_vol();

    /* Leg 1: RAW whole-file O(1) reflink + safe unlink */
    ok(vol_replace_file(v, "raw_src.bin", raw_d, raw_len) != 0, "create raw_src");
    ok(vol_flush(v) == 0, "flush after raw_src");
    free_before = v->raw_free + v->shadow_free;
    ok(vol_reflink_file(v, "raw_src.bin", "raw_clone.bin") == 0, "reflink raw_src -> raw_clone");
    ok(vol_flush(v) == 0, "flush after raw reflink");
    free_after = v->raw_free + v->shadow_free;
    ok(free_before - free_after < 4, "raw reflink spent zero data blocks");
    ok(vol_find_rc(v, "raw_src.bin", &id_src) == 1 &&
       vol_find_rc(v, "raw_clone.bin", &id_dst) == 1 &&
       id_src != id_dst &&
       vol_inode_get(v, id_src, &in_src) == 1 &&
       vol_inode_get(v, id_dst, &in_dst) == 1 &&
       memcmp(in_src.recipe_addr, in_dst.recipe_addr, INVFS_RECIPE_ADDR_LEN) == 0,
       "raw reflink shares recipe_addr across distinct inodes");
    verify_bytes(v, "raw_clone.bin", raw_d, raw_len, "raw_clone byte-exact");
    ok(vol_unlink(v, "raw_src.bin") == 0 && vol_flush(v) == 0, "unlink raw_src");
    verify_bytes(v, "raw_clone.bin", raw_d, raw_len, "raw_clone survives raw_src unlink");

    /* Leg 2: SHADOW (TEXT + BINARY) creation via sweep + vol_tz_flush + O(1) reflink */
    ok(vol_replace_file(v, "shadow_txt.txt", txt_d, txt_len) != 0, "create shadow_txt");
    ok(vol_replace_file(v, "shadow_bin.bin", bin_d, bin_len) != 0, "create shadow_bin");
    ok(vol_find_rc(v, "shadow_txt.txt", &id_src) == 1 &&
       vol_sweep_one(v, id_src, "shadow_txt.txt") >= 0 &&
       vol_tz_flush(v) == 0, "sweep shadow_txt to SHADOW TEXT batch");
    ok(vol_find_rc(v, "shadow_bin.bin", &id_dst) == 1 &&
       vol_sweep_one(v, id_dst, "shadow_bin.bin") >= 0, "sweep shadow_bin to SHADOW BINARY");
    ok(vol_flush(v) == 0, "flush after sweep");
    ok(recipe_inspect_zones(v, "shadow_txt.txt", &has_raw, &has_text, &has_bin,
                            &txt_pba, &mix_n) == 0 && has_text && !has_raw && txt_pba != 0,
       "shadow_txt resides in TEXT shadow zone");
    ok(vol_reflink_file(v, "shadow_txt.txt", "txt_clone.txt") == 0, "reflink shadow_txt");
    ok(vol_reflink_file(v, "shadow_bin.bin", "bin_clone.bin") == 0, "reflink shadow_bin");
    verify_bytes(v, "txt_clone.txt", txt_d, txt_len, "txt_clone byte-exact");
    verify_bytes(v, "bin_clone.bin", bin_d, bin_len, "bin_clone byte-exact");

    /* Leg 3: heterogeneous concat RAW + SHADOW and SHADOW + RAW without recompression */
    ok(vol_replace_file(v, "raw_head.bin", raw_d, raw_len) != 0, "create raw_head");
    ok(vol_clone_range(v, "raw_head.bin", 0, "mix_rs.bin", 0, raw_len) == (ssize_t)raw_len,
       "concat mix_rs part1 (RAW)");
    ok(vol_clone_range(v, "shadow_txt.txt", 0, "mix_rs.bin", raw_len, txt_len) == (ssize_t)txt_len,
       "concat mix_rs part2 (SHADOW TEXT at unaligned offset)");
    ok(recipe_inspect_zones(v, "mix_rs.bin", &has_raw, &has_text, &has_bin,
                            &mix_txt_pba, &mix_n) == 0 &&
       has_raw && has_text && mix_txt_pba == txt_pba,
       "mix_rs mixes RAW + TEXT and keeps exact SHADOW batch pba");
    verify_bytes(v, "mix_rs.bin", ab_want, raw_len + txt_len, "mix_rs full read byte-exact");
    {
        uint8_t span[40];
        uint64_t mid = 0;
        ok(vol_find_rc(v, "mix_rs.bin", &mid) == 1 &&
           vol_read_range(v, mid, raw_len - 13, sizeof span, span) == (int)sizeof(span) &&
           memcmp(span, ab_want + raw_len - 13, sizeof span) == 0,
           "mix_rs cross-seam read_range byte-exact");
    }

    ok(vol_clone_range(v, "shadow_txt.txt", 0, "mix_sr.bin", 0, txt_len) == (ssize_t)txt_len,
       "concat mix_sr part1 (SHADOW TEXT)");
    ok(vol_clone_range(v, "raw_head.bin", 0, "mix_sr.bin", txt_len, raw_len) == (ssize_t)raw_len,
       "concat mix_sr part2 (RAW at unaligned offset)");
    ok(recipe_inspect_zones(v, "mix_sr.bin", &has_raw, &has_text, &has_bin,
                            &mix_txt_pba, &mix_n) == 0 &&
       has_raw && has_text && mix_txt_pba == txt_pba,
       "mix_sr mixes TEXT + RAW and preserves TEXT batch pba");
    verify_bytes(v, "mix_sr.bin", ba_want, txt_len + raw_len, "mix_sr full read byte-exact");

    /* 3-way mix RAW + TEXT + BINARY */
    ok(vol_clone_range(v, "mix_rs.bin", 0, "mix_3way.bin", 0, raw_len + txt_len) == (ssize_t)(raw_len + txt_len),
       "concat 3way head");
    ok(vol_clone_range(v, "shadow_bin.bin", 0, "mix_3way.bin", raw_len + txt_len, bin_len) == (ssize_t)bin_len,
       "concat 3way tail (SHADOW BINARY)");
    ok(recipe_inspect_zones(v, "mix_3way.bin", &has_raw, &has_text, &has_bin,
                            NULL, &mix_n) == 0 && has_raw && has_text && has_bin,
       "mix_3way combines RAW + TEXT + BINARY zones");
    verify_bytes(v, "mix_3way.bin", abc_want, raw_len + txt_len + bin_len,
                 "mix_3way byte-exact");

    /* Unlink originals and verify across close + reopen */
    ok(vol_unlink(v, "raw_head.bin") == 0 &&
       vol_unlink(v, "shadow_txt.txt") == 0 &&
       vol_unlink(v, "shadow_bin.bin") == 0 &&
       vol_flush(v) == 0,
       "unlink original sources");
    vol_close(v);
    v = open_vol();
    verify_bytes(v, "mix_rs.bin", ab_want, raw_len + txt_len, "mix_rs survives unlink+reopen");
    verify_bytes(v, "mix_sr.bin", ba_want, txt_len + raw_len, "mix_sr survives unlink+reopen");
    verify_bytes(v, "mix_3way.bin", abc_want, raw_len + txt_len + bin_len,
                 "mix_3way survives unlink+reopen");

    /* Leg 4: hybrid sweep + random write across unaligned seam */
    ok(vol_find_rc(v, "mix_rs.bin", &id_src) == 1 &&
       vol_sweep_one(v, id_src, "mix_rs.bin") >= 0, "hybrid sweep on mix_rs (RAW+TEXT)");
    ok(recipe_inspect_zones(v, "mix_rs.bin", &has_raw, &has_text, &has_bin,
                            &mix_txt_pba, &mix_n) == 0 &&
       !has_raw && has_text && mix_txt_pba == txt_pba,
       "hybrid sweep sweeps RAW segments and keeps TEXT batch pba");
    verify_bytes(v, "mix_rs.bin", ab_want, raw_len + txt_len, "mix_rs post-sweep byte-exact");

    ok(vol_find_rc(v, "mix_sr.bin", &id_src) == 1 &&
       vol_sweep_one(v, id_src, "mix_sr.bin") >= 0, "hybrid sweep on mix_sr (TEXT+RAW)");
    ok(recipe_inspect_zones(v, "mix_sr.bin", &has_raw, &has_text, &has_bin,
                            &mix_txt_pba, &mix_n) == 0 &&
       !has_raw && has_text && mix_txt_pba == txt_pba,
       "hybrid sweep on mix_sr sweeps trailing RAW and keeps TEXT batch pba");
    verify_bytes(v, "mix_sr.bin", ba_want, txt_len + raw_len, "mix_sr post-sweep byte-exact");

    /* Random write across the unaligned seam of mix_3way (tests wsession_simple_old guard) */
    {
        invfs_wsession *ws = NULL;
        uint8_t patch[32];
        memset(patch, 0xA5, sizeof patch);
        ok(vol_write_begin(v, "mix_3way.bin", 0, &ws) != 0 && ws != NULL,
           "begin partial write on unaligned hybrid file");
        ok(vol_write_range(ws, raw_len - 16, patch, sizeof patch) == 0 &&
           vol_write_commit(ws) == 0,
           "commit partial write across unaligned seam");
        vol_write_abort(ws);
        memcpy(abc_want + raw_len - 16, patch, sizeof patch);
        verify_bytes(v, "mix_3way.bin", abc_want, raw_len + txt_len + bin_len,
                     "mix_3way post-partial-write byte-exact");
        verify_bytes(v, "mix_rs.bin", ab_want, raw_len + txt_len,
                     "mix_rs untouched by partial write on sibling sharer");
    }

    /* Leg 5: self-concat (A || A), empty edge cases, guards, and fsck */
    ok(vol_clone_range(v, "raw_clone.bin", 0, "aa.bin", 0, raw_len) == (ssize_t)raw_len &&
       vol_clone_range(v, "raw_clone.bin", 0, "aa.bin", raw_len, raw_len) == (ssize_t)raw_len,
       "self-concat A || A");
    verify_bytes(v, "aa.bin", aa_want, raw_len * 2, "aa.bin byte-exact");
    ok(vol_unlink(v, "aa.bin") == 0 && vol_flush(v) == 0, "unlink aa.bin (intra-recipe dup PBAs)");
    verify_bytes(v, "raw_clone.bin", raw_d, raw_len, "raw_clone intact after aa unlink");

    ok(vol_mkdir(v, "sub") != 0, "mkdir sub");
    ok(vol_reflink_file(v, "missing.bin", "out.bin") == -ENOENT, "reflink ENOENT");
    ok(vol_reflink_file(v, "sub", "out.bin") == -EISDIR, "reflink EISDIR");
    ok(vol_reflink_file(v, "raw_clone.bin", "bad!part0") == -EINVAL, "reflink refuses internal !");

    /* fsck clean verification */
    {
        invfs_fsck_report rep;
        memset(&rep, 0, sizeof rep);
        ok(vol_flush(v) == 0 && vol_fsck_scan(v, &rep, 0) == 0 &&
           !rep.damaged && rep.nlink_bad == 0 && rep.recipe_bad == 0 &&
           rep.bad_pages == 0 && rep.missing == 0 && rep.l2p_miss == 0,
           "vol_fsck_scan clean after all reflink/concat/unlink/sweep/write ops");
    }

    vol_close(v);
    unlink(g_img);
    free(raw_d);
    free(txt_d);
    free(bin_d);
    free(ab_want);
    free(ba_want);
    free(abc_want);
    free(aa_want);

    printf("concat_reflink_test: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
