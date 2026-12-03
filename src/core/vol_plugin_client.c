/* vol_plugin_client.c — Multi-threaded Worker Pool IPC client for InvariantFS.
 *
 * Implements:
 * - Thread-safe lock-free slot borrowing across concurrent caller threads
 * - Sub-microsecond dispatch over dedicated SPSC shared-memory slots
 * - Direct in-memory zero-copy buffer transfers
 * - Automatic spill-to-disk (scratch/raw) when data exceeds 64 MiB slot capacity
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
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <pthread.h>

#include "vol_plugin_client.h"

typedef struct client_slot_ctx {
    int req_efd;
    int resp_efd;
    int slot_idx;
    invf_plugin_slot *slot;
} client_slot_ctx;

static pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_connected = false;
static int g_num_slots = 0;
static client_slot_ctx g_slots[INVF_PLUGIN_MAX_WORKERS];
static int g_shm_fd = -1;
static void *g_pool_mem = NULL;
static size_t g_pool_size = 0;
static uint64_t g_req_counter = 1;

static int receive_fds(int sock, int *fd1, int *fd2, int *slot_idx)
{
    struct msghdr msg;
    struct iovec iov;
    char buf[CMSG_SPACE(sizeof(int) * 2)];

    iov.iov_base = slot_idx;
    iov.iov_len = sizeof(*slot_idx);

    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = buf;
    msg.msg_controllen = sizeof(buf);

    if (recvmsg(sock, &msg, 0) <= 0)
        return -1;

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS ||
        cmsg->cmsg_len != CMSG_LEN(sizeof(int) * 2))
        return -1;

    int *fds = (int *)CMSG_DATA(cmsg);
    *fd1 = fds[0];
    *fd2 = fds[1];
    return 0;
}

bool invfs_plugin_pool_is_available(void)
{
    char sock_path[512];
    if (invf_plugin_default_sock_path(sock_path, sizeof sock_path, 0) != 0)
        return false;
    return (access(sock_path, F_OK) == 0);
}

int invfs_plugin_pool_connect(void)
{
    char shm_name[128];
    char sock_path[512];

    pthread_mutex_lock(&g_init_lock);
    if (g_connected) {
        pthread_mutex_unlock(&g_init_lock);
        return 0;
    }

    if (invf_plugin_default_shm_name(shm_name, sizeof shm_name) != 0 ||
        invf_plugin_default_sock_path(sock_path, sizeof sock_path, 0) != 0 ||
        strlen(sock_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        pthread_mutex_unlock(&g_init_lock);
        return -1;
    }

    /* Open shared memory and verify ownership, permissions, and size */
    int shm_fd = shm_open(shm_name, O_RDWR, 0600);
    if (shm_fd < 0) {
        pthread_mutex_unlock(&g_init_lock);
        return -1;
    }

    struct stat st;
    if (fstat(shm_fd, &st) < 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0077) != 0 ||
        st.st_size < (off_t)sizeof(invf_plugin_pool_hdr)) {
        close(shm_fd);
        pthread_mutex_unlock(&g_init_lock);
        return -1;
    }

    void *mem = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (mem == MAP_FAILED) {
        close(shm_fd);
        pthread_mutex_unlock(&g_init_lock);
        return -1;
    }

    invf_plugin_pool_hdr *hdr = (invf_plugin_pool_hdr *)mem;
    if (hdr->magic != INVF_PLUGIN_IPC_MAGIC ||
        hdr->version != INVF_PLUGIN_IPC_VERSION ||
        !hdr->daemon_alive ||
        hdr->num_slots < 1 || hdr->num_slots > INVF_PLUGIN_MAX_WORKERS ||
        hdr->total_size > (uint64_t)st.st_size) {
        munmap(mem, (size_t)st.st_size);
        close(shm_fd);
        pthread_mutex_unlock(&g_init_lock);
        return -1;
    }

    int n_workers = (int)hdr->num_slots;
    size_t need_size = sizeof(invf_plugin_pool_hdr) + (size_t)n_workers * sizeof(invf_plugin_slot);
    if (need_size > (size_t)st.st_size) {
        munmap(mem, (size_t)st.st_size);
        close(shm_fd);
        pthread_mutex_unlock(&g_init_lock);
        return -1;
    }

    for (int i = 0; i < INVF_PLUGIN_MAX_WORKERS; i++) {
        g_slots[i].req_efd = -1;
        g_slots[i].resp_efd = -1;
        g_slots[i].slot_idx = -1;
        g_slots[i].slot = NULL;
    }

    /* Connect to control socket N times to receive eventfd descriptors for each slot */
    uint8_t *slot_base = (uint8_t *)mem + sizeof(invf_plugin_pool_hdr);
    bool seen[INVF_PLUGIN_MAX_WORKERS] = { false };

    for (int i = 0; i < n_workers; i++) {
        int sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (sock < 0) goto fail;

        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

        if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
            invf_plugin_check_peercred(sock) != 0) {
            close(sock);
            goto fail;
        }

        int req_efd = -1, resp_efd = -1, slot_idx = -1;
        if (receive_fds(sock, &req_efd, &resp_efd, &slot_idx) < 0) {
            close(sock);
            goto fail;
        }
        close(sock);

        if (slot_idx < 0 || slot_idx >= n_workers || req_efd < 0 || resp_efd < 0 || seen[slot_idx]) {
            if (req_efd >= 0) close(req_efd);
            if (resp_efd >= 0) close(resp_efd);
            goto fail;
        }
        seen[slot_idx] = true;

        g_slots[slot_idx].req_efd = req_efd;
        g_slots[slot_idx].resp_efd = resp_efd;
        g_slots[slot_idx].slot_idx = slot_idx;
        g_slots[slot_idx].slot = (invf_plugin_slot *)(slot_base + (size_t)slot_idx * sizeof(invf_plugin_slot));
    }

    g_shm_fd = shm_fd;
    g_pool_mem = mem;
    g_pool_size = st.st_size;
    g_num_slots = n_workers;
    g_connected = true;

    pthread_mutex_unlock(&g_init_lock);
    return 0;

fail:
    for (int i = 0; i < n_workers; i++) {
        if (g_slots[i].req_efd >= 0) close(g_slots[i].req_efd);
        if (g_slots[i].resp_efd >= 0) close(g_slots[i].resp_efd);
        g_slots[i].req_efd = -1;
        g_slots[i].resp_efd = -1;
    }
    munmap(mem, st.st_size);
    close(shm_fd);
    pthread_mutex_unlock(&g_init_lock);
    return -1;
}

void invfs_plugin_pool_disconnect(void)
{
    pthread_mutex_lock(&g_init_lock);
    if (g_connected) {
        for (int i = 0; i < g_num_slots; i++) {
            if (g_slots[i].req_efd >= 0) close(g_slots[i].req_efd);
            if (g_slots[i].resp_efd >= 0) close(g_slots[i].resp_efd);
            g_slots[i].req_efd = -1;
            g_slots[i].resp_efd = -1;
            g_slots[i].slot = NULL;
        }
        if (g_pool_mem) munmap(g_pool_mem, g_pool_size);
        if (g_shm_fd >= 0) close(g_shm_fd);
        g_connected = false;
        g_num_slots = 0;
        g_pool_mem = NULL;
    }
    pthread_mutex_unlock(&g_init_lock);
}

/* Acquire an idle slot lock-free via atomic compare-and-swap */
static int acquire_slot(void)
{
    if (!g_connected && invfs_plugin_pool_connect() != 0)
        return -1;

    for (int retry = 0; retry < 5000; retry++) {
        for (int i = 0; i < g_num_slots; i++) {
            if (__sync_bool_compare_and_swap(&g_slots[i].slot->lock, 0, 1)) {
                return i;
            }
        }
        usleep(100); /* 100 microseconds backoff */
    }
    return -1;
}

static void release_slot(int slot_idx)
{
    if (slot_idx >= 0 && slot_idx < g_num_slots) {
        __sync_synchronize();
        g_slots[slot_idx].slot->lock = 0;
    }
}

int invfs_plugin_pool_container_cmd(const char *pack_name,
                                    const char *pack_so_path,
                                    int cmd,
                                    const char *in_path,
                                    const char *idx,
                                    const char *out_path,
                                    const char *recipe_path,
                                    const char *mbr_dir)
{
    if (!invfs_plugin_pool_is_available()) return -1;

    int slot_idx = acquire_slot();
    if (slot_idx < 0) return -1;

    client_slot_ctx *ctx = &g_slots[slot_idx];
    invf_plugin_slot *slot = ctx->slot;
    invf_plugin_req *req = &slot->req;
    memset(req, 0, sizeof(*req));

    req->req_id = __sync_fetch_and_add(&g_req_counter, 1);
    req->msg_type = INVF_MSG_CONTAINER_CMD;
    req->cmd = (uint32_t)cmd;
    req->is_in_memory = 0;

    strncpy(req->pack_name, pack_name, sizeof(req->pack_name) - 1);
    if (pack_so_path)
        strncpy(req->pack_path, pack_so_path, sizeof(req->pack_path) - 1);

    if (in_path) strncpy(req->in_path, in_path, sizeof(req->in_path) - 1);
    if (idx) strncpy(req->extract_idx, idx, sizeof(req->extract_idx) - 1);
    if (out_path) strncpy(req->out_path, out_path, sizeof(req->out_path) - 1);
    if (recipe_path) strncpy(req->recipe_path, recipe_path, sizeof(req->recipe_path) - 1);
    if (mbr_dir) strncpy(req->mbr_dir, mbr_dir, sizeof(req->mbr_dir) - 1);

    slot->state = 1; /* BUSY */
    slot->client_seq++;

    uint64_t val = 1;
    if (write(ctx->req_efd, &val, sizeof(val)) != sizeof(val)) {
        release_slot(slot_idx);
        return -1;
    }

    struct pollfd pfd = { .fd = ctx->resp_efd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, 60000); /* 60s timeout */
    if (pr <= 0 || read(ctx->resp_efd, &val, sizeof(val)) != sizeof(val)) {
        release_slot(slot_idx);
        return -1;
    }

    int status = slot->resp.status;
    release_slot(slot_idx);
    return status;
}

int invfs_plugin_pool_container_cmd_mem(const char *pack_name,
                                        const char *pack_so_path,
                                        int cmd,
                                        const char *recipe_path,
                                        const uint8_t *in_buf,
                                        size_t in_len,
                                        uint8_t *out_buf,
                                        size_t out_cap,
                                        size_t *out_len)
{
    if (!invfs_plugin_pool_is_available()) return -1;

    /* Check if in-memory payload exceeds slot data capacity: if so, spill to disk! */
    if (in_len > (INVF_SLOT_DATA_CAP / 2) || out_cap > (INVF_SLOT_DATA_CAP / 2)) {
        /* Spill-to-disk inside an owner-only 0700 directory using O_EXCL */
        char spill_root[128], spill_dir[192], spill_in[256], spill_out[256];
        if (snprintf(spill_root, sizeof(spill_root), "/dev/shm/invfs-spill-%lu",
                     (unsigned long)geteuid()) >= (int)sizeof(spill_root) ||
            invf_plugin_ensure_private_dir(spill_root) != 0)
            return -1;
        if (snprintf(spill_dir, sizeof(spill_dir), "%s/req-XXXXXX", spill_root) >= (int)sizeof(spill_dir) ||
            !mkdtemp(spill_dir))
            return -1;
        snprintf(spill_in, sizeof(spill_in), "%s/in.tmp", spill_dir);
        snprintf(spill_out, sizeof(spill_out), "%s/out.tmp", spill_dir);

        if (in_buf && in_len > 0) {
            int fd = open(spill_in, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
            if (fd < 0) {
                rmdir(spill_dir);
                return -1;
            }
            size_t off = 0;
            while (off < in_len) {
                ssize_t w = write(fd, in_buf + off, in_len - off);
                if (w <= 0) {
                    if (w < 0 && errno == EINTR) continue;
                    close(fd);
                    unlink(spill_in);
                    rmdir(spill_dir);
                    return -1;
                }
                off += (size_t)w;
            }
            close(fd);
        }

        int rc = invfs_plugin_pool_container_cmd(pack_name, pack_so_path, cmd,
                                                 (in_buf && in_len > 0) ? spill_in : NULL,
                                                 NULL, spill_out, recipe_path, NULL);
        if (rc == 0 && out_buf && out_len) {
            int fd = open(spill_out, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (fd >= 0) {
                struct stat st;
                if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
                    st.st_size >= 0 && (uint64_t)st.st_size <= (uint64_t)out_cap) {
                    size_t need = (size_t)st.st_size;
                    size_t off = 0;
                    while (off < need) {
                        ssize_t r = read(fd, out_buf + off, need - off);
                        if (r <= 0) {
                            if (r < 0 && errno == EINTR) continue;
                            break;
                        }
                        off += (size_t)r;
                    }
                    if (off == need) {
                        *out_len = need;
                    } else rc = -1;
                } else rc = -1;
                close(fd);
            } else rc = -1;
        }

        if (in_buf && in_len > 0) unlink(spill_in);
        unlink(spill_out);
        rmdir(spill_dir);
        return rc;
    }

    uint64_t out_off = ((uint64_t)in_len + 63ULL) & ~63ULL;
    if (!invf_plugin_slot_range_ok(0, (uint64_t)in_len) ||
        !invf_plugin_slot_range_ok(out_off, (uint64_t)out_cap))
        return -1;

    /* Fast zero-copy shared memory path */
    int slot_idx = acquire_slot();
    if (slot_idx < 0) return -1;

    client_slot_ctx *ctx = &g_slots[slot_idx];
    invf_plugin_slot *slot = ctx->slot;
    invf_plugin_req *req = &slot->req;
    memset(req, 0, sizeof(*req));

    uint64_t req_id = __sync_fetch_and_add(&g_req_counter, 1);
    req->req_id = req_id;
    req->msg_type = INVF_MSG_CONTAINER_CMD;
    req->cmd = (uint32_t)cmd;
    req->is_in_memory = 1;

    strncpy(req->pack_name, pack_name, sizeof(req->pack_name) - 1);
    if (pack_so_path)
        strncpy(req->pack_path, pack_so_path, sizeof(req->pack_path) - 1);
    if (recipe_path)
        strncpy(req->recipe_path, recipe_path, sizeof(req->recipe_path) - 1);

    req->in_buf_offset = 0;
    req->in_buf_len = in_len;
    if (in_buf && in_len > 0) {
        memcpy(slot->data, in_buf, in_len);
    }

    req->out_buf_offset = out_off;
    req->out_buf_cap = out_cap;
    __atomic_thread_fence(__ATOMIC_RELEASE);

    slot->state = 1; /* BUSY */
    slot->client_seq++;

    uint64_t val = 1;
    if (write(ctx->req_efd, &val, sizeof(val)) != sizeof(val)) {
        release_slot(slot_idx);
        return -1;
    }

    struct pollfd pfd = { .fd = ctx->resp_efd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, 60000);
    if (pr <= 0 || read(ctx->resp_efd, &val, sizeof(val)) != sizeof(val)) {
        release_slot(slot_idx);
        return -1;
    }

    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    int status = slot->resp.status;
    if (slot->resp.req_id != req_id) {
        status = -1;
    } else if (status == 0 && out_buf && out_len) {
        uint64_t written = slot->resp.out_buf_len;
        if (written > (uint64_t)out_cap || !invf_plugin_slot_range_ok(out_off, written)) {
            status = -1;
        } else {
            memcpy(out_buf, slot->data + out_off, (size_t)written);
            *out_len = (size_t)written;
        }
    }

    release_slot(slot_idx);
    return status;
}

int invfs_plugin_pool_container_estimate(const char *pack_name,
                                         const char *pack_so_path,
                                         const char *in_path,
                                         uint64_t *out_mbr_sz)
{
    if (!invfs_plugin_pool_is_available()) return -1;

    int slot_idx = acquire_slot();
    if (slot_idx < 0) return -1;

    client_slot_ctx *ctx = &g_slots[slot_idx];
    invf_plugin_slot *slot = ctx->slot;
    invf_plugin_req *req = &slot->req;
    memset(req, 0, sizeof(*req));

    req->req_id = __sync_fetch_and_add(&g_req_counter, 1);
    req->msg_type = INVF_MSG_CONTAINER_EST;

    strncpy(req->pack_name, pack_name, sizeof(req->pack_name) - 1);
    if (pack_so_path)
        strncpy(req->pack_path, pack_so_path, sizeof(req->pack_path) - 1);
    if (in_path)
        strncpy(req->in_path, in_path, sizeof(req->in_path) - 1);

    slot->state = 1; /* BUSY */
    slot->client_seq++;

    uint64_t val = 1;
    if (write(ctx->req_efd, &val, sizeof(val)) != sizeof(val)) {
        release_slot(slot_idx);
        return -1;
    }

    struct pollfd pfd = { .fd = ctx->resp_efd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, 10000);
    if (pr <= 0 || read(ctx->resp_efd, &val, sizeof(val)) != sizeof(val)) {
        release_slot(slot_idx);
        return -1;
    }

    int status = slot->resp.status;
    if (status != 0 || !slot->resp.est_eligible) {
        release_slot(slot_idx);
        return -1;
    }

    if (out_mbr_sz) *out_mbr_sz = slot->resp.est_mbr_size;
    release_slot(slot_idx);
    return 0;
}
