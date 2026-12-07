/* fold_mt_test.c — tests for lock-split vol_fold_request_mt(), concurrent
 * 0x04 recipe store side-log rebase, cooperative vol_bg_abort(), and
 * standalone bin/invf-fold CLI.
 *
 * Usage: invf-fold_mt_test <scratch-dir>
 */
#define _CRT_SECURE_NO_WARNINGS

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <time.h>

#include "volume_internal.h"
#include "vol_btree.h"
#include "vol_delta.h"
#include "vol_reclaim.h"

static int checks = 0;
static int failures = 0;

static void ok(int cond, const char *what)
{
    checks++;
    if (!cond) {
        failures++;
        fprintf(stderr, "  FAIL  %s\n", what);
    }
}

static void fill_inode(uint64_t id, uint16_t mode, uint64_t size, invfs_inode *out)
{
    (void)id;
    memset(out, 0, sizeof *out);
    out->type = INVFS_ITYP_REG;
    out->mode = mode;
    out->uid = 1000;
    out->gid = 1000;
    out->nlink = 1;
    out->size = size;
    out->mtime = out->atime = (int64_t)time(NULL);
}

static invfs_volume *g_v = NULL;
static pthread_mutex_t g_test_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_unlock_phase = 0;
static int g_abort_on_unlock = 0;

static uint8_t g_small_blob[512];
static uint8_t g_big_blob[9000];
static uint8_t g_small_addr[INVFS_RECIPE_ADDR_LEN];
static uint8_t g_big_addr[INVFS_RECIPE_ADDR_LEN];
static uint8_t g_conc_file_buf[140000];
static int g_conc_ok = 0;

static void *concurrent_writer(void *arg)
{
    uint64_t alloc_pba;
    invfs_inode in_upd, in_new;
    const uint8_t xval[4] = { 'O', 'K', '1', '4' };
    int file_ok = 0;
    (void)arg;
    pthread_mutex_lock(&g_test_lock);
    /* Store a <= 3800 B recipe and a > 3800 B RMC1 chunked recipe concurrently
     * while fold's btree_check_tolerant() is running unlocked. */
    if (vol_recipe_store(g_v, g_small_blob, sizeof g_small_blob, g_small_addr) == 0 &&
        vol_recipe_store(g_v, g_big_blob, sizeof g_big_blob, g_big_addr) == 0) {
        alloc_pba = alloc_blocks(g_v, g_v->sb.shadow_zone_start,
                                 g_v->sb.shadow_zone_blocks, 2, 0, INVFS_ALLOC_DATA);
        if (alloc_pba != 0)
            vol_free_blocks(g_v, alloc_pba, 2);

        /* Also perform concurrent delta mutations (0x01 inode update/create,
         * 0x03 xattr, 0x01 delete, and full file write commit) during the
         * unlocked verify window so fold_rebase_delta() is exercised end-to-end. */
        fill_inode(1, 0755, 999999ull, &in_upd);
        fill_inode(150, 0640, 123456ull, &in_new);
        if (vol_inode_delta_put(g_v, 1, &in_upd) == 0 &&
            vol_inode_delta_put(g_v, 150, &in_new) == 0 &&
            vol_set_xattr(g_v, 150, "user.conc", xval, sizeof xval) == 0 &&
            vol_inode_delta_delete(g_v, 2) == 0) {
            invfs_wsession *ws = NULL;
            if (vol_replace_file(g_v, "conc.bin", NULL, 0) != 0 &&
                vol_write_begin(g_v, "conc.bin", 0, &ws) && ws) {
                if (vol_write_range(ws, 0, g_conc_file_buf,
                                    sizeof g_conc_file_buf) == 0 &&
                    vol_write_commit(ws) == 0)
                    file_ok = 1;
                vol_write_abort(ws);
            }
        }
        if (file_ok)
            g_conc_ok = 1;
    }
    pthread_mutex_unlock(&g_test_lock);
    return NULL;
}

static void test_unlock(void *ctx)
{
    (void)ctx;
    pthread_mutex_unlock(&g_test_lock);
    g_unlock_phase++;
    if (g_abort_on_unlock) {
        vol_bg_abort(g_v);
        return;
    }
    if (g_unlock_phase == 1) {
        pthread_t wt;
        if (pthread_create(&wt, NULL, concurrent_writer, NULL) == 0)
            pthread_join(wt, NULL);
    }
}

static void test_lock(void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_test_lock);
}

int main(int argc, char **argv)
{
    const char *dir = (argc >= 2) ? argv[1] : "/tmp";
    char img[512], cmd[1024];
    int err = 0, i;
    invfs_fsck_report rep;

    snprintf(img, sizeof img, "%s/invf-fold_mt_test.img", dir);
    snprintf(cmd, sizeof cmd, "%s/bin/invf-mkfs %s 16 >/dev/null 2>&1",
             getenv("PWD") ? getenv("PWD") : ".", img);
    if (system(cmd) != 0) {
        fprintf(stderr, "fold_mt_test: invf-mkfs failed\n");
        return 2;
    }

    for (i = 0; i < (int)sizeof g_small_blob; i++)
        g_small_blob[i] = (uint8_t)((i * 73u + 19u) & 0xFFu);
    for (i = 0; i < (int)sizeof g_big_blob; i++)
        g_big_blob[i] = (uint8_t)((i * 131u + 7u) & 0xFFu);
    for (i = 0; i < (int)sizeof g_conc_file_buf; i++)
        g_conc_file_buf[i] = (uint8_t)((i * 41u + (i >> 8)) & 0xFFu);

    g_v = vol_open(img, &err);
    ok(g_v != NULL, "vol_open succeeds");
    if (!g_v)
        return 2;

    for (i = 1; i <= 120; i++) {
        invfs_inode in;
        fill_inode((uint64_t)i, 0644, (uint64_t)(1000 + i), &in);
        if (vol_inode_delta_put(g_v, (uint64_t)i, &in) != 0) {
            ok(0, "seed vol_inode_delta_put");
            goto out;
        }
    }
    ok(vol_fold(g_v) == 0, "seed initial fold succeeds");

    for (i = 1; i <= 40; i++) {
        invfs_inode in;
        fill_inode((uint64_t)i, 0600, (uint64_t)(2000 + i), &in);
        if (vol_inode_delta_put(g_v, (uint64_t)i, &in) != 0) {
            ok(0, "delta update before mt fold");
            goto out;
        }
    }
    g_v->delta_bytes = 64ull << 20; /* trigger D2 size threshold deterministically (uptime-independent) */
    ok(vol_fold_needed(g_v) == 1, "vol_fold_needed triggers at 64 MiB delta_bytes");

    g_unlock_phase = 0;
    g_abort_on_unlock = 0;
    g_conc_ok = 0;

    {
        vol_fold_lock_ops ops = { test_unlock, test_lock, NULL };
        int frc;
        pthread_mutex_lock(&g_test_lock);
        frc = vol_fold_request_mt(g_v, &ops);
        pthread_mutex_unlock(&g_test_lock);
        ok(frc == 1, "vol_fold_request_mt succeeds with lock handoff");
        ok(g_unlock_phase == 2, "unlock called for both verify and reclaim");
        ok(g_conc_ok == 1, "concurrent 0x04 recipe stores + bitmap ops succeeded unlocked");
        ok(vol_delta_count(g_v) == 0, "delta reset to 0 after lock-split fold");
        ok(!vol_fold_is_active(g_v), "fold_active cleared after completion");
    }

    vol_close(g_v);
    g_v = vol_open(img, &err);
    ok(g_v != NULL, "reopen after lock-split fold succeeds");
    if (!g_v)
        goto out;

    {
        uint8_t *b1 = NULL, *b2 = NULL;
        size_t l1 = 0, l2 = 0;
        ok(vol_recipe_load(g_v, g_small_addr, &b1, &l1) == 0 &&
           l1 == sizeof g_small_blob && memcmp(b1, g_small_blob, l1) == 0,
           "rebased small 0x04 recipe intact after remount");
        ok(vol_recipe_load(g_v, g_big_addr, &b2, &l2) == 0 &&
           l2 == sizeof g_big_blob && memcmp(b2, g_big_blob, l2) == 0,
           "rebased large RMC1 0x04 recipe intact after remount");
        free(b1);
        free(b2);
    }

    {
        invfs_inode chk = {0};
        uint8_t xv[8] = {0};
        size_t xlen = sizeof xv;
        uint64_t cino = 0;
        int frc = vol_find_rc(g_v, "conc.bin", &cino);
        uint8_t *rbuf = (uint8_t *)malloc(sizeof g_conc_file_buf);
        int got = (frc == 1 && cino && rbuf)
            ? vol_read_range(g_v, cino, 0, sizeof g_conc_file_buf, rbuf) : -1;
        ok(vol_inode_get(g_v, 1, &chk) == 1 &&
           chk.size == 999999ull && chk.mode == 0755,
           "concurrent delta inode update survived fold_delta_reset");
        ok(vol_inode_get(g_v, 150, &chk) == 1 &&
           chk.size == 123456ull && chk.mode == 0640,
           "concurrent delta inode create survived fold_delta_reset");
        ok(vol_get_xattr(g_v, 150, "user.conc", xv, &xlen) == 0 &&
           xlen == 4 && memcmp(xv, "OK14", 4) == 0,
           "concurrent delta xattr survived fold_delta_reset");
        ok(vol_inode_get(g_v, 2, &chk) == 0,
           "concurrent delta inode delete survived fold_delta_reset");
        ok(cino != 0 && got == (int)sizeof g_conc_file_buf &&
           memcmp(rbuf, g_conc_file_buf, sizeof g_conc_file_buf) == 0,
           "concurrent file write commit survived fold_delta_reset");
        free(rbuf);
    }

    memset(&rep, 0, sizeof rep);
    ok(vol_fsck_scan(g_v, &rep, 0) == 0 && rep.bad_pages == 0 &&
       rep.slots_torn == 0 && rep.cycles == 0 && rep.recipe_bad == 0,
       "vol_fsck_scan clean after concurrent lock-split fold");

    /* Leg 2: cooperative bg_abort */
    for (i = 200; i < 220; i++) {
        invfs_inode in;
        fill_inode((uint64_t)i, 0644, (uint64_t)i, &in);
        if (vol_inode_delta_put(g_v, (uint64_t)i, &in) != 0) {
            ok(0, "delta put for abort leg");
            goto out;
        }
    }
    g_v->delta_bytes = 64ull << 20;
    g_abort_on_unlock = 1;
    g_unlock_phase = 0;
    {
        vol_fold_lock_ops ops = { test_unlock, test_lock, NULL };
        int frc;
        pthread_mutex_lock(&g_test_lock);
        frc = vol_fold_request_mt(g_v, &ops);
        pthread_mutex_unlock(&g_test_lock);
        ok(frc == -1, "vol_fold_request_mt aborts cleanly when bg_abort armed");
        ok(vol_delta_count(g_v) == 20, "delta preserved after cooperative abort");
        ok(!vol_fold_is_active(g_v), "fold_active cleared on abort");
    }
    vol_bg_abort_clear(g_v);
    ok(vol_fold(g_v) == 0 && vol_delta_count(g_v) == 0,
       "volume folds cleanly once bg_abort cleared");

    /* Leg 3: standalone bin/invf-fold CLI + vol_inode_alloc O(log N) check */
    for (i = 300; i < 310; i++) {
        invfs_inode in;
        fill_inode((uint64_t)i, 0644, (uint64_t)i, &in);
        if (vol_inode_delta_put(g_v, (uint64_t)i, &in) != 0) {
            ok(0, "delta put for invf-fold CLI leg");
            goto out;
        }
    }
    for (i = 0; i < 40; i++) {
        char dname[32];
        snprintf(dname, sizeof dname, "trailing-dirent-%02d", i);
        (void)vol_dirent_delta_put(g_v, 309, dname, 300);
    }
    vol_close(g_v);
    g_v = NULL;

    snprintf(cmd, sizeof cmd, "%s/bin/invf-fold %s --version >/dev/null",
             getenv("PWD") ? getenv("PWD") : ".", img);
    ok(system(cmd) == 0, "invf-fold --version exits 0");

    snprintf(cmd, sizeof cmd, "%s/bin/invf-fold %s --dry-run >/dev/null",
             getenv("PWD") ? getenv("PWD") : ".", img);
    ok(system(cmd) == 0, "invf-fold --dry-run exits 0");

    snprintf(cmd, sizeof cmd, "%s/bin/invf-fold %s --force --orphans >/dev/null",
             getenv("PWD") ? getenv("PWD") : ".", img);
    ok(system(cmd) == 0, "invf-fold --force --orphans exits 0");

    snprintf(cmd, sizeof cmd, "%s/bin/invf-fold %s --orphans-only >/dev/null",
             getenv("PWD") ? getenv("PWD") : ".", img);
    ok(system(cmd) == 0, "invf-fold --orphans-only exits 0");

    g_v = vol_open(img, &err);
    ok(g_v != NULL && vol_delta_count(g_v) == 0,
       "invf-fold left delta=0 on reopen");
    ok(g_v && vol_inode_alloc(g_v) == 310,
       "vol_inode_alloc skips dirents/recipes and recovers 310");

out:
    if (g_v) {
        vol_close(g_v);
        g_v = NULL;
    }
    printf("fold_mt_test: %d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
