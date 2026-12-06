/*
 * invf-fold.c — offline delta fold & base-tree orphan collector for InvariantFS
 *
 *   invf-fold <image> [--force|-f] [--orphans|-o] [--orphans-only]
 *                     [--dry-run|-n] [--quiet|-q] [--version|-v] [--help|-h]
 *
 * Opens the InvariantFS metadata volume offline (honouring INVFS_DEV1 for
 * two-device volumes):
 *   - Default: folds the metadata delta log into the B+-tree base when D2
 *     thresholds are met (64 MiB payload, 262,144 records, or oldest record
 *     >= 3600 s). Use --force to fold any non-empty delta unconditionally.
 *   - With --orphans (-o): runs a full-pool orphan base-page collection pass
 *     (vol_reclaim_orphans_full) to recover all unreachable BPG3 pages without
 *     rewriting or recompressing data segments.
 *   - With --orphans-only: skips folding the delta and runs full orphan
 *     collection only.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <signal.h>

#include "invarifs.h"
#include "volume.h"
#include "vol_delta.h"
#include "vol_reclaim.h"

static invfs_volume *g_vol = NULL;
static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
    (void)sig;
    g_stop = 1;
    if (g_vol)
        vol_bg_abort(g_vol);
}

static void usage(const char *a0)
{
    fprintf(stderr,
            "usage: %s <image> [options]\n"
            "\n"
            "Options:\n"
            "  -f, --force         Fold even if delta is below trigger thresholds\n"
            "  -o, --orphans       Drain all unreachable BPG3 base pages after fold\n"
            "      --orphans-only  Run full BPG3 orphan collection without folding\n"
            "  -n, --dry-run       Inspect delta and thresholds without modifying volume\n"
            "  -q, --quiet         Suppress informational progress output\n"
            "  -v, --version       Print version information and exit\n"
            "  -h, --help          Show this help message and exit\n",
            a0);
}

int main(int argc, char **argv)
{
    const char *img = NULL;
    int force = 0;
    int orphans = 0;
    int orphans_only = 0;
    int dry_run = 0;
    int quiet = 0;
    int err = 0;
    int exit_rc = 0;
    uint64_t records_before = 0, bytes_before = 0;
    uint64_t records_after = 0, bytes_after = 0;
    uint64_t tb = 0, tr = 0, ta = 0;
    uint64_t rf0 = 0, sf0 = 0, rf1 = 0, sf1 = 0;
    uint64_t freed_orphans = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
        if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("%s version %s (build %s)\n  Author: %s\n  License: %s\n",
                   argv[0], INVFS_VERSION_STRING, INVFS_BUILD_DATE,
                   INVFS_AUTHOR_NAME, INVFS_LICENSE);
            return 0;
        }
        if (strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--force") == 0) {
            force = 1;
        } else if (strcmp(argv[i], "-o") == 0 ||
                   strcmp(argv[i], "--orphans") == 0) {
            orphans = 1;
        } else if (strcmp(argv[i], "--orphans-only") == 0) {
            orphans = 1;
            orphans_only = 1;
        } else if (strcmp(argv[i], "-n") == 0 ||
                   strcmp(argv[i], "--dry-run") == 0) {
            dry_run = 1;
        } else if (strcmp(argv[i], "-q") == 0 ||
                   strcmp(argv[i], "--quiet") == 0) {
            quiet = 1;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "invf-fold: unknown option '%s'\n", argv[i]);
            usage(argv[0]);
            return 2;
        } else if (!img) {
            img = argv[i];
        } else {
            fprintf(stderr, "invf-fold: unexpected extra argument '%s'\n",
                    argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    if (!img) {
        usage(argv[0]);
        return 2;
    }

    if (dry_run) {
        if (setenv("INVFS_OPEN_RO", "1", 1) != 0) {
            perror("setenv");
            return 1;
        }
    }

    g_vol = vol_open(img, &err);
    if (!g_vol) {
        fprintf(stderr, "invf-fold: failed to open '%s' (err=%d)\n", img, err);
        return 1;
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    vol_delta_stats(g_vol, &records_before, NULL, &bytes_before);
    vol_fold_trigger(&tb, &tr, &ta);
    (void)vol_zone_free(g_vol, &rf0, NULL, &sf0, NULL);

    if (!quiet) {
        printf("invf-fold: %s: delta=%llu record(s) (%.2f MiB), "
               "free=%llu block(s) (%.2f GiB)%s\n",
               img,
               (unsigned long long)records_before,
               (double)bytes_before / (1024.0 * 1024.0),
               (unsigned long long)(rf0 + sf0),
               (double)(rf0 + sf0) * (double)INVFS_BLOCK_SIZE /
                   (1024.0 * 1024.0 * 1024.0),
               dry_run ? " [dry-run]" : "");
    }

    if (dry_run) {
        int needed = vol_fold_needed(g_vol);
        if (!quiet) {
            printf("invf-fold: plan: fold=%s (triggers: %llu recs / %llu MiB / %llu s), "
                   "orphans=%s\n",
                   orphans_only ? "skip (--orphans-only)"
                                : (records_before == 0 ? "no-op (empty)"
                                   : (force ? "yes (--force)"
                                      : (needed ? "yes (threshold met)"
                                                : "skip (below threshold)"))),
                   (unsigned long long)tr, (unsigned long long)(tb >> 20),
                   (unsigned long long)ta,
                   orphans ? "yes (full BPG3 scan)" : "slice-only");
        }
        vol_close(g_vol);
        g_vol = NULL;
        return 0;
    }

    if (!orphans_only) {
        if (records_before == 0) {
            if (!quiet)
                printf("invf-fold: delta is empty; nothing to fold.\n");
        } else if (force) {
            if (vol_fold(g_vol) != 0) {
                fprintf(stderr, "invf-fold: forced fold failed\n");
                exit_rc = 1;
            }
        } else {
            int frc = vol_fold_request(g_vol);
            if (frc < 0) {
                fprintf(stderr, "invf-fold: fold request failed\n");
                exit_rc = 1;
            } else if (frc == 0 && !quiet) {
                printf("invf-fold: below fold thresholds "
                       "(use --force to fold unconditionally)\n");
            }
        }
    }

    if (exit_rc == 0 && orphans && !g_stop) {
        if (!quiet)
            printf("invf-fold: running full BPG3 orphan reclaim...\n");
        if (vol_reclaim_orphans_full(g_vol, &freed_orphans) < 0) {
            fprintf(stderr, "invf-fold: orphan reclaim failed%s\n",
                    g_stop ? " (interrupted)" : "");
            exit_rc = 1;
        }
    }

    vol_delta_stats(g_vol, &records_after, NULL, &bytes_after);
    (void)vol_zone_free(g_vol, &rf1, NULL, &sf1, NULL);

    if (!quiet) {
        int64_t diff_blocks = (int64_t)(rf1 + sf1) - (int64_t)(rf0 + sf0);
        printf("invf-fold: done: delta=%llu -> %llu record(s), "
               "orphans_freed=%llu page(s), free=%llu block(s) (%+lld block(s), "
               "%+.2f GiB)\n",
               (unsigned long long)records_before,
               (unsigned long long)records_after,
               (unsigned long long)freed_orphans,
               (unsigned long long)(rf1 + sf1),
               (long long)diff_blocks,
               (double)diff_blocks * (double)INVFS_BLOCK_SIZE /
                   (1024.0 * 1024.0 * 1024.0));
    }

    vol_close(g_vol);
    g_vol = NULL;
    return exit_rc;
}
