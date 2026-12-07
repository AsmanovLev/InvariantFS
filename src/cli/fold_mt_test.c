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

static int g_sw_unlocked_done = 0;
static int g_sw_conc_write_ok = 0;
static int g_sw_mode = 0; /* 0 = concurrent other-file write, 1 = mutate active inode */
static const uint8_t *g_sw_new_buf = NULL;
static size_t g_sw_new_len = 0;
static int g_sw_mutated_ok = 0;

static void *sw_other_writer(void *arg)
{
    invfs_wsession *ws = NULL;
    uint8_t small[4096];
    (void)arg;
    memset(small, 0x5A, sizeof small);
    pthread_mutex_lock(&g_test_lock);
    if (vol_write_begin(g_v, "fg_during_sweep.bin", 0, &ws) && ws) {
        if (vol_write_range(ws, 0, small, sizeof small) == 0 &&
            vol_write_commit(ws) == 0)
            g_sw_conc_write_ok = 1;
        vol_write_abort(ws);
    }
    pthread_mutex_unlock(&g_test_lock);
    return NULL;
}

static void *sw_active_mutator(void *arg)
{
    invfs_wsession *ws = NULL;
    (void)arg;
    pthread_mutex_lock(&g_test_lock);
    if (vol_write_begin(g_v, "sw_target.bin", 0, &ws) && ws) {
        if (vol_write_range(ws, 0, g_sw_new_buf, g_sw_new_len) == 0 &&
            vol_write_commit(ws) == 0)
            g_sw_mutated_ok = 1;
        vol_write_abort(ws);
    }
    pthread_mutex_unlock(&g_test_lock);
    return NULL;
}

static void sw_test_unlock(void *ctx)
{
    (void)ctx;
    pthread_mutex_unlock(&g_test_lock);
}

static void sw_test_lock(void *ctx)
{
    (void)ctx;
    pthread_mutex_lock(&g_test_lock);
}

static int sw_test_stop(void *ctx)
{
    (void)ctx;
    return 0;
}

static void sw_test_progress(uint64_t seg_done, uint64_t seg_total, void *ctx)
{
    (void)seg_done; (void)seg_total; (void)ctx;
    if (g_sw_mode == 0 && !g_sw_unlocked_done) {
        pthread_t th;
        g_sw_unlocked_done = 1;
        /* If lock-split failed to release g_test_lock, sw_other_writer deadlocks here. */
        if (pthread_create(&th, NULL, sw_other_writer, NULL) == 0)
            pthread_join(th, NULL);
    } else if (g_sw_mode == 1 && !g_sw_unlocked_done) {
        pthread_t th;
        g_sw_unlocked_done = 1;
        /* Mutate the same inode while sweep is mid-batch with lock released. */
        if (pthread_create(&th, NULL, sw_active_mutator, NULL) == 0)
            pthread_join(th, NULL);
    }
}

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

    /* Part B: lock-split vol_sweep_file_mt + deferred lazy_reclaim unlink test */
    if (g_v) { vol_close(g_v); g_v = NULL; }
    {
        char swimg[512];
        size_t big_sz = 9u * 1024u * 1024u; /* 144 segments (> SWEEP_BATCH_SIZE 128) */
        uint8_t *big1 = (uint8_t *)malloc(big_sz);
        uint8_t *big2 = (uint8_t *)malloc(big_sz);
        uint8_t *rb = NULL;
        size_t rbl = 0;
        invfs_wsession *ws = NULL;
        uint64_t ino_sw = 0, free_before = 0, free_after_drain = 0;
        const vol_sweep_lock_ops sw_ops = {
            sw_test_unlock, sw_test_lock, sw_test_stop, sw_test_progress, NULL
        };
        ok(big1 != NULL && big2 != NULL, "allocate sweep_mt buffers");
        if (big1 && big2) {
            for (size_t k = 0; k < big_sz; k++) {
                big1[k] = (uint8_t)((k / 4096u + k) & 0xFFu);
                big2[k] = (uint8_t)(0xA5u ^ ((k / 1024u) & 0xFFu));
            }
            snprintf(swimg, sizeof swimg, "%s/invf-sweep_mt_test.img", dir);
            snprintf(cmd, sizeof cmd, "%s/bin/invf-mkfs %s 64 >/dev/null 2>&1",
                     getenv("PWD") ? getenv("PWD") : ".", swimg);
            ok(system(cmd) == 0, "mkfs 64M sweep_mt volume");
            setenv("INVFS_LAZY_RECLAIM", "1", 1);
            setenv("INVFS_SWEEP_MAX_FILE", "1048576", 1);
            g_v = vol_open(swimg, &err);
            ok(g_v != NULL, "open sweep_mt volume with lazy_reclaim=1");
            if (g_v) {
                free_before = vol_count_free(g_v);
                int w1 = (vol_write_begin(g_v, "sw_target.bin", 0, &ws) && ws &&
                          vol_write_range(ws, 0, big1, big_sz) == 0 &&
                          vol_write_commit(ws) == 0);
                vol_write_abort(ws);
                ok(w1, "write 9 MiB RAW target for lock-split sweep");
                ok(vol_find_rc(g_v, "sw_target.bin", &ino_sw) == 1 && ino_sw != 0,
                   "locate sw_target.bin inode");

                /* Test B1: concurrent foreground write acquires g_test_lock mid-sweep */
                g_sw_mode = 0;
                g_sw_unlocked_done = 0;
                g_sw_conc_write_ok = 0;
                pthread_mutex_lock(&g_test_lock);
                int src1 = vol_sweep_file_mt(g_v, ino_sw, &sw_ops);
                pthread_mutex_unlock(&g_test_lock);
                ok(src1 == 0, "lock-split sweep completes cleanly (rc=0)");
                ok(g_sw_unlocked_done && g_sw_conc_write_ok,
                   "foreground writer acquired lock during sweep batches");
                ok(vol_read_named(g_v, "sw_target.bin", &rb, &rbl) == 0 &&
                   rbl == big_sz && memcmp(rb, big1, big_sz) == 0,
                   "swept 9 MiB file stays byte-identical");
                free(rb); rb = NULL;

                /* Test B2: concurrent mutation of the active inode aborts draft safely */
                ws = NULL;
                int w2 = (vol_write_begin(g_v, "sw_abort.bin", 0, &ws) && ws &&
                          vol_write_range(ws, 0, big1, big_sz) == 0 &&
                          vol_write_commit(ws) == 0);
                vol_write_abort(ws);
                ok(w2, "write 9 MiB sw_abort.bin in RAW");
                uint64_t ino_ab = 0;
                ok(vol_find_rc(g_v, "sw_abort.bin", &ino_ab) == 1 && ino_ab != 0,
                   "locate sw_abort.bin");
                /* Rename sw_target.bin -> sw_target_done.bin, write sw_abort -> test mutation */
                g_sw_mode = 1;
                g_sw_unlocked_done = 0;
                g_sw_mutated_ok = 0;
                g_sw_new_buf = big2;
                g_sw_new_len = big_sz;
                /* Recreate sw_target.bin as RAW so sweep actually runs batches. */
                ws = NULL;
                ok(vol_unlink(g_v, "sw_target.bin") == 0 &&
                   vol_write_begin(g_v, "sw_target.bin", 0, &ws) && ws &&
                   vol_write_range(ws, 0, big1, big_sz) == 0 &&
                   vol_write_commit(ws) == 0,
                   "reset sw_target.bin to RAW for abort race test");
                vol_write_abort(ws);
                uint64_t ino_t2 = 0;
                ok(vol_find_rc(g_v, "sw_target.bin", &ino_t2) == 1 && ino_t2 != 0,
                   "relocate sw_target.bin inode");
                pthread_mutex_lock(&g_test_lock);
                int src2 = vol_sweep_file_mt(g_v, ino_t2, &sw_ops);
                pthread_mutex_unlock(&g_test_lock);
                ok(g_sw_unlocked_done && g_sw_mutated_ok,
                   "concurrent write replaced sw_target.bin mid-sweep");
                ok(src2 == 1, "concurrently mutated file skipped without overwriting (rc=1)");
                ok(vol_read_named(g_v, "sw_target.bin", &rb, &rbl) == 0 &&
                   rbl == big_sz && memcmp(rb, big2, big_sz) == 0,
                   "concurrently written bytes preserved bit-exact after sweep abort");
                free(rb); rb = NULL;

                /* Test B3: lazy_reclaim unlink defers without blocking vol_sync and
                 * returns all freed blocks via vol_retire_drain_deferred_mt */
                pba_ref_reset(g_v);
                uint64_t free_before_unlink = vol_count_free(g_v);
                ok(vol_unlink(g_v, "sw_target.bin") == 0 &&
                   vol_unlink(g_v, "sw_abort.bin") == 0 &&
                   vol_unlink(g_v, "fg_during_sweep.bin") == 0 &&
                   vol_sync(g_v) == 0,
                   "unlink files and sync under lazy_reclaim=1");
                uint64_t free_after_sync = vol_count_free(g_v);
                ok(vol_retire_deferred_count(g_v) > 0 && !vol_pba_is_ready(g_v),
                   "lazy_reclaim unlink deferred retire records without blocking sync");
                pthread_mutex_lock(&g_test_lock);
                g_sw_mode = 0;
                g_sw_unlocked_done = 1; /* no extra writes during pba_ref drain */
                int drc = vol_retire_drain_deferred_mt(g_v, &sw_ops);
                pthread_mutex_unlock(&g_test_lock);
                ok(drc == 0 && vol_retire_deferred_count(g_v) == 0,
                   "vol_retire_drain_deferred_mt drained all deferred records");
                free_after_drain = vol_count_free(g_v);
                printf("  sweep_mt free_blocks: init=%llu before_unlink=%llu after_sync=%llu after_drain=%llu\n",
                       (unsigned long long)free_before,
                       (unsigned long long)free_before_unlink,
                       (unsigned long long)free_after_sync,
                       (unsigned long long)free_after_drain);
                ok(free_after_sync == free_before_unlink &&
                   free_after_drain > free_before_unlink + 200 &&
                   free_after_drain >= free_before - 512,
                   "deferred drain reclaimed unlinked data blocks back to free_blocks");
                vol_close(g_v);
                g_v = NULL;
                snprintf(cmd, sizeof cmd, "%s/bin/invf-fsck %s >/dev/null",
                         getenv("PWD") ? getenv("PWD") : ".", swimg);
                ok(system(cmd) == 0,
                   "invf-fsck clean after lock-split sweep and deferred reclaim");
            }
            unsetenv("INVFS_SWEEP_MAX_FILE");
            unsetenv("INVFS_LAZY_RECLAIM");
        }
        free(big1);
        free(big2);
    }

out:
    if (g_v) {
        vol_close(g_v);
        g_v = NULL;
    }
    printf("fold_mt_test: %d checks, %d failure(s)\n", checks, failures);
    return failures ? 1 : 0;
}
