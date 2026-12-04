/* invf-plugin-host.c — Worker pool daemon for InvariantFS plugins (ADR-007).
 *
 * Spawns a pool of sandboxed worker processes. Each worker:
 * - Operates in an isolated link map via dlmopen(LM_ID_NEWLM, ...) or dlopen
 * - Connects to a dedicated SPSC shared-memory slot (64 MiB)
 * - Waits on eventfd for incoming commands
 * - Executes commands (e.g. qcow2 containerpack operations) without fork/exec overhead
 * - Writes response and signals back via eventfd
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/statvfs.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <poll.h>
#if defined(__linux__)
#  include <sched.h>
#  include <sys/vfs.h>
#  if defined(__has_include)
#    if __has_include(<linux/landlock.h>)
#      include <linux/landlock.h>
#      if defined(SYS_landlock_create_ruleset) && \
          defined(SYS_landlock_add_rule) && defined(SYS_landlock_restrict_self)
#        define INVF_HOST_HAVE_LANDLOCK 1
#      endif
#    endif
#  endif
#endif

#ifndef CLONE_NEWNET
#define CLONE_NEWNET 0x40000000
#endif
#ifndef CLONE_NEWUSER
#define CLONE_NEWUSER 0x10000000
#endif

#include "core/invf_plugin_ipc.h"
#include "core/ivpack_loader.h"
#include "include/ivpack_api.h"

static volatile sig_atomic_t g_stop = 0;
static char g_cwd_pack_dir[4096];

static void sig_handler(int sig)
{
    (void)sig;
    g_stop = 1;
}

typedef struct worker_plugin {
    char name[INVF_PLUGIN_NAME_MAX];
    char path[INVF_PLUGIN_PATH_MAX];
    void *handle;
    const ivpack_desc *desc;
    uint32_t api_version;       /* desc->api_version, 0 when the desc is absent */
    ivpack_container_cmd_fn cmd_fn;
    ivpack_container_estimate_fn est_fn;
} worker_plugin;

#define MAX_LOADED_PLUGINS 32

static worker_plugin g_plugins[MAX_LOADED_PLUGINS];
static size_t g_num_plugins = 0;

static int worker_path_clean(const char *p)
{
    const char *seg;
    if (!p || !p[0]) return 1;
    for (const unsigned char *u = (const unsigned char *)p; *u; u++) {
        if (*u < 0x20) return 0;
    }
    seg = p;
    while (*seg) {
        const char *slash = strchr(seg, '/');
        size_t len = slash ? (size_t)(slash - seg) : strlen(seg);
        if (len == 2 && seg[0] == '.' && seg[1] == '.')
            return 0;
        if (!slash) break;
        seg = slash + 1;
    }
    return 1;
}

static int worker_has_suffix(const char *p, const char *suf)
{
    size_t lp = strlen(p), ls = strlen(suf);
    return lp >= ls && strcmp(p + lp - ls, suf) == 0;
}

static int worker_path_in_dir(const char *resolved, const char *dir)
{
    char rdir[4096];
    size_t n;
    if (!resolved || !resolved[0] || !dir || !dir[0]) return 0;
    if (!realpath(dir, rdir)) return 0;
    n = strlen(rdir);
    if (n == 1 && rdir[0] == '/') return resolved[0] == '/';
    return strncmp(resolved, rdir, n) == 0 &&
           (resolved[n] == '\0' || resolved[n] == '/');
}

static int worker_path_in_env_list(const char *resolved, const char *list)
{
    char buf[4096];
    char *tok, *save = NULL;
    if (!list || !list[0]) return 0;
    if (snprintf(buf, sizeof buf, "%s", list) >= (int)sizeof buf) return 0;
    for (tok = strtok_r(buf, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
        if (tok[0] && worker_path_in_dir(resolved, tok))
            return 1;
    }
    return 0;
}

static int worker_pack_path_allowed(const char *path, const struct stat *st)
{
    char rpath[4096];
    const char *strict;
    if (!worker_path_clean(path)) return 0;
    if (!worker_has_suffix(path, ".so") && !worker_has_suffix(path, ".ivpack"))
        return 0;
    if (!realpath(path, rpath)) return 0;

    if (worker_path_in_dir(rpath, "/usr/lib/invfs/codecpacks") ||
        worker_path_in_dir(rpath, "/usr/local/lib/invfs/codecpacks") ||
        (g_cwd_pack_dir[0] && worker_path_in_dir(rpath, g_cwd_pack_dir)) ||
        worker_path_in_env_list(rpath, getenv("INVFS_CODECPACKS")) ||
        worker_path_in_env_list(rpath, getenv("INVFS_PLUGIN_ALLOW_DIRS")))
        return 1;

    strict = getenv("INVFS_PLUGIN_STRICT_PACK_DIRS");
    if (strict && strict[0] && strcmp(strict, "0") != 0)
        return 0;

    if (st->st_uid == geteuid()) {
        if (worker_path_in_dir(rpath, "/tmp") ||
            worker_path_in_dir(rpath, "/dev/shm") ||
            worker_path_in_dir(rpath, "/var/tmp") ||
            worker_path_in_dir(rpath, getenv("TMPDIR")) ||
            worker_path_in_dir(rpath, getenv("INVFS_TOOL_SCRATCH")) ||
            worker_path_in_dir(rpath, getenv("INVFS_TEST_SCRATCH")))
            return 1;
    }
    return 0;
}

#ifdef __linux__
static void worker_write_proc(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return;
    ssize_t w = write(fd, val, strlen(val));
    (void)w;
    close(fd);
}
#endif

static void worker_netns(void)
{
#ifdef __linux__
    uid_t uid = getuid();
    gid_t gid = getgid();
    char buf[64];

    if (unshare(CLONE_NEWNET) == 0) return;
    if (errno != EPERM) return;
    if (unshare(CLONE_NEWUSER) != 0) return;
    worker_write_proc("/proc/self/setgroups", "deny\n");
    snprintf(buf, sizeof buf, "0 %d 1\n", (int)uid);
    worker_write_proc("/proc/self/uid_map", buf);
    snprintf(buf, sizeof buf, "0 %d 1\n", (int)gid);
    worker_write_proc("/proc/self/gid_map", buf);
    (void)unshare(CLONE_NEWNET);
#endif
}

static void worker_set_rlimit_cap(int what, uint64_t val)
{
    struct rlimit cur, rl;
    if (getrlimit(what, &cur) != 0) return;
    rl.rlim_cur = (cur.rlim_max != RLIM_INFINITY && val > (uint64_t)cur.rlim_max)
                      ? cur.rlim_max
                      : (rlim_t)val;
    rl.rlim_max = rl.rlim_cur;
    (void)setrlimit(what, &rl);
}

#ifdef INVF_HOST_HAVE_LANDLOCK
static void worker_ll_add_rule(int rfd, uint64_t rights, const char *path)
{
    struct landlock_path_beneath_attr a;
    int pfd;
    if (!path || !path[0]) return;
    pfd = open(path, O_PATH | O_CLOEXEC);
    if (pfd < 0) return;
    a.allowed_access = rights;
    a.parent_fd = pfd;
    (void)syscall(SYS_landlock_add_rule, rfd, LANDLOCK_RULE_PATH_BENEATH, &a, 0);
    close(pfd);
}

static void worker_ll_add_env_list(int rfd, uint64_t rights, const char *list)
{
    char buf[4096];
    char *tok, *save = NULL;
    if (!list || !list[0]) return;
    if (snprintf(buf, sizeof buf, "%s", list) >= (int)sizeof buf) return;
    for (tok = strtok_r(buf, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
        if (tok[0]) worker_ll_add_rule(rfd, rights, tok);
    }
}

static int worker_path_on_9p(const char *path)
{
    struct statfs sfs;
    if (!path || !path[0]) return 0;
    if (statfs(path, &sfs) != 0) return 0;
    return (unsigned long)sfs.f_type == 0x01021997UL; /* V9FS_MAGIC (WSL2 drvfs) */
}

static int worker_env_list_has_9p(const char *list)
{
    char buf[4096];
    char *tok, *save = NULL;
    if (!list || !list[0]) return 0;
    if (snprintf(buf, sizeof buf, "%s", list) >= (int)sizeof buf) return 0;
    for (tok = strtok_r(buf, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
        if (tok[0] && worker_path_on_9p(tok)) return 1;
    }
    return 0;
}

static void worker_landlock_apply(void)
{
    static const char *ro_dirs[] = {
        "/usr/lib", "/usr/lib64", "/lib", "/lib64",
        "/usr/bin", "/bin", "/usr/local/bin", "/usr/local/lib",
        "/usr/lib/invfs/codecpacks", "/usr/local/lib/invfs/codecpacks",
        "/usr/lib/invfs/tools", "/etc/ld.so.conf.d"
    };
    const char *sb_env = getenv("INVFS_PACK_SANDBOX");
    struct landlock_ruleset_attr attr;
    uint64_t handled, ro, rw;
    int abi, rfd;

    if (sb_env && strcmp(sb_env, "0") == 0) return;
    /* Linux Landlock PATH_BENEATH denies opens on 9p/drvfs (WSL2 /mnt/<drive>)
     * with EACCES even after rules are attached; skip Landlock only when
     * a required pack/tool/scratch root actually resides on 9p. */
    if (worker_path_on_9p(g_cwd_pack_dir) ||
        worker_env_list_has_9p(getenv("INVFS_CODECPACKS")) ||
        worker_env_list_has_9p(getenv("INVFS_PLUGIN_ALLOW_DIRS")) ||
        worker_path_on_9p(getenv("INVFS_TOOLS")) ||
        worker_path_on_9p(getenv("INVFS_TOOL_SCRATCH")) ||
        worker_path_on_9p(getenv("INVFS_TEST_SCRATCH")) ||
        worker_path_on_9p(getenv("TMPDIR")))
        return;
    abi = (int)syscall(SYS_landlock_create_ruleset, NULL, 0,
                       LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 1) return;

    handled = LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE |
              LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_WRITE_FILE |
              LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE |
              LANDLOCK_ACCESS_FS_MAKE_CHAR | LANDLOCK_ACCESS_FS_MAKE_DIR |
              LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_MAKE_SOCK |
              LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK |
              LANDLOCK_ACCESS_FS_MAKE_SYM;
#ifdef LANDLOCK_ACCESS_FS_REFER
    if (abi >= 2) handled |= LANDLOCK_ACCESS_FS_REFER;
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) handled |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif
#ifdef LANDLOCK_ACCESS_FS_IOCTL_DEV
    if (abi >= 5) handled |= LANDLOCK_ACCESS_FS_IOCTL_DEV;
#endif
    memset(&attr, 0, sizeof attr);
    attr.handled_access_fs = handled;
    rfd = (int)syscall(SYS_landlock_create_ruleset, &attr, sizeof attr, 0);
    if (rfd < 0) return;

    ro = LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR |
         LANDLOCK_ACCESS_FS_EXECUTE;
    rw = LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR |
         LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_MAKE_REG |
         LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE |
         LANDLOCK_ACCESS_FS_REMOVE_DIR;
#ifdef LANDLOCK_ACCESS_FS_REFER
    if (abi >= 2) rw |= LANDLOCK_ACCESS_FS_REFER;
#endif
#ifdef LANDLOCK_ACCESS_FS_TRUNCATE
    if (abi >= 3) rw |= LANDLOCK_ACCESS_FS_TRUNCATE;
#endif

    for (size_t i = 0; i < sizeof ro_dirs / sizeof ro_dirs[0]; i++)
        worker_ll_add_rule(rfd, ro, ro_dirs[i]);
    worker_ll_add_rule(rfd, LANDLOCK_ACCESS_FS_READ_FILE, "/etc/ld.so.cache");
    worker_ll_add_rule(rfd, LANDLOCK_ACCESS_FS_READ_FILE, "/etc/ld.so.conf");
    worker_ll_add_rule(rfd, LANDLOCK_ACCESS_FS_READ_FILE, "/etc/localtime");
    worker_ll_add_rule(rfd, LANDLOCK_ACCESS_FS_READ_FILE |
                            LANDLOCK_ACCESS_FS_WRITE_FILE, "/dev/null");
    if (g_cwd_pack_dir[0])
        worker_ll_add_rule(rfd, ro, g_cwd_pack_dir);
    worker_ll_add_env_list(rfd, ro, getenv("INVFS_CODECPACKS"));
    worker_ll_add_env_list(rfd, ro, getenv("INVFS_PLUGIN_ALLOW_DIRS"));
    worker_ll_add_rule(rfd, ro, getenv("INVFS_TOOLS"));

    worker_ll_add_rule(rfd, rw, "/tmp");
    worker_ll_add_rule(rfd, rw, "/dev/shm");
    worker_ll_add_rule(rfd, rw, "/var/tmp");
    worker_ll_add_rule(rfd, rw, getenv("TMPDIR"));
    worker_ll_add_rule(rfd, rw, getenv("INVFS_TOOL_SCRATCH"));
    worker_ll_add_rule(rfd, rw, getenv("INVFS_TEST_SCRATCH"));

    (void)syscall(SYS_landlock_restrict_self, rfd, 0);
    close(rfd);
}
#endif

static worker_plugin *find_or_load_plugin(const char *name, const char *path)
{
    struct stat st;

    if (!name || !name[0] || !path || !path[0])
        return NULL;

    for (size_t i = 0; i < g_num_plugins; i++) {
        if (strcmp(g_plugins[i].name, name) == 0) {
            if (strcmp(g_plugins[i].path, path) != 0) {
                fprintf(stderr, "invf-plugin-host: plugin %s path mismatch\n", name);
                return NULL;
            }
            return &g_plugins[i];
        }
    }
    if (g_num_plugins >= MAX_LOADED_PLUGINS)
        return NULL;

    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) ||
        !worker_pack_path_allowed(path, &st)) {
        fprintf(stderr, "invf-plugin-host: plugin %s path invalid or outside allowlist: %s\n", name, path);
        return NULL;
    }

    void *h = NULL;
    if (ivpack_is_archive_file(path)) {
#ifdef LM_ID_NEWLM
        h = ivpack_dlmopen(path, NULL, LM_ID_NEWLM, RTLD_NOW | RTLD_LOCAL);
#else
        h = ivpack_dlmopen(path, NULL, 0, RTLD_NOW | RTLD_LOCAL);
#endif
    } else {
#ifdef LM_ID_NEWLM
        /* Load into isolated link-map namespace */
        h = dlmopen(LM_ID_NEWLM, path, RTLD_NOW | RTLD_LOCAL);
#endif
        if (!h) {
            /* Fallback to standard dlopen */
            h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        }
    }
    if (!h) {
        fprintf(stderr, "invf-plugin-host: load(%s) failed: %s\n", path, dlerror());
        return NULL;
    }

    worker_plugin *p = &g_plugins[g_num_plugins++];
    strncpy(p->name, name, sizeof(p->name) - 1);
    strncpy(p->path, path, sizeof(p->path) - 1);
    p->handle = h;

    ivpack_get_desc_fn desc_fn = (ivpack_get_desc_fn)dlsym(h, "ivpack_get_desc");
    if (desc_fn) {
        p->desc = desc_fn();
        if (p->desc) p->api_version = p->desc->api_version;
    }
    if (p->api_version < IVPACK_API_VERSION_MIN) {
        fprintf(stderr, "invf-plugin-host: plugin %s reports api_version %u "
                        "(need >= %u); refusing to load\n",
                name, p->api_version, (unsigned)IVPACK_API_VERSION_MIN);
        g_num_plugins--;
        dlclose(h);
        return NULL;
    }
    p->cmd_fn = (ivpack_container_cmd_fn)dlsym(h, "ivpack_container_cmd");
    p->est_fn = (ivpack_container_estimate_fn)dlsym(h, "ivpack_container_estimate");

    return p;
}

static void worker_loop(int slot_idx, invf_plugin_slot *slot, int req_efd, int resp_efd, size_t pool_total_size)
{
    (void)slot_idx;
    worker_netns();
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        perror("invf-plugin-host: prctl(PR_SET_NO_NEW_PRIVS)");
    }
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL, 0, 0, 0);
    {
        struct rlimit rl = { 0, 0 };
        setrlimit(RLIMIT_CORE, &rl);
    }
    worker_set_rlimit_cap(RLIMIT_FSIZE, 8ULL << 30);
    worker_set_rlimit_cap(RLIMIT_AS, (uint64_t)pool_total_size + (2ULL << 30));
#ifdef INVF_HOST_HAVE_LANDLOCK
    worker_landlock_apply();
#endif

    while (!g_stop) {
        uint64_t val = 0;
        struct pollfd pfd = { .fd = req_efd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 1000);
        if (pr <= 0) {
            if (pr < 0 && errno != EINTR) break;
            continue;
        }

        if (read(req_efd, &val, sizeof(val)) != sizeof(val))
            continue;

        /* Snapshot request from shared memory to avoid TOCTOU races and force NUL termination */
        invf_plugin_req req;
        memcpy(&req, (const void *)&slot->req, sizeof(req));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        req.pack_name[sizeof(req.pack_name) - 1] = '\0';
        req.pack_path[sizeof(req.pack_path) - 1] = '\0';
        req.in_path[sizeof(req.in_path) - 1] = '\0';
        req.out_path[sizeof(req.out_path) - 1] = '\0';
        req.recipe_path[sizeof(req.recipe_path) - 1] = '\0';
        req.mbr_dir[sizeof(req.mbr_dir) - 1] = '\0';
        req.extract_idx[sizeof(req.extract_idx) - 1] = '\0';

        invf_plugin_resp resp;
        memset(&resp, 0, sizeof(resp));
        resp.req_id = req.req_id;

        if (req.msg_type == INVF_MSG_PING) {
            resp.msg_type = INVF_MSG_PONG;
            resp.status = 0;
        } else if (req.msg_type == INVF_MSG_CONTAINER_CMD) {
            if (!worker_path_clean(req.in_path) || !worker_path_clean(req.out_path) ||
                !worker_path_clean(req.recipe_path) || !worker_path_clean(req.mbr_dir)) {
                resp.status = -EINVAL;
                resp.msg_type = INVF_MSG_ERROR;
                snprintf(resp.err_msg, sizeof(resp.err_msg), "unsafe path in request");
            } else if (req.is_in_memory &&
                ((req.in_buf_len > 0 && !invf_plugin_slot_range_ok(req.in_buf_offset, req.in_buf_len)) ||
                 (req.out_buf_cap > 0 && !invf_plugin_slot_range_ok(req.out_buf_offset, req.out_buf_cap)))) {
                resp.status = -EINVAL;
                resp.msg_type = INVF_MSG_ERROR;
                snprintf(resp.err_msg, sizeof(resp.err_msg), "invalid shared memory buffer range");
            } else {
                worker_plugin *p = find_or_load_plugin(req.pack_name, req.pack_path);
                if (!p || !p->cmd_fn) {
                    resp.status = -1;
                    resp.msg_type = INVF_MSG_ERROR;
                    snprintf(resp.err_msg, sizeof(resp.err_msg), "plugin %s not loaded or lacks cmd_fn", req.pack_name);
                } else {
                    size_t out_len = 0;
                    ivpack_container_args cargs = {
                        .cmd = req.cmd,
                        .in_path = req.in_path[0] ? req.in_path : NULL,
                        .out_path = req.out_path[0] ? req.out_path : NULL,
                        .recipe_path = req.recipe_path[0] ? req.recipe_path : NULL,
                        .mbr_dir = req.mbr_dir[0] ? req.mbr_dir : NULL,
                        .in_buf = (req.is_in_memory && req.in_buf_len > 0) ? (slot->data + req.in_buf_offset) : NULL,
                        .in_len = req.in_buf_len,
                        .out_buf = (req.is_in_memory && req.out_buf_cap > 0) ? (slot->data + req.out_buf_offset) : NULL,
                        .out_cap = req.out_buf_cap,
                        .out_len = &out_len,
                        .err_msg = resp.err_msg,
                        .err_msg_cap = sizeof(resp.err_msg),
                        .extract_idx = req.extract_idx[0] ? req.extract_idx : NULL,
                        /* Only a v2 plugin knows these fields exist; writing them
                         * for a v1 plugin would scribble past the struct it was
                         * compiled against. */
                        .self_path = (p->api_version >= 2) ? p->path : NULL
                    };
                    resp.status = p->cmd_fn(&cargs);
                    if (req.is_in_memory && resp.status == 0 &&
                        (out_len > req.out_buf_cap ||
                         !invf_plugin_slot_range_ok(req.out_buf_offset, out_len))) {
                        resp.status = -EOVERFLOW;
                        resp.out_buf_len = 0;
                        snprintf(resp.err_msg, sizeof(resp.err_msg), "plugin output exceeded slot capacity");
                    } else {
                        resp.out_buf_len = out_len;
                    }
                    resp.msg_type = (resp.status == 0) ? INVF_MSG_RESPONSE : INVF_MSG_ERROR;
                }
            }
        } else if (req.msg_type == INVF_MSG_CONTAINER_EST) {
            if (!req.in_path[0] || !worker_path_clean(req.in_path)) {
                resp.status = -EINVAL;
                resp.msg_type = INVF_MSG_ERROR;
                snprintf(resp.err_msg, sizeof(resp.err_msg), "invalid estimate path");
            } else {
                worker_plugin *p = find_or_load_plugin(req.pack_name, req.pack_path);
                if (!p || !p->est_fn) {
                    resp.status = -1;
                    resp.msg_type = INVF_MSG_ERROR;
                    snprintf(resp.err_msg, sizeof(resp.err_msg), "plugin %s not loaded or lacks est_fn", req.pack_name);
                } else {
                    ivpack_estimate_res eres;
                    memset(&eres, 0, sizeof(eres));
                    resp.status = p->est_fn(req.in_path, &eres);
                    resp.msg_type = (resp.status == 0) ? INVF_MSG_RESPONSE : INVF_MSG_ERROR;
                    resp.est_orig_size = eres.orig_size;
                    resp.est_mbr_size = eres.mbr_size;
                    resp.est_recipe_size = eres.recipe_size;
                    resp.est_eligible = eres.eligible;
                }
            }
        } else {
            resp.status = -2;
            resp.msg_type = INVF_MSG_ERROR;
            snprintf(resp.err_msg, sizeof(resp.err_msg), "unknown msg_type %u", req.msg_type);
        }

        memcpy((void *)&slot->resp, &resp, sizeof(resp));
        __atomic_thread_fence(__ATOMIC_RELEASE);
        slot->worker_seq++;
        slot->state = 2; /* DONE */
        val = 1;
        if (write(resp_efd, &val, sizeof(val)) != sizeof(val)) {
            /* ignore or log */
        }
    }

    close(req_efd);
    close(resp_efd);
    exit(0);
}

typedef struct worker_info {
    pid_t pid;
    int req_efd;
    int resp_efd;
    invf_plugin_slot *slot;
} worker_info;

/* Unix domain control socket for passing eventfds and slot indices to clients */
static int setup_control_socket(const char *sock_path)
{
    struct sockaddr_un addr;
    if (!sock_path || strlen(sock_path) >= sizeof(addr.sun_path))
        return -1;

    unlink(sock_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    if (chmod(sock_path, 0600) != 0) {
        close(fd);
        unlink(sock_path);
        return -1;
    }
    if (listen(fd, 16) < 0) {
        close(fd);
        unlink(sock_path);
        return -1;
    }
    return fd;
}

/* Helper to send 2 file descriptors (req_efd, resp_efd) over unix socket */
static int send_fds(int sock, int fd1, int fd2, int slot_idx)
{
    struct msghdr msg;
    struct iovec iov;
    char buf[CMSG_SPACE(sizeof(int) * 2)];

    iov.iov_base = &slot_idx;
    iov.iov_len = sizeof(slot_idx);

    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = buf;
    msg.msg_controllen = sizeof(buf);

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * 2);

    int *fds = (int *)CMSG_DATA(cmsg);
    fds[0] = fd1;
    fds[1] = fd2;

    return sendmsg(sock, &msg, 0);
}

int main(int argc, char **argv)
{
    int num_workers = 4;
    char default_shm[128];
    char default_sock[512];
    const char *shm_name = NULL;
    const char *sock_path = NULL;

    {
        char cwdbuf[3800];
        if (getcwd(cwdbuf, sizeof cwdbuf)) {
            char cand[4096];
            snprintf(cand, sizeof cand, "%s/tools/codecpacks", cwdbuf);
            if (!realpath(cand, g_cwd_pack_dir))
                g_cwd_pack_dir[0] = '\0';
        }
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            num_workers = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--shm") == 0 && i + 1 < argc) {
            shm_name = argv[++i];
        } else if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        }
    }

    if (!shm_name) {
        if (invf_plugin_default_shm_name(default_shm, sizeof default_shm) != 0) {
            fprintf(stderr, "invf-plugin-host: cannot resolve shm name\n");
            return 1;
        }
        shm_name = default_shm;
    }
    if (!sock_path) {
        if (invf_plugin_default_sock_path(default_sock, sizeof default_sock, 1) != 0) {
            fprintf(stderr, "invf-plugin-host: cannot prepare private control socket directory\n");
            return 1;
        }
        sock_path = default_sock;
    }

    if (num_workers < 1) num_workers = 1;
    if (num_workers > INVF_PLUGIN_MAX_WORKERS) num_workers = INVF_PLUGIN_MAX_WORKERS;

    signal(SIGTERM, sig_handler);
    signal(SIGINT, sig_handler);
    signal(SIGPIPE, SIG_IGN);

    /* Size the pool to the tmpfs that actually backs /dev/shm BEFORE creating
     * anything: a slot is a flat 64 MiB, so the pool is num_workers * 64 MiB,
     * and a container's default 64 MiB /dev/shm cannot hold even one slot plus
     * the header. Measure first, then decide -- creating the object and
     * ftruncate()ing it only to fail leaves a full-size turd behind that fills
     * the tmpfs for everyone after us. */
    {
        struct statvfs sfs;
        if (statvfs("/dev/shm", &sfs) == 0) {
            uint64_t avail = (uint64_t)sfs.f_bavail * (uint64_t)sfs.f_frsize;
            /* keep 1/16 of the tmpfs for everyone else, and pay for the header */
            uint64_t budget = avail - (avail / 16);
            size_t fit = (budget > sizeof(invf_plugin_pool_hdr))
                             ? (size_t)((budget - sizeof(invf_plugin_pool_hdr)) /
                                        sizeof(invf_plugin_slot))
                             : 0;
            if (fit < (size_t)num_workers) {
                fprintf(stderr, "invf-plugin-host: /dev/shm has %llu MiB free, "
                                "a slot is %llu MiB: workers %d -> %zu\n",
                        (unsigned long long)(avail >> 20),
                        (unsigned long long)(sizeof(invf_plugin_slot) >> 20),
                        num_workers, fit);
                num_workers = (int)fit;
            }
        }
    }
    if (num_workers < 1) {
        fprintf(stderr, "invf-plugin-host: /dev/shm is too small for even one "
                        "%llu MiB slot (mount a bigger tmpfs on /dev/shm, or "
                        "build with a smaller INVF_PLUGIN_SLOT_SIZE)\n",
                (unsigned long long)(sizeof(invf_plugin_slot) >> 20));
        return 1;
    }

    /* Allocate shared memory (owner-only 0600) */
    shm_unlink(shm_name);
    int shm_fd = shm_open(shm_name, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (shm_fd < 0) {
        perror("shm_open");
        return 1;
    }
    if (fchmod(shm_fd, 0600) != 0) {
        perror("fchmod");
        close(shm_fd);
        shm_unlink(shm_name);
        return 1;
    }

    size_t total_size = sizeof(invf_plugin_pool_hdr) + (size_t)num_workers * sizeof(invf_plugin_slot);
    if (ftruncate(shm_fd, (off_t)total_size) < 0) {
        fprintf(stderr, "invf-plugin-host: ftruncate(%s, %zu): %s\n",
                shm_name, total_size, strerror(errno));
        close(shm_fd);
        shm_unlink(shm_name);
        return 1;
    }

    void *pool_mem = mmap(NULL, total_size, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (pool_mem == MAP_FAILED) {
        fprintf(stderr, "invf-plugin-host: mmap(%zu): %s\n", total_size, strerror(errno));
        close(shm_fd);
        shm_unlink(shm_name);
        return 1;
    }

    invf_plugin_pool_hdr *hdr = (invf_plugin_pool_hdr *)pool_mem;
    memset(hdr, 0, sizeof(*hdr));
    hdr->magic = INVF_PLUGIN_IPC_MAGIC;
    hdr->version = INVF_PLUGIN_IPC_VERSION;
    hdr->num_slots = num_workers;
    hdr->total_size = total_size;
    hdr->daemon_pid = getpid();
    hdr->daemon_alive = 1;

    worker_info workers[INVF_PLUGIN_MAX_WORKERS];
    uint8_t *slot_base = (uint8_t *)pool_mem + sizeof(invf_plugin_pool_hdr);

    for (int i = 0; i < num_workers; i++) {
        workers[i].slot = (invf_plugin_slot *)(slot_base + (size_t)i * sizeof(invf_plugin_slot));
        memset(workers[i].slot, 0, sizeof(invf_plugin_slot));

        workers[i].req_efd = eventfd(0, EFD_CLOEXEC);
        workers[i].resp_efd = eventfd(0, EFD_CLOEXEC);

        pid_t pid = fork();
        if (pid == 0) {
            /* Worker process */
            close(shm_fd);
            for (int j = 0; j < i; j++) {
                close(workers[j].req_efd);
                close(workers[j].resp_efd);
            }
            worker_loop(i, workers[i].slot, workers[i].req_efd, workers[i].resp_efd, total_size);
            _exit(0);
        }
        workers[i].pid = pid;
    }

    int ctrl_fd = setup_control_socket(sock_path);
    if (ctrl_fd < 0) {
        fprintf(stderr, "invf-plugin-host: failed to bind control socket %s\n", sock_path);
    }

    printf("invf-plugin-host: running with %d workers, shm=%s, sock=%s\n", num_workers, shm_name, sock_path);
    fflush(stdout);

    int next_slot = 0;
    while (!g_stop && ctrl_fd >= 0) {
        struct pollfd pfd = { .fd = ctrl_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0) continue;

        int client_sock = accept(ctrl_fd, NULL, NULL);
        if (client_sock >= 0) {
            if (invf_plugin_check_peercred(client_sock) == 0) {
                int assigned = next_slot;
                next_slot = (next_slot + 1) % num_workers;
                send_fds(client_sock, workers[assigned].req_efd, workers[assigned].resp_efd, assigned);
            } else {
                fprintf(stderr, "invf-plugin-host: rejected unauthorized peer on control socket\n");
            }
            close(client_sock);
        }
    }

    /* Cleanup */
    hdr->daemon_alive = 0;
    for (int i = 0; i < num_workers; i++) {
        if (workers[i].pid > 0) {
            kill(workers[i].pid, SIGTERM);
            waitpid(workers[i].pid, NULL, 0);
            close(workers[i].req_efd);
            close(workers[i].resp_efd);
        }
    }

    if (ctrl_fd >= 0) close(ctrl_fd);
    unlink(sock_path);
    munmap(pool_mem, total_size);
    close(shm_fd);
    shm_unlink(shm_name);

    return 0;
}
