/* invf_plugin_ipc.h — High-performance SPSC shared-memory ring buffer IPC
 * for InvariantFS out-of-process worker pool (ADR-007).
 *
 * Provides sub-microsecond command dispatch and direct in-memory data transfer
 * between multi-threaded InvariantFS engines and sandboxed worker pool daemons.
 */
#ifndef INVF_PLUGIN_IPC_H
#define INVF_PLUGIN_IPC_H

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>
#ifndef _WIN32
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#endif

#define INVF_PLUGIN_IPC_MAGIC        0x504F4F4C49564653ULL /* "POOLIVFS" */
#define INVF_PLUGIN_IPC_VERSION      2   /* v2: + req.extract_idx, in-memory buffers, CAS slot lock */
#define INVF_PLUGIN_DEFAULT_SHM_NAME "/invfs_plugin_pool"
#define INVF_PLUGIN_MAX_WORKERS      16
#define INVF_PLUGIN_SLOT_SIZE        (64 * 1024 * 1024) /* 64 MiB per slot */
#define INVF_PLUGIN_NAME_MAX         64
#define INVF_PLUGIN_PATH_MAX         512

/* Message types */
enum invf_plugin_msg_type {
    INVF_MSG_PING            = 1,
    INVF_MSG_PONG            = 2,
    INVF_MSG_LOAD_PACK       = 3,
    INVF_MSG_CONTAINER_CMD   = 4,
    INVF_MSG_CONTAINER_EST   = 5,
    INVF_MSG_RESPONSE        = 100,
    INVF_MSG_ERROR           = 101,
};

/* Container pack command codes (matching InvariantFS containerpack CLI/ABI) */
enum invf_container_cmd_type {
    INVF_CPACK_CMD_ENUMERATE = 1,
    INVF_CPACK_CMD_EXTRACT   = 2,
    INVF_CPACK_CMD_STRIP     = 3,
    INVF_CPACK_CMD_REBUILD   = 4,
    INVF_CPACK_CMD_MAP       = 5,
};

#define INVF_SLOT_HEADER_SIZE 4096
#define INVF_SLOT_DATA_CAP    (INVF_PLUGIN_SLOT_SIZE - INVF_SLOT_HEADER_SIZE)

#pragma pack(push, 8)

/* Request payload inside slot */
typedef struct invf_plugin_req {
    uint64_t req_id;
    uint32_t msg_type;        /* enum invf_plugin_msg_type */
    uint32_t cmd;             /* enum invf_container_cmd_type if CONTAINER_CMD */
    char     pack_name[INVF_PLUGIN_NAME_MAX]; /* e.g. "qcow2" */
    char     pack_path[INVF_PLUGIN_PATH_MAX]; /* path to .so or .ivpack */
    
    /* File-path parameters (for disk-based operations or when spilled to disk) */
    char     in_path[INVF_PLUGIN_PATH_MAX];
    char     out_path[INVF_PLUGIN_PATH_MAX];
    char     recipe_path[INVF_PLUGIN_PATH_MAX];
    char     mbr_dir[INVF_PLUGIN_PATH_MAX];
    char     extract_idx[32];   /* EXTRACT: the member index string (argv[3]) */
    
    /* In-memory buffer parameters (data lives in slot data area) */
    uint32_t is_in_memory;    /* 1 = use in_buf/out_buf offsets, 0 = use file paths */
    uint32_t is_spilled;      /* 1 = payload was too large for slot, spilled to disk in_path */
    uint64_t in_buf_offset;   /* offset relative to slot data area */
    uint64_t in_buf_len;
    uint64_t out_buf_offset;  /* offset relative to slot data area where out should be written */
    uint64_t out_buf_cap;
} invf_plugin_req;

/* Response payload inside slot */
typedef struct invf_plugin_resp {
    uint64_t req_id;
    int32_t  status;          /* 0 = success, negative = error code */
    uint32_t msg_type;        /* INVF_MSG_RESPONSE or INVF_MSG_ERROR */
    uint64_t out_buf_len;     /* bytes written to out buffer */
    char     err_msg[256];
    
    /* For CONTAINER_EST: */
    uint64_t est_orig_size;
    uint64_t est_mbr_size;
    uint64_t est_recipe_size;
    int32_t  est_eligible;
} invf_plugin_resp;

/* Single slot shared between 1 client thread and 1 worker process */
typedef struct invf_plugin_slot {
    volatile uint32_t client_seq;  /* client increments after writing req */
    volatile uint32_t worker_seq;  /* worker increments after writing resp */
    volatile uint32_t state;       /* 0=IDLE, 1=BUSY, 2=DONE, 3=ERROR */
    volatile uint32_t lock;        /* client-side slot checkout lock (CAS) */

    invf_plugin_req   req;
    invf_plugin_resp  resp;
    uint8_t           pad[INVF_SLOT_HEADER_SIZE - sizeof(invf_plugin_req) - sizeof(invf_plugin_resp) - 16];

    /* Raw data buffer area (64MB - 4KB header) */
    uint8_t           data[INVF_SLOT_DATA_CAP];
} invf_plugin_slot;

/* Master header at start of shared memory */
typedef struct invf_plugin_pool_hdr {
    uint64_t magic;           /* INVF_PLUGIN_IPC_MAGIC */
    uint32_t version;         /* INVF_PLUGIN_IPC_VERSION */
    uint32_t num_slots;       /* number of worker slots (e.g. 4..16) */
    uint64_t total_size;      /* num_slots * INVF_PLUGIN_SLOT_SIZE + sizeof(pool_hdr) */
    pid_t    daemon_pid;      /* host daemon pid */
    volatile uint32_t daemon_alive;
    uint8_t  padding[40];
} invf_plugin_pool_hdr;

#pragma pack(pop)

#ifndef _WIN32
static inline int invf_plugin_slot_range_ok(uint64_t off, uint64_t len)
{
    return off <= (uint64_t)INVF_SLOT_DATA_CAP &&
           len <= (uint64_t)INVF_SLOT_DATA_CAP - off;
}

static inline int invf_plugin_verify_private_dir(const char *dir)
{
    struct stat st;
    if (!dir || !dir[0] || lstat(dir, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return -1;
    if (st.st_uid != geteuid()) return -1;
    if ((st.st_mode & 0077) != 0) return -1;
    return 0;
}

static inline int invf_plugin_ensure_private_dir(const char *dir)
{
    struct stat st;
    if (!dir || !dir[0]) return -1;
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) return -1;
    if (lstat(dir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid())
        return -1;
    if ((st.st_mode & 0077) != 0 && chmod(dir, 0700) != 0) return -1;
    return invf_plugin_verify_private_dir(dir);
}

static inline int invf_plugin_default_sock_path(char *out, size_t cap, int create_dir)
{
    const char *env = getenv("INVFS_PLUGIN_SOCK");
    const char *xdg;
    char dir[4096];

    if (!out || cap < 16) return -1;
    if (env && env[0]) {
        int n = snprintf(out, cap, "%s", env);
        return (n > 0 && (size_t)n < cap) ? 0 : -1;
    }

    xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0] && invf_plugin_verify_private_dir(xdg) == 0) {
        int dn = snprintf(dir, sizeof dir, "%s/invfs", xdg);
        if (dn > 0 && (size_t)dn < sizeof dir) {
            if (!create_dir || invf_plugin_ensure_private_dir(dir) == 0) {
                int n = snprintf(out, cap, "%s/plugin_pool.sock", dir);
                if (n > 0 && (size_t)n < cap) return 0;
            }
        }
    }

    if (snprintf(dir, sizeof dir, "/tmp/invfs-plugin-%lu",
                 (unsigned long)geteuid()) >= (int)sizeof dir)
        return -1;
    if (create_dir && invf_plugin_ensure_private_dir(dir) != 0) return -1;
    {
        int n = snprintf(out, cap, "%s/plugin_pool.sock", dir);
        return (n > 0 && (size_t)n < cap) ? 0 : -1;
    }
}

static inline int invf_plugin_default_shm_name(char *out, size_t cap)
{
    const char *env = getenv("INVFS_PLUGIN_SHM");
    int n;

    if (!out || cap < 8) return -1;
    if (env && env[0] == '/' && env[1] && !strchr(env + 1, '/')) {
        n = snprintf(out, cap, "%s", env);
        return (n > 0 && (size_t)n < cap) ? 0 : -1;
    }
    n = snprintf(out, cap, "%s_%lu", INVF_PLUGIN_DEFAULT_SHM_NAME,
                 (unsigned long)geteuid());
    return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

#if (defined(_GNU_SOURCE) || defined(__USE_GNU)) && defined(SO_PEERCRED)
static inline int invf_plugin_check_peercred(int sock)
{
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 ||
        len != sizeof(cred))
        return -1;
    return (cred.uid == geteuid()) ? 0 : -1;
}
#endif
#endif

#endif /* INVF_PLUGIN_IPC_H */
