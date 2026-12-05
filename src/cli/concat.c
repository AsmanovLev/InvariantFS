/*
 * concat.c — concatenate regular files on the same mounted filesystem
 *
 *   invf-concat [-h|--help] [-v|--version] [--] <file1> <file2> [... <fileN>] <out>
 *
 * Uses copy_file_range(2) to stitch input files sequentially into a staging
 * file in the destination's parent directory, then atomically renames it into
 * place. All inputs and the output directory must reside on the same
 * filesystem (st_dev).
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "invarifs.h"

typedef struct {
    const char *path;
    int fd;
    off_t size;
} concat_input_t;

static void print_usage(void)
{
    fprintf(stderr,
            "usage: invf-concat [-h|--help] [-v|--version] [--] <file1> <file2> [... <fileN>] <out>\n");
}

static void print_version(const char *prog)
{
    fprintf(stderr, "%s version %s (build %s)\n  Author: %s\n  License: %s\n",
            prog, INVFS_VERSION_STRING, INVFS_BUILD_DATE,
            INVFS_AUTHOR_NAME, INVFS_LICENSE);
}

static char *parent_dir_of(const char *path)
{
    const char *slash = strrchr(path, '/');
    if (!slash) {
        return strdup(".");
    }
    if (slash == path) {
        return strdup("/");
    }
    size_t dir_len = (size_t)(slash - path);
    while (dir_len > 1 && path[dir_len - 1] == '/') {
        dir_len--;
    }
    char *dir = (char *)malloc(dir_len + 1);
    if (!dir) {
        return NULL;
    }
    memcpy(dir, path, dir_len);
    dir[dir_len] = '\0';
    return dir;
}

static int parse_args(int argc, char **argv, const char ***out_pos, size_t *out_npos)
{
    const char **pos = (const char **)calloc((size_t)(argc > 0 ? argc : 1), sizeof(char *));
    if (!pos) {
        fprintf(stderr, "invf-concat: out of memory\n");
        return 1;
    }

    size_t npos = 0;
    int end_of_opts = 0;
    for (int i = 1; i < argc; i++) {
        if (!end_of_opts && strcmp(argv[i], "--") == 0) {
            end_of_opts = 1;
            continue;
        }
        if (!end_of_opts && argv[i][0] == '-' && argv[i][1] != '\0') {
            if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
                print_usage();
                free(pos);
                return 2;
            }
            if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
                print_version(argv[0]);
                free(pos);
                return 0;
            }
            fprintf(stderr, "invf-concat: unknown option '%s'\n", argv[i]);
            print_usage();
            free(pos);
            return 2;
        }
        pos[npos++] = argv[i];
    }

    if (npos < 3) {
        print_usage();
        free(pos);
        return 2;
    }

    *out_pos = pos;
    *out_npos = npos;
    return -1; /* continue execution */
}

int main(int argc, char **argv)
{
    const char **pos = NULL;
    size_t npos = 0;
    int rc = parse_args(argc, argv, &pos, &npos);
    if (rc >= 0) {
        return rc;
    }

    size_t n_in = npos - 1;
    const char *out_path = pos[npos - 1];
    char *dst_dir = NULL;
    char *tmp_path = NULL;
    concat_input_t *inputs = NULL;
    int out_fd = -1;
    int tmp_created = 0;

    if (out_path[0] == '\0') {
        fprintf(stderr, "invf-concat: empty output path\n");
        goto fail;
    }
    if (out_path[strlen(out_path) - 1] == '/') {
        fprintf(stderr, "invf-concat: %s: %s\n", out_path, strerror(EISDIR));
        goto fail;
    }

    struct stat out_st;
    if (stat(out_path, &out_st) == 0) {
        if (S_ISDIR(out_st.st_mode)) {
            fprintf(stderr, "invf-concat: %s: %s\n", out_path, strerror(EISDIR));
            goto fail;
        }
    } else if (errno != ENOENT) {
        fprintf(stderr, "invf-concat: %s: %s\n", out_path, strerror(errno));
        goto fail;
    }

    dst_dir = parent_dir_of(out_path);
    if (!dst_dir) {
        fprintf(stderr, "invf-concat: out of memory\n");
        goto fail;
    }

    struct stat dst_dir_st;
    if (stat(dst_dir, &dst_dir_st) != 0) {
        fprintf(stderr, "invf-concat: %s: %s\n", dst_dir, strerror(errno));
        goto fail;
    }
    if (!S_ISDIR(dst_dir_st.st_mode)) {
        fprintf(stderr, "invf-concat: %s: %s\n", dst_dir, strerror(ENOTDIR));
        goto fail;
    }

    inputs = (concat_input_t *)calloc(n_in, sizeof(*inputs));
    if (!inputs) {
        fprintf(stderr, "invf-concat: out of memory\n");
        goto fail;
    }
    for (size_t i = 0; i < n_in; i++) {
        inputs[i].path = pos[i];
        inputs[i].fd = -1;
    }

    const uint64_t max_off = (sizeof(off_t) >= 8)
                             ? (uint64_t)INT64_MAX
                             : (uint64_t)INT32_MAX;
    uint64_t total_size = 0;

    for (size_t i = 0; i < n_in; i++) {
        const char *in_path = inputs[i].path;
        struct stat st;
        if (stat(in_path, &st) != 0) {
            fprintf(stderr, "invf-concat: %s: %s\n", in_path, strerror(errno));
            goto fail;
        }
        if (!S_ISREG(st.st_mode)) {
            fprintf(stderr, "invf-concat: %s: %s\n", in_path,
                    S_ISDIR(st.st_mode) ? strerror(EISDIR) : "not a regular file");
            goto fail;
        }
        if (st.st_dev != dst_dir_st.st_dev) {
            fprintf(stderr,
                    "invf-concat: '%s' is on a different filesystem from '%s'; "
                    "all files must be on the same filesystem\n",
                    in_path, dst_dir);
            goto fail;
        }
        if (st.st_size < 0) {
            fprintf(stderr, "invf-concat: '%s': invalid negative size\n", in_path);
            goto fail;
        }

        uint64_t sz = (uint64_t)st.st_size;
        if (sz > max_off - total_size) {
            fprintf(stderr, "invf-concat: total output size overflows off_t\n");
            goto fail;
        }
        total_size += sz;
        inputs[i].size = st.st_size;
    }

    const char *tmpl_name = ".invf-concat.XXXXXX";
    size_t dir_len = strlen(dst_dir);
    int need_slash = (dir_len > 0 && dst_dir[dir_len - 1] != '/');
    size_t tmp_cap = dir_len + (size_t)need_slash + strlen(tmpl_name) + 1;
    tmp_path = (char *)malloc(tmp_cap);
    if (!tmp_path) {
        fprintf(stderr, "invf-concat: out of memory\n");
        goto fail;
    }
    snprintf(tmp_path, tmp_cap, "%s%s%s",
             dst_dir, need_slash ? "/" : "", tmpl_name);

    out_fd = mkstemp(tmp_path);
    if (out_fd < 0) {
        fprintf(stderr, "invf-concat: mkstemp(%s): %s\n", tmp_path, strerror(errno));
        goto fail;
    }
    tmp_created = 1;

    mode_t mask = umask(0);
    umask(mask);
    if (fchmod(out_fd, (mode_t)(0666 & ~mask)) != 0 &&
        errno != ENOSYS && errno != ENOTSUP) {
        fprintf(stderr, "invf-concat: fchmod(%s): %s\n", tmp_path, strerror(errno));
        goto fail;
    }

    off_t off_out = 0;
    for (size_t i = 0; i < n_in; i++) {
        struct stat st;
        int fd = open(inputs[i].path, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "invf-concat: %s: %s\n", inputs[i].path, strerror(errno));
            goto fail;
        }
        inputs[i].fd = fd;
        if (fstat(fd, &st) != 0) {
            fprintf(stderr, "invf-concat: %s: %s\n", inputs[i].path, strerror(errno));
            goto fail;
        }
        if (!S_ISREG(st.st_mode) || st.st_dev != dst_dir_st.st_dev) {
            fprintf(stderr, "invf-concat: %s changed incompatibly\n", inputs[i].path);
            goto fail;
        }
        off_t off_in = 0;
        off_t remaining = inputs[i].size;
        while (remaining > 0) {
            size_t chunk = (remaining > (off_t)SSIZE_MAX)
                           ? (size_t)SSIZE_MAX
                           : (size_t)remaining;
            ssize_t n = copy_file_range(fd, &off_in,
                                        out_fd, &off_out, chunk, 0);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fprintf(stderr, "invf-concat: copy_file_range(%s -> %s): %s\n",
                        inputs[i].path, tmp_path, strerror(errno));
                goto fail;
            }
            if (n == 0) {
                fprintf(stderr, "invf-concat: unexpected EOF on '%s'\n",
                        inputs[i].path);
                goto fail;
            }
            remaining -= (off_t)n;
        }
        close(fd);
        inputs[i].fd = -1;
    }

    while (fsync(out_fd) != 0) {
        if (errno == EINTR) {
            continue;
        }
        if (errno == EINVAL || errno == ENOTSUP) {
            break;
        }
        fprintf(stderr, "invf-concat: fsync(%s): %s\n", tmp_path, strerror(errno));
        goto fail;
    }

    if (close(out_fd) != 0) {
        int saved_errno = errno;
        out_fd = -1;
        fprintf(stderr, "invf-concat: close(%s): %s\n", tmp_path, strerror(saved_errno));
        goto fail;
    }
    out_fd = -1;

    for (size_t i = 0; i < n_in; i++) {
        if (inputs[i].fd >= 0) {
            close(inputs[i].fd);
            inputs[i].fd = -1;
        }
    }

    if (rename(tmp_path, out_path) != 0) {
        fprintf(stderr, "invf-concat: rename(%s -> %s): %s\n",
                tmp_path, out_path, strerror(errno));
        goto fail;
    }
    tmp_created = 0;

    free(tmp_path);
    free(inputs);
    free(dst_dir);
    free(pos);
    return 0;

fail:
    if (out_fd >= 0) {
        close(out_fd);
    }
    if (tmp_created && tmp_path) {
        unlink(tmp_path);
    }
    if (inputs) {
        for (size_t i = 0; i < n_in; i++) {
            if (inputs[i].fd >= 0) {
                close(inputs[i].fd);
            }
        }
    }
    free(tmp_path);
    free(inputs);
    free(dst_dir);
    free(pos);
    return 1;
}
