/* volume.h — InvariantFS volume access layer API */
#ifndef INVARIFS_VOLUME_H
#define INVARIFS_VOLUME_H

#include "invarifs.h"
#include "arc.h"
#include "vol_format.h"
#include <stdio.h>   /* FILE, for vol_damaged_ledger's stream argument */

typedef struct invfs_volume invfs_volume;

/* WP-NAME-SNAPSHOT: opaque one-walk id -> path snapshot (see the full
 * declaration and API further down, beside vol_name_of). Forward-declared
 * here because the sweep API above needs to name it in a parameter. */
typedef struct vol_name_index vol_name_index;

void invfs_sweep_ui_set(int active);
int invfs_sweep_ui_active(void);

/* CORRUPT_DEBUG: sweep-time corruption tracing. Build with
 * `make CORRUPT_DEBUG=1` (needs a `make clean` first when toggling --
 * same CFLAGS-tracking caveat as PERF, enforced by the .cd-N stamp in
 * the Makefile). When the flag is OFF this whole block vanishes: no
 * functions, no globals, no behaviour change, and the binary is the
 * binary CI ships.
 *
 * When ON: every block alloc/free is logged with the stage tag in force
 * on that thread (sweep stage, fuse-write, fuse-unlink, ...), so a
 * post-mortem recipe PBA (see the enriched CRC message in vol_read.c)
 * can be grepped back to the exact stage that freed or handed it out.
 * Sink is $INVFS_CORRUPT_TRACE (appended, line-buffered) or stderr.
 * Tags are __thread: the FUSE daemon and the offline sweep set their own. */
#ifdef INVFS_CORRUPT_DEBUG
void invfs_cd_set_tag(const char *tag);
void invfs_cd_log(const char *fmt, ...);
#define CD_SET(t) invfs_cd_set_tag(t)
#define CD(...) invfs_cd_log(__VA_ARGS__)
#else
#define CD_SET(t) ((void)0)
#define CD(...) ((void)0)
#endif

/* Longest name the on-disk record can hold, in bytes. invfs_inode_rec.name is
   256 bytes with a NUL, and name_len must agree with what is actually stored,
   so a longer name is refused rather than truncated. Callers that build names
   (the decomposition paths append "!part<N>" and friends) need this to check
   the result fits before they start writing children. */
#define INVFS_MAX_NAME 255

invfs_volume *vol_open(const char *path, int *err);
void vol_close(invfs_volume *v);
int  vol_flush(invfs_volume *v);
/* vol_flush + a real storage barrier (fsync on image files, no-op-ish on
 * write-through devices): the FUSE fsync/fdatasync path. 0 = durable. */
int  vol_sync(invfs_volume *v);

uint64_t vol_write_raw(invfs_volume *v, const uint8_t *data, size_t len);

/* fsck/repair: rebuild L2P + used-bitmap from the inode area */
typedef struct {
    uint64_t live_files;
    uint64_t l2p_entries;
    uint64_t l2p_miss;
    uint64_t orphans;
    uint64_t missing;
    uint64_t bad_recs;
    /* WP22d consistent cut: torn newest versions hidden with a live
     * fallback (regressed), and names with no readable version at all
     * (their segments are counted in l2p_miss). -f quarantines both. */
    uint64_t cut_records;
    uint64_t lost_files;
    /* -f content pass: live records whose segment bytes fail the CRC
     * (a drop window took the data after the maps survived) -- the
     * content-level consistent cut. Quarantined like the map-level cut. */
    uint64_t corrupt_files;
    /* WP-M4: metadata store base-tree validation (VOLF_META volumes only; all
     * zero for the v2 path). The  checker detects and reports, it does
     * not repair. `v3_*` are additive: no v2 field changes meaning. */
    uint64_t pages_walked;   /* reachable base pages walked (a page that
                                  * is quarantined is walked but not verified:
                                  * see bad_pages) */
    uint64_t keys;           /* live leaf entries seen */
    uint64_t slots_torn;     /* RT30 root slots whose page failed CRC/gen */
    uint64_t bad_pages;      /* reachable pages that failed validation */
    uint64_t cycles;         /* cycles / shared children detected */
    uint64_t root_seq;       /* RT30 seq as read */
    uint64_t rt30_bad;       /* RT30 magic/version/CRC failed */
    uint64_t slots_ambiguous;/* two DISTINCT root pages valid at equal gen */
    uint64_t slots_same_root; /* both slots name the SAME page at equal gen:
                                    one root with two names. REPORTED, never
                                    damage -- an ordinary rollback publishes
                                    the still-current root into the other
                                    slot, so this is a normal volume shape. */
    uint64_t reachable_free; /* reachable page free in the metadata bitmap */
    /* WP86: an unreadable base page is CONTAINED, not fatal. The walk skips
     * the page, records the key range it owned as quarantined, and keeps
     * verifying the rest of the tree; a key in a quarantined range reads EIO
     * (never "absent"), so no data is invented and none is hidden. */
    uint64_t quarantined;    /* key ranges lost to unreadable pages */
    uint64_t keys_quarantined;/* keys the delta still covers in them:
                                  * recovered by the repair, not lost */
    uint64_t keys_lost;      /* keys dropped with a quarantined range */
    uint64_t lost_names;     /* names whose inode row is gone after -f */
    uint64_t root_lost;      /* every named root slot page is unreadable */
    uint64_t savepoint_bad;  /* a live save point pins a damaged base */
    uint64_t anchor_restored;/* the open ran on the ANC0 tail anchor: the
                                 * volume is readable but block 0 is damaged */
    uint64_t anchor_stale;   /* an ANC0 refresh FAILED during the session */
    uint64_t anchor_refused; /* the tail anchor did not match this volume */
    uint64_t repaired;       /* -f rebuilt the tree (quarantine excised) */
    int      damaged;        /* 1 = any  structural damage found */
    /* WP118: nlink vs dirent fan-in accounting ( only; zero on the v2
     * path, whose format invf-mkfs can no longer produce). The namespace
     * invariant every other check here missed: the names that resolve to
     * each live inode must be as many as its nlink claims. Detected and
     * reported, never repaired -- the repair (which name is the intruder?)
     * is not decidable from the volume. */
    uint64_t nlink_names;      /* user names the walk reached */
    uint64_t nlink_inodes;     /* live non-directory inode rows audited */
    uint64_t nlink_missing;    /* fan-in < nlink: a name is missing */
    uint64_t nlink_stale;      /* fan-in > nlink: a stale/aliased dirent */
    uint64_t nlink_dead;       /* a name whose inode row is not live */
    uint64_t nlink_orphans;    /* live rows no name resolves to: reported,
                                 * NOT damage (vol_nlink_audit) */
    uint64_t nlink_faults;     /* offending inodes (sum, not per name) */
    int      nlink_bad;        /* 1 = the accounting does not balance */
    /* Recipe resolvability ( only). The nlink audit above compares names
     * to rows and the page walk compares pages to CRCs; neither resolves
     * the content address a row carries, so a live inode whose recipe blob
     * cannot be loaded used to pass this pass clean while its file read
     * back EIO. Reported, never repaired: a blob named by its own hash
     * cannot be rebuilt. */
    uint64_t recipe_checked;/* live inodes whose recipe was resolved */
    uint64_t recipe_bad;    /* live inodes whose recipe will not load */
    int      recipe_partial;/* the walk failed: this count is a floor */
    /* Excision liveness ( only). The repair drops a quarantined KEY RANGE,
     * and a range is not a page: it can hold a 0x04 recipe blob or a 0x03
     * xattr record that a live inode -- whose row survived in a readable page
     * -- still needs, and dropping it destroys that file's content while its
     * name and its row go on resolving. So the repair proves, per range, that
     * no live object requires a key inside it, and REFUSES the ranges it
     * cannot clear. See fsck_excise_safety. */
    uint64_t excise_refused;   /* quarantined ranges -f would not excise */
    uint64_t excise_blocked;   /* live inodes named as the reason */
    uint64_t excise_live;      /* live rows asked for the liveness proof */
    int      excise_partial;   /* the walk failed: a cleared range is a
                                   * floor, not a proof */
} invfs_fsck_report;
int vol_fsck_scan(invfs_volume *v, invfs_fsck_report *rep, int fix);
/* `discard_reachable` is the operator's explicit, separately-worded decision
 * to excise a range even when the liveness proof cannot clear it. 0 (the only
 * value any in-tree caller passes) never destroys a key a live inode needs. */
int vol_fsck_scan_ex(invfs_volume *v, invfs_fsck_report *rep, int fix,
                     int discard_reachable);
/* Same as vol_fsck_scan_ex, with `fast` nonzero to skip per-segment payload
 * decoding in the recipe audit (boot-time preen). */
int vol_fsck_scan_opts(invfs_volume *v, invfs_fsck_report *rep, int fix,
                       int discard_reachable, int fast);
int  vol_read_block(invfs_volume *v, uint64_t pba, void *buf);

uint64_t vol_create_file(invfs_volume *v, const char *name,
                         const uint8_t *data, size_t len);

/* AST children (containers: ZIP members etc.) */
uint64_t vol_create_container_file(invfs_volume *v, const char *name,
                                   const uint8_t *data, size_t len,
                                   const invfs_ast_child_entry *children,
                                   size_t nchildren);
int vol_get_children(invfs_volume *v, uint64_t inode_id,
                     invfs_ast_child_entry **out, size_t *n_out);
int vol_zip_extract_member(const uint8_t *z, size_t zlen,
                           const invfs_ast_child_entry *ch,
                           uint8_t **out, size_t *out_len);
int vol_read_named(invfs_volume *v, const char *name,
                   uint8_t **out, size_t *out_len);
int vol_zip_parse_children(const uint8_t *z, size_t zlen,
                           invfs_ast_child_entry *ch, size_t maxch);
uint64_t vol_find(invfs_volume *v, const char *name);
/* vol_find with the two ways of not finding a name kept apart: 1 = found,
 * 0 = no such name, -1 = the lookup could not be completed. A caller whose
 * DECISION depends on the difference -- anything that goes on to read a
 * permission off the inode it was about to open -- must use this and fail
 * closed on -1. vol_find cannot express it: it returns a uint64_t whose
 * "not found" and "could not look" are both 0. */
int vol_find_rc(invfs_volume *v, const char *name, uint64_t *ino_out);
/* The live version of a name under the consistent cut (WP22d): the inode
 * id, or 0 when absent; fills the live record's size/ctime. Raw area
 * walkers (invf-ls) must defer to this -- they see torn versions the
 * index has hidden. */
uint64_t vol_find_ex(invfs_volume *v, const char *name,
                     uint64_t *size_out, uint64_t *ctime_out);

/* virtual directories (prefix-based; anchor "dir/" is an empty file) */
/* size/ctime come straight out of the name index, so a listing needs no
   per-entry stat call. size is 0 for directories.

   `ino` and `type` are what the name index and the inode row that produced
   is_dir/size/ctime already know: the callback is handed the child number and
   reads the row anyway, so carrying them here costs nothing and saves a
   consumer from resolving the whole path again. `walk_dir` is the consumer
   that matters -- it used to vol_path_lookup() every entry from the root,
   which on the stand's 322 888 files at depth 6-8 was measured as
   build_file_table walk=103.8s, i.e. the entire mount latency. */
typedef struct {
    char name[256];
    int is_dir;
    uint64_t size;
    uint64_t ctime;
    uint64_t ino;          /* the entry's inode number */
    uint8_t type;          /* INVFS_ITYP_* as stored in the row */
} invfs_dirent;
int vol_is_dir(invfs_volume *v, const char *name);
uint64_t vol_mkdir(invfs_volume *v, const char *name);
int vol_rmdir(invfs_volume *v, const char *name);   /* -2 = ENOTEMPTY */
/* entry count, 0 for an empty directory, or -ENOMEM / -EIO. A failed
   listing is never 0: a caller cannot tell the two apart, and "0" is what
   a FUSE readdir turns into an empty directory reported as success. */
int vol_list_dir(invfs_volume *v, const char *dir, invfs_dirent *ents, int max);
/* auto-create parent directory anchors for a path ("a/b.txt" -> "a/") */
int vol_ensure_path(invfs_volume *v, const char *name);
int  vol_read_file(invfs_volume *v, uint64_t inode_id, uint8_t **out, size_t *out_len);
int  vol_read_raw(invfs_volume *v, uint64_t offset, void *buf, size_t len);
void vol_free_blocks(invfs_volume *v, uint64_t pba, uint64_t nblocks);
/* Punch the free runs of the data region out of the backing FILE (a sparse
 * image), AFTER the bitmap that records the frees is durable. No-op on block
 * devices, on two-device volumes, and with INVFS_PUNCH_HOLE=0. See the note
 * at the definition in volume.c. Called from vol_close. */
void vol_punch_holes(invfs_volume *v);
int  vol_sweep_file(invfs_volume *v, uint64_t inode_id);

/* Lock-handoff hooks for background online FUSE sweep: when non-NULL,
 * vol_sweep_file_mt() / vol_sweep_one_mt() release the caller's coarse lock
 * (e.g. g_io_lock) across multi-segment read/compress/write batches and
 * re-acquire it only for the short optimistic publish. Concurrent writes,
 * truncates, or unlinks on the active inode cooperatively abort and discard
 * the draft without affecting foreground traffic. */
typedef struct vol_sweep_lock_ops {
    void (*unlock)(void *ctx);
    void (*lock)(void *ctx);
    int  (*should_stop)(void *ctx);
    void (*progress)(uint64_t seg_done, uint64_t seg_total, void *ctx);
    void *ctx;
} vol_sweep_lock_ops;
int  vol_sweep_file_mt(invfs_volume *v, uint64_t inode_id,
                       const vol_sweep_lock_ops *ops);
int  vol_sweep_one_mt(invfs_volume *v, uint64_t inode_id, const char *name,
                      const vol_sweep_lock_ops *ops);
size_t vol_retire_deferred_count(invfs_volume *v);
void vol_retire_drain_deferred(invfs_volume *v);
int  vol_retire_drain_deferred_mt(invfs_volume *v, const vol_sweep_lock_ops *ops);
int  vol_pba_ensure_mt(invfs_volume *v, const vol_sweep_lock_ops *ops);
void vol_set_skip_close_rebuild(invfs_volume *v, int skip);

/* On-demand sweep (embedded in the FS daemon, same process): mark an
   inode as pending transcode, then drain the pending list in the
   background. The volume stays open with one L2P/journal in memory —
   no second process, no file locking. Pending is in-RAM only: a crash
   simply leaves files un-swept (invariant: nothing lost, the offline
   sweep pass still finds them). */
void vol_mark_pending(invfs_volume *v, uint64_t inode_id);
void vol_unmark_pending(invfs_volume *v, uint64_t inode_id);
size_t vol_pending_count(invfs_volume *v);
int  vol_sweep_pending(invfs_volume *v);
/* Chunked drain primitive (read-liveness fix): sweep at most `cap`
   pending-list entries (0 = all) under the caller's one lock hold and
   return how many inodes were actually swept. The caller owns the
   run-level bookkeeping: vol_heat_sweep_begin() before the chunk loop,
   vol_sweep_pending_finish() once the list empties. The FUSE tick uses
   this to bound its g_io_lock hold to one file's sweep per hold; see
   the full vol_sweep_pending_cap() commentary in src/core/vol_sweep.c. */
int  vol_sweep_pending_cap(invfs_volume *v, size_t cap);
/* Same chunk primitive with a name SNAPSHOT for the whole drain run: the
 * FUSE worker builds one vol_name_index before its chunk loop and passes
 * it here so the drain stops paying one reverse walk per entry. A NULL
 * snapshot is vol_sweep_pending_cap exactly (and what it calls). The
 * snapshot's names are hints, verified per entry by
 * vol_sweep_name_of_hint, so a rename during the drain still resolves. */
int  vol_sweep_pending_cap_ex(invfs_volume *v, size_t cap,
                              const vol_name_index *names);
int  vol_sweep_pending_cap_mt(invfs_volume *v, size_t cap,
                              const vol_name_index *names,
                              const vol_sweep_lock_ops *ops);
void vol_sweep_pending_finish(invfs_volume *v);
typedef void (*invfs_sweep_file_progress_fn)(void *user, const char *name,
                                            uint64_t done, uint64_t total);
int  vol_sweep_one(invfs_volume *v, uint64_t inode_id, const char *name);
int  vol_sweep_one_ex(invfs_volume *v, uint64_t inode_id, const char *name,
                      invfs_sweep_file_progress_fn progress, void *progress_user);
/* resolve the live name of an inode id for vol_sweep_one drivers that
 * collected only ids (vol_collect_sweepables).
 * WP135: 1 = found, 0 = gone, -1 = the namespace walk STOPPED (a quarantined
 * base page, an OOM). The third answer is not "gone" and a caller that
 * tests the result for truthiness will read it as found. */
int  vol_sweep_name_of(invfs_volume *v, uint64_t id, char *nm, size_t cap);
/* WP-NAME-SNAPSHOT: vol_sweep_name_of with a snapshot HINT. A non-empty
 * hint is used only after vol_find(hint) == id proves it still names this
 * inode; otherwise (stale on a rename, or no snapshot) this falls back to
 * the fresh reverse walk -- same answer, same cost as before the snapshot,
 * for the one candidate that needs it. Same return contract as
 * vol_sweep_name_of: 1 = found, 0 = gone, -1 = the walk STOPPED. */
int  vol_sweep_name_of_hint(invfs_volume *v, uint64_t id, const char *hint,
                            char *nm, size_t cap);
int  vol_stat(invfs_volume *v, const char *name, uint64_t *size_out);
/* inode id + size + ctime in one O(1) index lookup */
int  vol_stat_full(invfs_volume *v, const char *name, uint64_t *id_out,
                   uint64_t *size_out, uint64_t *ctime_out);
int  vol_read_range(invfs_volume *v, uint64_t inode_id, uint64_t offset,
                    size_t len, void *buf);
int  vol_delete_file(invfs_volume *v, const char *name);
int  vol_delete_inode(invfs_volume *v, uint64_t inode_id, const char *name);
int  invfs_register_sibling_tag(const char *tag, int has_digits);
/* unlink a file AND its "name!recipe"/"!partN"/"!coverN"/"!jxl"/"!nbli"
 * siblings (WP620 adds the NBLI pixel-blob sibling) */
int  vol_unlink(invfs_volume *v, const char *name);
/* remove a single name of a hardlinked inode without retiring blocks */
int  vol_unlink_name(invfs_volume *v, const char *name);
/* overwrite (or create) a file without a window in which neither version
   exists: append the new record, then tombstone the old one */
uint64_t vol_replace_file(invfs_volume *v, const char *name,
                          const uint8_t *data, size_t len);
/* Clone/reflink a whole file or range within the volume without copying
 * uncompressed payloads when possible. Returns 0 on success, negative errno
 * on failure (-ENOENT, -EISDIR, -EROFS, -EINVAL, -ENOSPC, -EOPNOTSUPP, -EIO). */
int  vol_reflink_file(invfs_volume *v, const char *src, const char *dst);
ssize_t vol_clone_range(invfs_volume *v, const char *src, uint64_t off_in,
                        const char *dst, uint64_t off_out, size_t len);
/* rename a file (with its "name!..." transcode siblings) or a directory
   (whole "dir/" prefix). 0 = ok, -1 = ENOENT/EINVAL, -2 = EEXIST, -3 = ENOSPC */
int  vol_rename(invfs_volume *v, const char *from, const char *to);

/* ---- format v2 per-inode metadata ("INO2" ext block) ----
 * Friendly view of invfs_meta_ext_hdr + symlink target. Records written
 * before v2 have no ext: vol_get_meta returns -ENOENT-ish (-1) and every
 * writer falls back to v1 defaults (uid/gid 0, mode by type). */
typedef struct {
    uint8_t  type;                 /* INVFS_ITYP_* */
    uint16_t mode;                 /* permission bits */
    uint32_t uid;
    uint32_t gid;
    int64_t  mtime;
    int64_t  atime;
    uint32_t nlink;
    uint64_t rdev;                 /* CHR/BLK device number */
    char     target[INVFS_META_TARGET_MAX];  /* symlink target (NUL-terminated) */
    /* ---- WP-M5 () additive tail ------------------------------------
     * v2 callers get 0 (meta_parse_ext memsets the struct first). For a 
     * volume `size` is the inode row's logical size and `recipe` is the
     * WP-M2 blkptr to the immutable AST blob (zero until WP-M8). target[]
     * stays empty for : the symlink target rides in the recipe blob. */
    uint64_t size;
    invfs_blkptr recipe;
} invfs_meta_pub;

/* read metadata for an inode: 0 = found, -1 = none/corrupt/not indexed.
 * target is only filled for INVFS_ITYP_LNK.
 *
 * The -1 here is TWO answers, deliberately kept merged for the ~100 callers
 * that read it as "no metadata, fall back to a default". vol_get_meta_rc
 * below is the same read with them apart, and a caller that is going to WRITE
 * the result back must use that one. */
int      vol_get_meta(invfs_volume *v, uint64_t inode_id, invfs_meta_pub *out);

/* vol_get_meta with the two ways of not getting metadata told apart.
 *   0        the row was read; *out is filled.
 *   -ENOENT  this inode has no metadata row. NORMAL, not damage: a volume
 *            whose records predate the  inode row (every pre-metadata-store volume --
 *            see the note above) has none to find, and a caller that stamps
 *            a fresh mode/owner onto such a record is expected to start
 *            from type defaults and apply its patch on top.
 *   -EIO     the row could not be READ (quarantined/unreadable base page, a
 *            value that will not decode). Damage, and never a legitimate
 *            "no": a caller must NOT answer it with defaults, because the
 *            defaults are a different inode's mode and owner, not a guess
 *            at this one's. */
int      vol_get_meta_rc(invfs_volume *v, uint64_t inode_id, invfs_meta_pub *out);

/* ---- WP-M5:  inode tree (metadata store base B+-tree) ----------------
 * The  stable tier stores one row per inode keyed by inode_id (design
 * §12). This is the engine-level surface WP-M6/M8 build the namespace and
 * recipe paths on; until then it is what makes a  volume writable enough
 * to create and stat an inode. Mutations go straight into the base tree
 * (no delta yet, WP-M7) and publish the root through the WP-M2 double
 * slot. `recipe` is an opaque content-addressed reference (0 = empty /
 * no content); WP-M5 does not decode it (WP-M8), and xattrs are not
 * exposed here (WP-M7). */
typedef struct {
    uint32_t     type;      /* INVFS_ITYP_* */
    uint16_t     mode;
    uint32_t     uid;
    uint32_t     gid;
    int64_t      mtime;
    int64_t      atime;
    uint32_t     nlink;
    uint64_t     rdev;
    uint64_t     size;
    invfs_blkptr recipe;    /* reserved 0 (WP-M8 keeps the layout) */
    uint8_t      recipe_addr[INVFS_RECIPE_ADDR_LEN];  /* WP-M8 BLAKE3 */
} invfs_inode;

/* Is this inode type's content a RAW blob that a reader hands back verbatim,
 * as opposed to an AST recipe it parses into segments?
 *
 * vol_read_inode is the authority (src/core/vol_read.c): it dispatches on
 * the inode TYPE before it looks at recipe_addr, and the branch it takes for
 * this type is the whole contract. For a raw-blob type it returns the loaded
 * blob untouched and never calls vol_ast_recipe_parse -- a symlink's blob is
 * its target string, stored content-addressed like any other recipe but not
 * an AST.
 *
 * Why this exists as one predicate used by BOTH the read path and the
 * checkers: a checker that treats "recipe_addr is set" as "AST recipe" is
 * strictly stricter than the thing it audits, and strictness invents damage.
 * That is how every symlink on a  volume came to be reported as lost
 * content and the volume called DAMAGED (the recipe audit in
 * src/core/vol_btree.c). `checked` bookkeeping is a different matter -- a
 * raw-blob type's blob must still LOAD, which is exactly what the read path
 * requires, so a checker skips the parse, never the load.
 *
 * Listed by the read path's own branch, not by "everything that is not a
 * directory": a type added to INVFS_ITYP_* (invarifs.h) with verbatim content
 * belongs here the day the read path grows its branch for it, and until then
 * both sides agree on it, which is the property that matters. */
static inline int invfs_inode_content_is_raw_blob(uint8_t type)
{
    return type == INVFS_ITYP_LNK;
}

/* Read the row for inode_id. Returns 1 = present (*out filled), 0 = absent,
 * -1 = I/O / malformed row.
 *
 * -1 IS AN ERROR, NEVER AN ABSENCE, AND NOT A RETRY SIGNAL. It means the row
 * could not be produced: an I/O error, or bytes that are not a row of this
 * format (ino_decode refuses a row_version it does not know -- correctly).
 * Until WP-inode-get-fold-race it could ALSO mean "a concurrent fold freed the
 * delta block this read was about to touch", which is how it reached ~1e-5 of
 * reads on an inode that was present, live and internally consistent. That
 * cause is gone -- the value read and the chain free now share one critical
 * section (vol_delta.c, vol_fold.c) -- so nothing here is transient and a
 * caller must not map -1 to 0. Callers that still cannot tell the two apart
 * (vol_create_node zeroes a row it did not read) should say so where they
 * do it. */
int vol_inode_get(invfs_volume *v, uint64_t inode_id, invfs_inode *out);
/* Insert or replace the row. `in->nlink` must be >= 1 (a zero-nlink row is
 * deleted, not stored). COW-writes the base pages, makes them durable, then
 * publishes the new root. 0 = ok, -1 = error/ENOSPC. */
int vol_inode_put(invfs_volume *v, uint64_t inode_id,
                     const invfs_inode *in);
/* Physical delete of the row (no tombstone). An absent id is not an error.
 * 0 = ok, -1 = error. */
int vol_inode_delete(invfs_volume *v, uint64_t inode_id);
/* The current base root (pba/gen/checksum); pba == 0 for an empty tree.
 * WP-M6/M11 read it to scan the namespace. 0 = ok, -1 = error. */
int vol_base_root(invfs_volume *v, invfs_blkptr *out);

/* ---- WP-M6:  dirent tree (base B+-tree namespace) -----------------
 * The  namespace maps (parent_inode_id, name) -> child_inode_id. The key
 * is frozen here (WP-M6, per the WP doc) as
 *     parent_inode_id:u64 BE || name_len:u16 BE || name bytes
 * so one directory's entries are a contiguous ordered key range. A name_len
 * of 0 is the directory's own anchor entry (parent == the directory inode,
 * value == that inode); it lets mkdir/rmdir and readdir bound a directory's
 * range self-containedly. The value is the child inode id as u64 BE.
 *
 * The root directory is INVFS_ROOT_INO; it has no row and no anchor.
 * These helpers are the stable-tier engine WP-M6's path layer is built on;
 * WP-M7's delta keys reuse this encoding so an overlay merge shares one
 * ordering. All mutations COW the tree and publish the root through the
 * WP-M2 double slot (no delta yet). */
#define INVFS_ROOT_INO 1ULL
/* 1 = present (*child_out filled), 0 = absent, -1 = I/O / malformed. */
int vol_dirent_get(invfs_volume *v, uint64_t parent, const char *name,
                      uint64_t *child_out);
/* Insert or replace (parent, name) -> child. 0 = ok, -1 = error/ENOSPC. */
int vol_dirent_put(invfs_volume *v, uint64_t parent, const char *name,
                      uint64_t child);
/* Physical delete (no tombstone). An absent key is not an error.
 * 0 = ok, -1 = error. */
int vol_dirent_del(invfs_volume *v, uint64_t parent, const char *name);
/* Ordered range scan of a directory's children (name_len >= 1; the anchor is
 * skipped). The callback receives a NUL-terminated name and the child id and
 * runs under btree_scan's lifetime rules (name valid only for the call). A
 * non-zero return aborts the scan and is propagated. 0 = complete. */
typedef int (*vol_dirent_cb)(void *ctx, const char *name, size_t nlen,
                                uint64_t child);
int vol_dirent_scan(invfs_volume *v, uint64_t parent,
                       vol_dirent_cb cb, void *ctx);
/* Allocate a fresh, never-reused inode id. The on-disk counter is not
 * persisted in WP-M6 (RT30 has no field for it), so the first allocation
 * after a mount scans the base tree once for the highest inode id and
 * resumes above it. Ids 0 and 1 (root) are reserved. Returns 0 on error
 * (an id is never 0 for a live inode). */
uint64_t vol_inode_alloc(invfs_volume *v);
/* Path-level namespace entry points. `name` is a mount-relative path
 * ("dir/file"; a trailing '/' is accepted and ignored). */
int vol_path_lookup(invfs_volume *v, const char *name, uint64_t *ino_out);
/* vol_path_lookup with open() semantics: a final-component symlink is
 * followed to its target (ELOOP cap included). Read paths that take a
 * user path to file bytes (invf-cat --follow) use this; write paths and
 * link inspectors keep vol_path_lookup's lstat behavior. */
int vol_path_resolve(invfs_volume *v, const char *name, uint64_t *ino_out);
int vol_path_is_dir(invfs_volume *v, const char *name);
/* List a directory by its inode: what a walk should use, since a walk already
 * holds the inode from the parent listing. vol_path_list_dir below resolves the
 * path from the root first -- correct, and needlessly expensive inside a walk. */
int vol_ino_list_dir(invfs_volume *v, uint64_t pino,
                     invfs_dirent *ents, int max);
int vol_path_list_dir(invfs_volume *v, const char *dir,
                         invfs_dirent *ents, int max);
int vol_path_stat(invfs_volume *v, const char *name, uint64_t *id_out,
                     uint64_t *size_out, uint64_t *ctime_out);
uint64_t vol_create_node(invfs_volume *v, const char *name,
                            const invfs_meta_pub *meta);
/* WP-M9: create/replace `name` with a row that already carries its content
 * address and size, then insert the dirent (row before dirent). Used by the
 *  write commit. Returns the inode id, 0 on failure. */
uint64_t vol_create_content_node(invfs_volume *v, const char *name,
                                    uint64_t size,
                                    const uint8_t recipe_addr[INVFS_RECIPE_ADDR_LEN]);
/* WP-M23: publish a blob to an existing  inode by id (supersedes the
 * inode's recipe address in place; dirents, attributes, and hardlinks stay intact).
 * Used by the  sweep engine. Returns inode_id on success, 0 on failure. */
uint64_t vol_publish_blob_inode(invfs_volume *v, uint64_t inode_id,
                                   const uint8_t *blob, size_t blob_len,
                                   uint64_t orig_size, uint32_t algo);
uint64_t vol_set_meta(invfs_volume *v, const char *name,
                         const invfs_meta_pub *meta);
/* WP-M21b: bulk content write on  through the WP-M9 session path (the
 * offline CLI glue; node-first then begin/range/commit). id or 0. */
uint64_t vol_write_bulk(invfs_volume *v, const char *name,
                           const uint8_t *data, size_t len,
                           const invfs_meta_pub *meta);
uint64_t vol_mkdir(invfs_volume *v, const char *name);
int vol_rmdir(invfs_volume *v, const char *name);
int vol_unlink(invfs_volume *v, const char *name);
int vol_rename(invfs_volume *v, const char *from, const char *to);
int vol_ensure_path(invfs_volume *v, const char *name);
/* Enumerate the whole namespace (for the FUSE name table): one callback per
 * dirent, with the mount-relative path and the child row. */
typedef int (*vol_walk_cb)(void *ctx, const char *path, uint64_t ino,
                              uint32_t type, uint64_t size, int64_t mtime);
int vol_walk(invfs_volume *v, vol_walk_cb cb, void *ctx);

/* WP-LEG5-RECONCILE: every block a LIVE row names must be marked
 * allocated. A daemon that dies with its allocation bits still in RAM
 * leaves rows naming blocks the bitmap calls free, and the next writer
 * is handed one and overwrites a live segment. Re-marks what it finds
 * and RETURNS THE COUNT (0 = bitmap and rows agree, -1 = the walk did
 * not complete and nothing was changed); the caller reports it, because
 * a silent repair of a lying bitmap is how the next one goes unnoticed. */
int vol_bitmap_reconcile(invfs_volume *v);
/* vol_walk, but a name or a row it cannot read ABORTS the walk with -1
 * instead of being stepped over. For the one caller whose answer must not be
 * a partial view of the namespace: pba_ref_ensure, whose map is the sole
 * gate on every data-block free (src/core/volume.c). A listing walk may
 * skip a row it cannot read -- its consumer cannot act on one either way --
 * but a walk that builds a reference count cannot, because the reference it
 * drops is a block a live recipe still names. */
int vol_walk_strict(invfs_volume *v, vol_walk_cb cb, void *ctx);
int vol_walk_strict_dir(invfs_volume *v, const char *dir, vol_walk_cb cb, void *ctx);

/* ---- WP-M18: live-set iteration for sweep driver ---------------------
 * Walk the base B-tree inode range, consult the delta overlay for each
 * key (DELETE = skip), and invoke the callback for each live inode.
 * For nlink > 1 inodes the visited set ensures the callback fires once
 * per inode, not once per hardlink name. The callback receives the name
 * (may be NULL if not found via dirent). Returns 0 complete, -1 error,
 * callback non-zero propagated. */
/* Enumerate live inodes with their resolved path. On , `name` is the
 * mount-relative path of ONE dirent naming the inode
 * ("dir/sub/file.txt"; for nlink > 1, whichever the walk reaches
 * first), or NULL if the inode has no dirent reference, or "" if the
 * path does not fit the buffer. Returns 0 complete, -1 error, or
 * non-zero callback return code propagated. */
int vol_iter_live_inodes(invfs_volume *v,
    int (*cb)(invfs_volume *v, uint64_t inode_id, const char *name, void *ctx),
    void *ctx);
/* ---- WP96: the same walk at an ARBITRARY save-point generation -------
 * vol_iter_live_inodes reads the CURRENT base root and the CURRENT delta
 * overlay. An SPT0 save point pins {base_root, delta_end} -- a PAST
 * generation -- so the save-point machinery needs the inode set of that
 * generation twice: at capture (to take the data pin) and at restore (to
 * verify the pinned state before republishing it). This walks
 *   { base inode rows at root_pba } overlaid by
 *   { delta records older than the captured prefix },
 * where the prefix geometry is (delta_end, delta_segs, delta_head_pba):
 * delta_end is the pinned byte count, delta_segs the chain length at capture
 * and delta_head_pba the then-head segment. The head's pba is what makes the
 * prefix decidable: the log is append-only, so a sweep that filled the head
 * rolls a NEW segment in front of it, and only the head's identity says which
 * records are in front of the cut and which behind it. `delta_segs` = 0 means
 * the generation had no log tier, so only the base rows count. No name
 * resolution: the callback gets the inode id and the decoded row. Returns 0
 * complete, -1 error (including a prefix that is no longer in the chain),
 * non-zero callback propagated. */
int vol_iter_inodes_at(invfs_volume *v, uint64_t root_pba,
                          uint64_t delta_end, uint64_t delta_segs,
                          uint64_t delta_head_pba,
    int (*cb)(invfs_volume *v, uint64_t inode_id,
              const invfs_inode *in, void *ctx),
    void *ctx);
/* Reverse lookup: find the canonical full path ("dir/sub/file.txt") mapping
 * to `inode_id`. Returns 1 found (*name filled with full path, *parent_out set),
 * 0 absent, -1 error. */
int vol_name_of(invfs_volume *v, uint64_t inode_id,
                   char *name, size_t name_cap,
                   uint64_t *parent_out);
/* WP-M21b: compose the full relative path ("dir/sub/file") of an inode
 * by walking parent inodes to the root. Returns 1 composed, 0 not
 * found, -1 error (too deep/cyclic/buffer too small). */
int vol_path_of(invfs_volume *v, uint64_t inode_id, char *buf,
                   size_t cap);

/* ---- WP-NAME-SNAPSHOT: one-walk id -> path map --------------------------
 * Resolving a name for a candidate id costs vol_name_of() one whole reverse
 * walk of the dirent tree, so a driver that has to resolve K candidates
 * paid K walks. This builds the same answer for EVERY inode in ONE walk and
 * answers lookups from memory; the sweep drivers use it to stop paying the
 * per-candidate walk. The stored value is the full mount-relative path of
 * one dirent naming the inode ("" if the path does not fit, absent if no
 * dirent names it; first name wins on a hardlink), i.e. exactly what
 * vol_name_of() would have said at the moment of the walk.
 *
 * A snapshot is a POINT-IN-TIME answer and can go stale on a rename, so it
 * is a HINT: callers must prove the name still resolves to the id before
 * acting on it (vol_sweep_name_of_hint does that). Build fails closed:
 * returns -1 and leaves *out NULL when the walk could not finish, which is
 * the callers' cue to fall back to the per-inode reverse walk. The
 * snapshot is immutable once built and may be read from any thread. */
int  vol_name_index_build(invfs_volume *v, vol_name_index **out);
const char *vol_name_index_get(const vol_name_index *ni, uint64_t id);
/* Builder-side insert: a collector that already holds the name (the sweep's
 * collect callback) fills the snapshot as it walks, so a pass pays ONE walk
 * instead of a collect walk plus a second one just for the names. Returns
 * 1 stored, 0 on OOM. The hint verification at use time is unchanged. */
int  vol_name_index_put(vol_name_index *ni, uint64_t id, const char *name);
/* Allocate/free an EMPTY snapshot for a collector that fills it with
 * vol_name_index_put as it walks (free() of a half-built one is safe). */
vol_name_index *vol_name_index_new(void);
void vol_name_index_free(vol_name_index *ni);

/* ---- WP118: nlink vs dirent fan-in accounting --------------------------
 * For every live inode, the number of NAMES that resolve to it (its
 * fan-in) must equal its nlink. Hardlinks are why: `ln a b` puts two
 * dirents on one id and bumps nlink to 2, so "inode ids must be unique"
 * is the wrong invariant -- it false-positives on every correct volume
 * that hardlinks and still misses the corruption that actually loses
 * data (two names landing on one id whose nlink was never bumped).
 *
 *   fanin == nlink   correct
 *   fanin <  nlink   missing_names: a name is gone
 *   fanin >  nlink   stale_dirents: a name the row does not account for
 *
 * Directories (POSIX nlink 2) and engine-internal 0x01 owner entries are
 * not audited; see the implementation comment for why. `names` is what the
 * ordinary namespace walk reaches, so it is directly comparable with what
 * invf-verify --deep walks.
 *
 * Returns 0 = audit completed (read *mismatch*), -1 = the walk failed. */
#define INVFS_NLINK_FAULT_MAX 16
typedef struct {
    uint64_t id;
    uint32_t nlink;
    uint32_t fanin;
    const char *reason;   /* "stale-dirent" | "missing-name" | "dead" */
    char     name[192];   /* one name that resolves to the id */
} invfs_nlink_fault;

typedef struct {
    uint64_t names;          /* user names the walk reached */
    uint64_t inodes;         /* live non-directory inode rows audited */
    uint64_t missing_names;  /* sum of (nlink - fanin) over offenders */
    uint64_t stale_dirents;  /* sum of (fanin - nlink) over offenders */
    uint64_t dead_names;     /* names whose inode row is not live */
    uint64_t orphan_rows;    /* live rows NO name resolves to (reported,
                             * non-fatal: see the implementation comment) */
    uint64_t nfault;         /* faults stored in fault[] (< MAX) */
    uint64_t nfault_total;   /* faults found */
    int      mismatch;       /* 1 = the accounting does not balance */
    invfs_nlink_fault fault[INVFS_NLINK_FAULT_MAX];
} invfs_nlink_audit;

int vol_nlink_audit(invfs_volume *v, invfs_nlink_audit *out);

/* ---- recipe-resolvability audit (metadata store, fsck) ---------------------------
 * The other half of "can this volume still be read". The nlink audit above
 * compares the NAMES against the rows; the page walk (vol_fsck.c) compares
 * the pages against their CRCs. Neither one ever resolves the 32-byte
 * content address an inode row carries, so a live inode whose recipe blob
 * cannot be loaded -- the key is gone, or the bytes no longer hash to the
 * address that names them -- was invisible: every page verified, every
 * fan-in balanced, verdict OK, and the read path (vol_read_inode) failing
 * on the file.
 *
 * This walks the live inode set and asks, for each inode that claims
 * content, exactly the question vol_read_inode asks: does the recipe load,
 * does it parse, and does it AGREE with the row (WP303: the row's size
 * must equal the recipe header's file_size, every entry must land inside
 * it without overlapping, and the entries must cover exactly the row's
 * size -- vol_read_inode and vol_decode_ast_entries refuse anything else,
 * so a row that disagrees is an unreadable file fsck used to call clean).
 * WP613 extends the audit one layer down: a coherent recipe whose DATA
 * segment no longer decodes (torn write, dm chaos -- the framed CRC or
 * the length-exact decode fails) is named SEGMENT, because the read path
 * refuses the file exactly as it refuses a missing blob. The probe is
 * still metadata-cheap (framed read + decode per payload entry, no
 * transcoder stack); the full byte walk stays `invf-verify`'s job.
 *
 * Detected and reported, never repaired by -f: a recipe blob is addressed by the
 * hash of its own contents, so there is nothing left to rebuild it from.
 * See the -f contract in src/cli/fsck.c.
 *
 *   INVFS_RECIPE_BAD_MISSING  vol_recipe_load refused: the key is not
 *                             in the base tree, the delta shadows it with a
 *                             delete, or the blob's bytes do not hash to
 *                             the address the row names
 *   INVFS_RECIPE_BAD_CORRUPT  the blob loaded and failed to parse
 *   INVFS_RECIPE_BAD_INCOHERENT the blob loads and parses, but the row
 *                             and the recipe disagree (size mismatch,
 *                             entry out of bounds, overlapping entries, or
 *                             coverage break). The read path refuses the
 *                             file; fsck names it. Sharing alone is NOT
 *                             incoherence: dedupe legitimately leaves two
 *                             rows on one blob, so a shared blob whose
 *                             rows all agree stays clean.
 *   INVFS_RECIPE_BAD_SEGMENT the blob loads, parses and coheres, but a
 *                             data segment underneath it no longer
 *                             decodes (WP613): the read path serves EIO
 *                             for the file. TEXT-batch and WINDOW_SRC
 *                             entries own no segment here and are never
 *                             probed. Repair is the explicit
 *                             `invf-fsck --cut`, never -f.
 */
#define INVFS_RECIPE_BAD_MISSING 1
#define INVFS_RECIPE_BAD_CORRUPT 2
#define INVFS_RECIPE_BAD_INCOHERENT 3
#define INVFS_RECIPE_BAD_SEGMENT 4
#define INVFS_RECIPE_BAD_MAX 16
typedef struct {
    uint64_t id;             /* the inode whose content is unreadable */
    uint32_t kind;           /* INVFS_RECIPE_BAD_* */
    uint64_t size;           /* the size the row claims */
    char     name[192];      /* one name that resolves to the id, or "" */
} invfs_recipe_fault;

typedef struct {
    uint64_t checked;        /* live inodes whose recipe was resolved */
    uint64_t bad;            /* offenders (sum, not per fault) */
    uint64_t nfault;         /* faults stored in fault[] (< MAX) */
    uint64_t nfault_total;   /* faults found */
    invfs_recipe_fault fault[INVFS_RECIPE_BAD_MAX];
} invfs_recipe_audit;

/* Returns 0 = audit completed (read *out*), -1 = the live-inode walk
 * failed, in which case the caller must treat the result as PARTIAL. */
int vol_recipe_audit(invfs_volume *v, invfs_recipe_audit *out);
/* Same as vol_recipe_audit, controlling whether payload data segments are
 * decoded (`probe_segments=1`, full check) or skipped (`probe_segments=0`,
 * fast metadata + recipe check). */
int vol_recipe_audit_ex(invfs_volume *v, invfs_recipe_audit *out,
                        int probe_segments);

/* ---- damage ledger (WP-J): per-file damage enumeration, read-only ----
 * One row per live file the volume cannot read back fully, as named by the
 * same walks fsck runs: quarantined key ranges blocking live rows (torn-*)
 * plus unloadable recipe blobs, plus torn data segments (WP613: a coherent
 * recipe whose segment no longer decodes -- segment-torn; verify's byte
 * walk and this ledger must agree on it, suites union both lists).
 * Kinds are stable strings via vol_damaged_kind(). At most `cap` rows;
 * returns stored count, or -1 when any walk failed OR the list truncated
 * (caller must treat -1 as PARTIAL: an incomplete ledger proves nothing
 * and a gate built on it must fail closed, never pass open). */
#define INVFS_DMG_MAX 32
enum {
    INVFS_DMG_TORN_RECIPE = 0,  /* live row needs a 0x04 key in quarantine */
    INVFS_DMG_TORN_XATTR  = 1,  /* live row needs a 0x03 key in quarantine */
    INVFS_DMG_TORN_ROW    = 2,  /* a resolving name needs a row in quarantine */
    INVFS_DMG_RECIPE_CORRUPT = 3, /* blob loads but does not parse */
    INVFS_DMG_RECIPE_MISSING = 4, /* blob absent/shadowed/hash-mismatched */
    INVFS_DMG_RECIPE_INCOHERENT = 5, /* blob loads+parses but the row and the
                                      * recipe disagree (WP303): the read
                                      * path refuses the file */
    INVFS_DMG_SEGMENT_TORN = 6 /* coherent recipe, but a data segment
                                      * underneath it no longer decodes
                                      * (WP613): the read path serves EIO */
};
typedef struct {
    uint64_t id;
    uint64_t size;
    uint32_t kind;       /* INVFS_DMG_* */
    char     name[192];  /* one resolving name, or "" */
} invfs_damaged_file;
const char *vol_damaged_kind(uint32_t kind);
int vol_damaged_files(invfs_volume *v, invfs_damaged_file *out, int cap);
/* The ledger's wire format, in one place: `damaged<TAB>id<TAB>name<TAB>kind
 * <TAB>size` per row. Returns rows printed, or -1 when the walk could not
 * complete (fail closed: never present a short list as complete). */
int vol_damaged_ledger(FILE *out, invfs_volume *v, int cap);

/* ---- WP613: explicit content-cut for torn data segments ----
 * A torn data segment (framed CRC or length-exact decode fails) makes the
 * read path serve EIO for the whole file. vol_content_cut salvages the
 * provably-good leading prefix: it rewrites the row to a prefix recipe
 * (fresh blob under its own hash + delta-published row, caller flushes),
 * verifies the cut file reads back byte-identical to the decoded prefix,
 * and names every dropped span (inode + byte range + seg + pba).
 * Explicit only (invf-fsck --cut, never default); dry=1 plans changes
 * nothing. Files with no good leading span, or unreadable with all spans
 * decoding, are UNCUTTABLE and left EIO. See src/core/vol_cut.c. */
#define INVFS_CUT_MAX 32
typedef struct {
    uint64_t id;
    uint64_t kept;       /* surviving prefix bytes (new file size) */
    uint64_t dropped;    /* bytes given up (row_size - kept) */
    uint64_t bad_off;    /* byte offset of the first torn span */
    uint64_t bad_len;    /* its length */
    uint64_t bad_pba;    /* its segment address */
    uint32_t bad_seg;    /* its recipe entry index */
    int cut;             /* 1 = cut + verified, 0 = named but untouched */
    char name[192];
} invfs_cut_row;
typedef struct {
    uint64_t scanned;      /* live content inodes walked */
    uint64_t clean;        /* read back whole */
    uint64_t torn;         /* EIO with a resolvable coherent recipe */
    uint64_t other_bad;    /* EIO at the recipe layer (other kinds' beat) */
    uint64_t cut;          /* rows rewritten + verified */
    uint64_t would_cut;    /* dry-run plan count */
    uint64_t verify_failed;/* row published but re-read mismatched */
    uint64_t cut_bytes;    /* surviving bytes kept */
    uint64_t drop_bytes;   /* bytes named as dropped */
    uint64_t ncut;         /* rows[] with cut=1 */
    uint64_t nuncut;       /* rows[] with cut=0 */
    uint64_t n;            /* rows stored */
    invfs_cut_row rows[INVFS_CUT_MAX];
} invfs_content_cut_report;
int vol_content_cut(invfs_volume *v, int dry,
                    invfs_content_cut_report *rep);

/* ---- WP-M14:  fold (merge delta into base, atomic publish, reset) --
 * Fold applies every live delta record to a COW copy of the base B+-tree,
 * publishes the new root through the WP-M2 double slot, and only then resets
 * the delta (design §5, the add-before-remove rule). The base is immutable
 * between folds, so readers need no lock; the reset-after-publish ordering is
 * what makes a lock-free reader that reads delta-then-base stay consistent.
 * Fold is not required for correctness -- the delta can grow to a threshold --
 * but bounds mount latency and space (D1/D2). Reclaim of the displaced base
 * pages is WP-M15; the pre-fold root pin is WP-M16. */
/* Merge the delta into the base and reset the recent tier. 0 = ok (or a
 * no-op when the delta is empty), -1 = error (the volume is left at its
 * pre-fold state, or at the published-but-not-reset state on an error after
 * publish, which replay handles idempotently). */
int vol_fold(invfs_volume *v);
/* Fold only when the D2 trigger fires (delta byte threshold, record count,
 * or oldest-record age); otherwise a no-op. Returns 1 = folded, 0 = below
 * threshold / empty, -1 = error. This is what WP-M18's sweep calls. */
int vol_fold_request(invfs_volume *v);
/* Optional lock-handoff hooks for background daemon folding: when non-NULL,
 * vol_fold_request_mt() releases the caller's coarse lock (e.g. g_io_lock)
 * around the long read-only verify (btree_check_tolerant) and post-publish
 * orphan reclaim phases so foreground reads/writes continue uninterrupted. */
typedef struct vol_fold_lock_ops {
    void (*unlock)(void *ctx);
    void (*lock)(void *ctx);
    void *ctx;
} vol_fold_lock_ops;
int vol_fold_request_mt(invfs_volume *v, const vol_fold_lock_ops *ops);
/* Signal any long-running background metadata walk (verify, orphan reclaim)
 * on this volume to abort cooperatively (e.g. on FUSE shutdown/unmount). */
void vol_bg_abort(invfs_volume *v);
/* Non-zero while a fold/verify/reclaim pass holds the fold gate. */
int vol_fold_is_active(const invfs_volume *v);
/* Reset cooperative abort flag once background threads have joined. */
void vol_bg_abort_clear(invfs_volume *v);
/* 1 if delta meets D2 fold thresholds (silent, no stderr output), else 0. */
int vol_fold_needed(invfs_volume *v);
/* Force the next fold regardless of the age component of the trigger (used
 * by tests and by an explicit operator sweep). */
void vol_fold_reset_age(invfs_volume *v);
/* WP-M18: M15 reclaim hook. Called after fold (or stand-alone) to diff
 * old vs new root and free unreferenced pages. Currently a stub; M15 fills it.
 * Idempotent: safe to call even if fold has not run. */
void vol_reclaim_schedule(invfs_volume *v);
/* Fold trigger thresholds (D2; measured in vol_fold.c). */
void vol_fold_trigger(uint64_t *bytes, uint64_t *records, uint64_t *age_s);

/* ---- WP-M7:  xattr tree (base B+-tree namespace) ------------------
 * Named xattrs are keyed by
 *     0x03 || inode_id:u64 BE || name_len:u16 BE || name
 * and carry the raw value bytes (name is in the key), so one inode's xattrs
 * are a contiguous key range (ordered by name_len, then name). This replaces the v2 INO2 TLV
 * area for VOLF_META volumes; the v2 path is untouched when VOLF_META is clear.
 * Mutations go straight to the base tree (no delta yet) and publish the root
 * through the WP-M2 double slot. `vol_inode_delete` drops the whole xattr
 * range, which is how unlink/rmdir at nlink 0 reclaims an inode's keys.
 * These are the engine behind the `vol_*_xattr` (volume.h) dispatch. */
/* getxattr(2) semantics: 0 = ok with *vlen set; *vlen == 0 on input is a
 * size query; -1 = ENODATA; -2 = ERANGE (buffer too small). */
int vol_xattr_get(invfs_volume *v, uint64_t inode_id, const char *name,
                     void *val, size_t *vlen);
/* Insert or replace. 0 = ok, -1 = error, -2 = ERANGE (value too large). */
int vol_xattr_set(invfs_volume *v, uint64_t inode_id, const char *name,
                     const void *val, size_t vlen);
/* Physical delete of the named xattr. An absent name is -1 (ENODATA). */
int vol_xattr_del(invfs_volume *v, uint64_t inode_id, const char *name);
/* Ordered scan of an inode's xattr names (one callback per name, no
 * duplicates, in key order: name_len then name). The name is NUL-terminated
 * and valid only for the duration of the callback; a non-zero return aborts
 * the scan and is propagated. 0 = complete. */
typedef int (*vol_xattr_cb)(void *ctx, const char *name, size_t nlen);
int vol_xattr_scan(invfs_volume *v, uint64_t inode_id,
                      vol_xattr_cb cb, void *ctx);

/* ---- WP-M12: delta-backed mutations (the recent tier) ----------------
 * The WP-M5/M6/M7 entry points above stay the base-only path (COW + root
 * publish) so the fold (WP-M14) and the WP-M11 overlay driver keep using
 * them. These *_delta_* variants append the same key/value to the delta log
 * instead, leaving the base immutable between folds; the WP-M11 overlay
 * (delta first, then base) makes them read-visible immediately. Delete
 * variants append INVFS_DELTA_FLAG_DELETE records; a delta delete at an
 * inode cascades the inode's xattr keys. Return 0 = ok, -1 = error, and
 * the xattr set's -2 = value too large. All are no-ops/errors on a v2
 * volume, and honour VOLF_READONLY like vol_delta_append. */
int vol_inode_delta_put(invfs_volume *v, uint64_t inode_id,
                           const invfs_inode *in);
int vol_inode_delta_delete(invfs_volume *v, uint64_t inode_id);
/* WP607: row-key builder for retire entries (big-endian inode id). */
void vol_inode_row_key(uint64_t id, uint8_t k[8]);
int vol_dirent_delta_put(invfs_volume *v, uint64_t parent,
                            const char *name, uint64_t child);
int vol_dirent_delta_del(invfs_volume *v, uint64_t parent,
                            const char *name);
int vol_xattr_delta_set(invfs_volume *v, uint64_t inode_id,
                           const char *name, const void *val, size_t vlen);
int vol_xattr_delta_del(invfs_volume *v, uint64_t inode_id,
                           const char *name);

/* rewrite `name`'s record carrying `meta` (xattrs preserved); data blocks and
 * the AST are untouched — the L2P keys move to the new inode id internally.
 * Returns the new inode id, or 0 on failure (volume untouched). */
uint64_t vol_apply_meta(invfs_volume *v, const char *name,
                        const invfs_meta_pub *meta);
/* create + embed metadata (INO2 ext) in one record append — avoids the
 * separate vol_apply_meta rewrite for callers that already know the POSIX
 * identity (e.g. bulk import). NULL meta falls back to vol_create_file. */
uint64_t vol_create_file_with_meta(invfs_volume *v, const char *name,
                                   const uint8_t *data, size_t len,
                                   const invfs_meta_pub *meta);
/* overwrite (or create) a file with inline metadata: same as vol_replace_file
 * but embeds the INO2 ext in one append (no separate vol_apply_meta). */
uint64_t vol_replace_file_with_meta(invfs_volume *v, const char *name,
                                    const uint8_t *data, size_t len,
                                    const invfs_meta_pub *meta);
/* create a symlink (target stored in the record's meta ext) or a special
 * node (FIFO/SOCK/CHR/BLK; no data segments). Return inode id / 0. */
uint64_t vol_create_symlink(invfs_volume *v, const char *name,
                            const char *target);
uint64_t vol_create_special(invfs_volume *v, const char *name,
                            uint8_t type, uint16_t mode, uint64_t rdev);
/* hard link: a second name for the same inode. On a  (VOLF_META) volume
 * the shared inode row's nlink is incremented, so unlinking one name
 * leaves the row, its xattrs and its data reachable through the survivors;
 * the row is deleted only at nlink == 0. On v2 the old record-clone path
 * is unchanged and still carries the no-block-refcount caveat: unlinking
 * EITHER name retires the shared blocks and dangles the survivor (WP6),
 * so v2 links stay intended for transient locks/atomic-replace patterns
 * (portage), not permanent aliasing (cleanup is WP-M21). */
int vol_hardlink(invfs_volume *v, const char *from, const char *to);
size_t vol_collect_sweepables(invfs_volume *v, uint64_t *ids, size_t max);

/* The sweep-id collection, with the truncation made VISIBLE.
 *
 * vol_collect_sweepables() stores at most `max` ids and returns how many it
 * stored; a caller that compares that against nothing cannot tell a complete
 * list from a strict prefix of one. vol_collect_sweepables_ex() adds
 * *found_out: the number of sweepable inodes the walk actually SAW. The
 * predicate is exact --
 *
 *     found == n   the walk reached the end of the live set: COMPLETE
 *     found  > n   the buffer filled with inodes still to come: TRUNCATED,
 *                  and n is only a prefix, by exactly found - n
 *
 * (The conservative test a caller may use instead, `n == max`, cannot tell
 * "exactly full" from "overflowing" and costs an extra walk; this does not.)
 * On v3 the walk STOPS one entry past the cap, so counting costs nothing:
 * found is exact in the complete case and a lower bound in the truncated one.
 * On v2 every record is resolved regardless of the cap, so it is always exact.
 *
 * vol_collect_sweepables_grow() is the collector a caller should normally
 * reach for: it doubles *ids_io and re-collects until a collect comes back
 * complete, and returns 0 only in that case. It returns -1 when realloc fails
 * or the capacity would overflow -- and then *n_out is a strict subset with
 * *found_out above it, so the shortfall is reported rather than assumed away.
 * The caller decides what a short list is worth, and it cannot skip that
 * decision: a sweep that reports success having swept a subset is worse than
 * one that refuses.
 *
 * WP135: `*rc_out` is the live-set WALK's own status. Without it the caller
 * had only `found`/`n`, and a walk that STOPPED (a quarantined base page)
 * makes found == n -- it saw exactly what it stored -- which reads as
 * COMPLETE. So `found == n` proves "not truncated by the cap", never "the
 * walk reached the end". A short list has two causes now, the cap and the
 * walk, and only vol_collect_sweepables_grow() can see both. */
size_t vol_collect_sweepables_ex(invfs_volume *v, uint64_t *ids, size_t max,
                                 size_t *found_out, int *rc_out);
int vol_collect_sweepables_grow(invfs_volume *v, uint64_t **ids_io, size_t *cap_io,
                                size_t *n_out, size_t *found_out);

/* The same growing collect, also returning the id -> path names it was
 * handed by the walk (WP-NAME-SNAPSHOT). The collect callback already
 * receives a name per inode -- vol_iter_live_inodes builds that map during
 * the same walk -- so filling the snapshot here costs no extra namespace
 * walk. That is the point: a sweep pass that built the snapshot separately
 * paid TWO whole walks before its first file.
 *
 * *names_io is a fresh snapshot on success and NULL when the caller passed
 * NULL, when the index could not be allocated, or on the -1 return. Only
 * accepted ids are mapped (the list and the map always agree). The names
 * remain HINTS: vol_sweep_name_of_hint re-proves each one against the live
 * tree before it is used. */
int vol_collect_sweepables_grow_named(invfs_volume *v, uint64_t **ids_io,
                                     size_t *cap_io, size_t *n_out,
                                     size_t *found_out,
                                     vol_name_index **names_io);

/* ---- WP4b: incremental ranged-write sessions ----
 * Streaming write path: begin a session for `name` (truncate != 0 drops
 * the old content at first use), then vol_write_range any [off,len)
 * window in any order -- each INVFS_SEGMENT_SIZE segment is
 * read-modify-written to a NEW pba (never in place) the first time it is
 * touched; vol_truncate extends (zero-filled) or shrinks the logical
 * size; commit appends the new inode record and only then retires the
 * old version (the vol_replace_file ordering); abort rolls back to the
 * pre-session state.
 * A file stored swept (ZSTD/PPMD/batched/container) is materialized back
 * to RAW segments at the first write -- a write is an implicit downgrade
 * (v1 policy). Return values: 0 ok, -2 ENOSPC (reserve guard), -1 other.
 * Per-session memory: O(segments) metadata, no file-data buffering.
 * Engine-level crash contract: pre-commit crash leaves the old version
 * live; fsck purges orphaned maps/blocks. */
#define INVFS_SEGMENT_SIZE (64u * 1024u)   /* RAW segment granularity */
typedef struct invfs_wsession invfs_wsession;
uint64_t vol_write_begin(invfs_volume *v, const char *name, int truncate,
                         invfs_wsession **out);
int  vol_write_range(invfs_wsession *ws, uint64_t offset,
                     const uint8_t *data, size_t len);
int  vol_write_truncate(invfs_wsession *ws, uint64_t len);
int  vol_write_punch_hole(invfs_wsession *ws, uint64_t offset, uint64_t len);
int  vol_write_zero_range(invfs_wsession *ws, uint64_t offset, uint64_t len,
                          int keep_size);
/* read the session's current (uncommitted) logical view -- lets a mount
 * serve .write data before commit; returns bytes read or -1 */
int  vol_write_read(invfs_wsession *ws, uint64_t offset,
                    uint8_t *buf, size_t len);
int  vol_write_commit(invfs_wsession *ws);
void vol_write_abort(invfs_wsession *ws);
int  vol_write_active_name(invfs_volume *v, const char *name);
int  vol_write_active_id(invfs_volume *v, uint64_t inode_id);

/* whole-volume statistics for tools/UIs (read-only walk). */
typedef struct {
    uint64_t files, dirs, links, special;
    uint64_t tombstones, bad_records;
    uint64_t logical_bytes, biggest_size;
    char     biggest_name[256];
    /* per-zone split: physical = CONTENT CLASS (the AST zone tag of the
     * referencing entry, resolved through the L2P; each physical block is
     * attributed once). WP-DZ: zone boundaries are advisory, so a bitmap
     * scan over the raw/shadow REGIONS would misreport -- raw-class blocks
     * routinely live past raw_zone_blocks once the raw share is exceeded.
     * (vol_zone_used_bytes remains for region/pba-range questions, e.g.
     * the WP26 watermark's raw-region fill.) */
    uint64_t raw_used_bytes, shadow_used_bytes;
    uint64_t text_used_bytes;      /* physical TEXT class (shared batches) */
    uint64_t unclaimed_used_bytes; /* allocated in the data region but
                                    * referenced by no live record (orphans
                                    * awaiting fsck, crash debris) */
    uint64_t logic_raw_bytes, logic_shadow_bytes;
    uint64_t logic_text_bytes;   /* zone==TEXT (PPMd batch members), WP10 */
    /* "data garbage": bytes stored VERBATIM because no codec won
     * (algo == INVFS_ALGO_NONE on a data entry). Two reasons this is worth a
     * column of its own rather than being folded into the classes: it is the
     * only number an operator can ACT on (the stored size equals the logical
     * size, so a repack, a stronger codec or dropping the file returns the
     * whole amount), and it is invisible in the class breakdown -- an
     * uncompressed image of zeros shows as "uncompressed 64 MiB, 14.7x" and
     * looks healthy while every byte of it is verbatim. Physical counts each
     * block once, same rule as the other classes. */
    uint64_t verbatim_used_bytes;   /* physical, verbatim class */
    uint64_t verbatim_logic_bytes;  /* logical bytes of those entries */
} invfs_volume_stats;
int vol_compute_stats(invfs_volume *v, invfs_volume_stats *out);
uint64_t vol_zone_used_bytes(invfs_volume *v, uint64_t start_blk, uint64_t end_blk);
void vol_hot_counters(invfs_volume *v, uint64_t *files, uint64_t *dirs,
                      uint64_t *tombstones, uint64_t *logical_bytes);

/* xattrs stored inside the same INO2 ext (TLVs). val semantics like
 * getxattr(2): size query via *vlen==0. list returns NUL-separated names.
 *
 * vol_get_xattr returns FOUR distinguishable answers, and a caller that
 * treats any of them as "this inode has no such xattr" is wrong in a way
 * that matters: the first two used to be the same value, which is how an
 * unreadable inode row came to mean a file with no POSIX ACL on it.
 *
 *   0          found; *vlen set.
 *   -ENODATA   the xattr is genuinely not there.
 *   -EIO       the row could not be read, or the value could not be
 *              assembled. Says nothing about whether the xattr exists.
 *   -ERANGE    the caller's buffer is smaller than the value.
 *   -EINVAL    unusable arguments (NULL, or a name outside 1..INVFS_MAX_NAME).
 *
 * A caller whose decision DEPENDS on the difference -- a permission
 * evaluator, a checksum, a class of behaviour -- must check -EIO separately
 * and fail closed. See src/cli/fuse_fs.c perm_check_cred.
 */
int vol_get_xattr(invfs_volume *v, uint64_t inode_id, const char *xn,
                  void *val, size_t *vlen);
int vol_set_xattr(invfs_volume *v, uint64_t inode_id, const char *xn,
                  const void *val, size_t vlen);
int vol_remove_xattr(invfs_volume *v, uint64_t inode_id, const char *xn);
/* bytes needed for the NUL-separated name list, 0 for an inode with no
   xattrs, -2 for a buffer too small, -EIO if the store could not be read.
   A read failure is never 0. */
int vol_list_xattr(invfs_volume *v, uint64_t inode_id,
                   char *buf, size_t bcap);

/* accessors for tools */
const invfs_superblock *vol_sb(invfs_volume *v);

/* WP59: codec-policy descriptor (PCK0).
 * vol_pck0_present: 1 = a valid PCK0 was loaded at open.
 * vol_pck0: returns a pointer to the loaded descriptor (NULL if absent).
 * vol_pck0_gate_failed: 1 if the mount gate refused the volume.
 * vol_pck0_gate_msg: the refusal reason (empty string if gate passed). */
int  vol_pck0_present(const invfs_volume *v);
const invfs_pck0 *vol_pck0(const invfs_volume *v);
int  vol_pck0_gate_failed(const invfs_volume *v);
const char *vol_pck0_gate_msg(const invfs_volume *v);

/* Reconstructed-content cache (arc.h). Reported rather than hidden because
   "the cache is present" and "the cache is being used" are different claims,
   and only the counters can tell them apart -- a ranged read that silently
   rebuilt the file every time would pass every correctness assertion. */
void vol_arc_stats(invfs_volume *v, invfs_arc_stats *out);

/* In-memory breakdown of volume-owned metadata bitmaps and index structures.
 * These bytes are already part of process RSS, reported separately so heap
 * growth can be attributed between ARC, file-table, and metadata indexes. */
typedef struct {
    size_t bitmap_bytes;     /* bitmap + bm_dirty + spn_bitmap + seal_dirty + meta_type_bitmap */
    size_t pba_ref_bytes;    /* pba_ref open-addressing hash table */
    size_t delta_idx_bytes;  /* coalescing delta_index (slots + keys + ins_log) */
    size_t heat_tab_bytes;   /* heat_tab hash table */
    size_t tier_bytes;       /* tier + rawm sorted arrays */
    size_t cpack_map_bytes;  /* parsed container map cache */
    size_t other_meta_bytes; /* meta_mapper + rcache + pending + tz/bz + struct */
    size_t total_bytes;
    size_t pba_ref_entries;
    size_t delta_entries;
    size_t heat_entries;
} invfs_mem_stats;
void vol_mem_stats(invfs_volume *v, invfs_mem_stats *out);

/* Start the pba_ref warmup thread explicitly. vol_open starts it on its own
 * unless INVFS_PBA_WARMUP says otherwise, and the FUSE mount defers it to this
 * call so the thread cannot race the namespace walk that is about to compute the
 * very same map (measured 41% of a cold walk, 2026-11-25). Idempotent: a second
 * call while it runs is a no-op. */
int  vol_pba_warmup_start(invfs_volume *v);

/* ENOSPC policy helpers (defined in volume.c) */
int vol_write_enabled(invfs_volume *v);
void vol_set_readonly(invfs_volume *v, int ro);
uint64_t vol_free_blocks_cached(invfs_volume *v);
uint64_t vol_write_guard(invfs_volume *v);
const uint8_t *vol_bitmap(invfs_volume *v, uint64_t *blocks_out);
uint64_t vol_inode_area_pos(invfs_volume *v);
uint64_t vol_inode_area_start(invfs_volume *v);
uint64_t vol_inode_area_end(invfs_volume *v);
/* bytes still available for new inode records (append-only area) */
uint64_t vol_inode_area_free(invfs_volume *v);
uint64_t vol_journal_pos(invfs_volume *v);

/* iterate inode area: returns next record offset or 0 at end;
 * fills hdr if magic matches INOD/TOMBSTONE */
#define INODE_REC_MAGIC 0x444F4E49u  /* "INOD" LE */
#define TOMBSTONE_MAGIC 0x544C4544u  /* "DELT" LE */
uint64_t vol_inode_next(invfs_volume *v, uint64_t pos, uint32_t *magic_out,
                        uint64_t *inode_out, uint64_t *size_out,
                        char *name_out, size_t name_cap, uint32_t *rec_len_out);

uint64_t vol_count_free(invfs_volume *v);
/* per-REGION free counters (maintained incrementally by alloc/free):
 * 0 ok, -1 no volume. WP-DZ: the regions are the advisory zone extents,
 * and this region view is exactly what the WP23/WP26 pressure ladder
 * reads (raw-region fill). For tests/probes that need the engine's own
 * view of zone pressure (e.g. test-rawadapt's fill targeting). */
int vol_zone_free(invfs_volume *v, uint64_t *raw_free, uint64_t *raw_total,
                  uint64_t *shadow_free, uint64_t *shadow_total);
int invfs_jxl_compress(const uint8_t *jpeg, size_t jpeg_len,
                       uint8_t **jxl_out, size_t *jxl_len);
int invfs_jxl_decompress(const uint8_t *jxl, size_t jxl_len,
                         uint8_t **jpg_out, size_t *jpg_len);
uint64_t vol_create_jxl_file(invfs_volume *v, const char *name,
                             const uint8_t *jxl, size_t jxl_len,
                             uint64_t orig_size);
int invfs_ape_decompress(const uint8_t *ape, size_t ape_len,
                         uint8_t **flac_out, size_t *flac_len);
int invfs_ape_to_wav(const uint8_t *ape, size_t ape_len,
                     uint8_t **wav_out, size_t *wav_len);
/* Whether a component occupies the legacy decomposition namespace. */
int vol_name_uses_internal_suffix(const char *name);
uint64_t vol_create_tar_file(invfs_volume *v, const char *name,
                             const uint8_t *tar, size_t tar_len);
uint64_t vol_create_png_file(invfs_volume *v, const char *name,
                            const uint8_t *png, size_t png_len);
/* WP620: PNG -> NBLI blob + IVPN recipe (the PNGR shape with the pixel
 * codec swapped). 0 = refused (file stays RAW); the caller stamps. */
uint64_t vol_create_nbli_file(invfs_volume *v, const char *name,
                              const uint8_t *png, size_t png_len);
/* WP620: NBLI blob -> pixels (pack decode of the "name!nbli" sibling).
 * 0 on ok (mirrors invfs_png_from_jxl's contract). */
int invfs_png_from_nbli(invfs_volume *v, uint64_t nbli_inode,
                        uint8_t **rgb, size_t *rgb_len);
uint64_t vol_create_gz_file(invfs_volume *v, const char *name,
                            const uint8_t *gz, size_t gz_len);
uint64_t vol_create_ape_file(invfs_volume *v, const char *name,
                             const uint8_t *ape, size_t ape_len,
                             uint64_t orig_size);
int invfs_pmp_compress(const uint8_t *mp3, size_t mp3_len,
                       uint8_t **pmp_out, size_t *pmp_len);
int invfs_pmp_decompress(const uint8_t *pmp, size_t pmp_len,
                         uint8_t **mp3_out, size_t *mp3_len);
uint64_t vol_create_pmp_file(invfs_volume *v, const char *name,
                             const uint8_t *pmp, size_t pmp_len,
                             uint64_t orig_size);

/* WP620: the two-way photo handler's codec choice (vol_sweep.c). Default
 * jxl; nbli is opt-in via -o photo_codec=nbli (setter) or
 * INVFS_PHOTO_CODEC=nbli (env fallback for the offline tools). */
void invfs_set_photo_codec_nbli(int on);
int  invfs_photo_codec_nbli(void);

/* ---- WP10: memory policy + storage class + text batching ---- */

/* Memory policy setters (mount options arc_limit=/dec_mem_limit=, CLI tools
 * use env INVFS_ARC_BYTES/INVFS_DEC_MEM_LIMIT). Admission is enforced at
 * SWEEP time only; the read path never refuses stored data. */
void     vol_set_arc_budget(invfs_volume *v, uint64_t bytes);     /* 0 = keep */
/* Explicitly off (-o arc_limit=0). The setter's 0 means "keep", so the
 * mount option cannot express "off" through it. */
void     vol_disable_arc(invfs_volume *v);
void     vol_set_dec_mem_limit(invfs_volume *v, uint64_t bytes);  /* 0 = default */
uint64_t vol_get_dec_mem_limit(invfs_volume *v);

/* WP16b: the volume's codec profile (INVFS_PROFILE_* from codec.h), parsed
 * from INVFS_PROFILE at vol_open (default INVFS_PROFILE_BALANCED). */
unsigned vol_get_profile(const invfs_volume *v);

/* Seal + commit the partial PPMd text batch. Drivers (invf-sweep, daemon
 * drain) call this at the end of a sweep run. 0 = ok/flushed, 1 = nothing
 * pending, <0 = error. */
int vol_tz_flush(invfs_volume *v);

/* Candidates currently sitting in the sweep-run batching accumulators
 * (binary = the WP14a binary one, 0 = text). For the sweep driver's flush
 * summary: parts deferred at container-explode time never produced a
 * per-file walk line, so only the accumulator count is the truth. */
size_t vol_acc_pending(const invfs_volume *v, int binary);

/* WP14b M2: part count of the exe carve behind the last rc-11 answer of
 * vol_sweep_one (the sweep driver prints it: "exe media -> JXL (N parts)") */
unsigned vol_exer_last_parts(const invfs_volume *v);

/* Text-zone GC (WP10 §7): reclaim owner batches no live member references.
 * Runs between the dedupe pass and vol_tz_flush in invf-sweep. Returns the
 * number of dead batches reclaimed, 0 = none, <0 = error. */
int vol_tz_gc(invfs_volume *v);

/* Offline per-segment dedupe (WP12(h)): BLAKE3 the stored bytes of every
 * live segment, keep one physical copy per hash, rewrite the duplicates'
 * RECORDS onto it (WP27: the entries carry their pbas, so the merge is a
 * record rewrite + position-kill, never an L2P re-key) and free the loser
 * blocks once their last live reference dies. Skips zone==TEXT entries
 * (WP10 §11), whole-file JXL/APE blobs, and inodes
 * deferred into the running sweep's text accumulator (their records are
 * retired by this run's vol_tz_flush). Runs between the sweep walk and
 * vol_tz_gc in invf-sweep; the caller's vol_flush persists the rewrites.
 * Returns the number of merged segments, <0 on error. */
typedef struct {
    uint64_t segments_hashed;
    uint64_t duplicate_candidates;
    uint64_t intra_candidates;
    uint64_t cross_candidates;
    uint64_t segments_merged;
    uint64_t intra_merged;
    uint64_t cross_merged;
    uint64_t blocks_freed;
} invfs_dedupe_stats;

typedef struct {
    const char *phase;
    uint64_t done;
    uint64_t total;
    uint64_t candidates;
    uint64_t merged;
    uint64_t cross_merged;
    uint64_t intra_merged;
    uint64_t freed;
} invfs_dedupe_progress;

typedef void (*invfs_dedupe_progress_fn)(void *user,
                                         const invfs_dedupe_progress *p);

int vol_sweep_dedupe_ex(invfs_volume *v, invfs_dedupe_stats *stats,
                        invfs_dedupe_progress_fn progress, void *progress_user);
int vol_sweep_dedupe(invfs_volume *v);

/* ---- whole-file recipe sharing (vol_recshare.c) ----
 * Groups live inodes by the hash of their DECODED stream and points every
 * duplicate at its donor's recipe blob. The count reported is BLOCKS whose last
 * owner was that loser, and it is an upper bound: the share-aware drain may keep
 * an extent another live recipe still names. See impl_docs/OPEN-ISSUES.md,
 * "Objective: recipe sharing". */
typedef struct {
    uint64_t files_hashed;
    uint64_t files_unreadable;
    uint64_t duplicate_groups;
    uint64_t files_shared;
    uint64_t logical_bytes_shared;
    uint64_t text_shares;       /* shares whose loser had TEXT-zone entries */
    uint64_t blocks_retired;
} invfs_recshare_stats;

int vol_sweep_recipe_share_ex(invfs_volume *v, invfs_recshare_stats *stats,
                              invfs_dedupe_progress_fn progress,
                              void *progress_user);
int vol_sweep_recipe_share(invfs_volume *v);

/* ---- WP19/WP27: heat counters + adaptive tiering ----
 * Heat lives in the record's INO2 ext as the "invfs.heat" xattr TLV
 * (invarifs.h): u16 LE read-heat (+1 per open-session touch of the inode
 * via the vol_read_* paths; RAM-only until the close/sweep fold) and u8
 * write-heat (born 1, old+1 carried across rewrites). Format v2 moved the
 * counters out of the L2P journal pads -- the read path never touches the
 * journal any more.
 *
 * vol_heat_sweep_begin: the once-per-RUN decay pass (rheat >>= 1,
 * wheat -= 1, persisted into the records). Drivers call it before the
 * sweep walk; vol_sweep_pending runs it internally.
 *
 * vol_heat_promote: extract read-hot PPMd batch members (rheat >= 8 after
 * the decay -- a single burst promotes iff it survives one halving) to
 * standalone per-segment ZSTD, stamped GENERIC{ZSTD}; the batch keeps a
 * hole vol_tz_gc reclaims as today. Never promotes BATCHED_BIN members
 * or past the budget (min(64, 10% of live TEXT members)). Runs after the
 * walk, before the dedupe pass; the caller's vol_flush persists. Returns
 * promotions, <0 on error. */
void vol_heat_sweep_begin(invfs_volume *v);
int  vol_heat_promote(invfs_volume *v);
/* WP27: persist the session's accrued read-heat into the records (the
 * fold, without the decay) -- for drivers/tests that persist heat at a
 * finer cadence than sweep runs. No-op on read-only/cold sessions. */
void vol_heat_persist(invfs_volume *v);

/* Storage-class flag (invfs.class xattr, see invarifs.h).
 * vol_get_class: 0 = found, 1 = absent. stamp writes only on change. */
int vol_get_class(invfs_volume *v, uint64_t inode_id,
                  uint8_t *cls, uint8_t *algo, uint16_t *gen);
int vol_stamp_class(invfs_volume *v, uint64_t inode_id,
                    uint8_t cls, uint8_t algo, uint16_t gen);

/* ---- WP20: --seal shadow-zone XOR parity ----
 * Stripes of k1 blocks over the shadow zone (RAW excluded; k1 = 32 by
 * default, 8..128 via the RDP0 descriptor); one parity block per stripe
 * holding the XOR of the stripe's occupied blocks.
 * WP20b adds layer 2: RS(32+m2, 32) stripes over the same occupancy model
 * (m2 parity blocks per 32 data blocks, GF(2^8), see rs.c), owned by
 * "\x01parity2*" records; layer-2 recovery is fsck-only (the runtime read
 * path is layer-1-only and still fails loudly beyond one bad block per
 * stripe).
 * Parity blocks are owned by hidden internal inodes "\x01parity",
 * "\x01parity1", ... (65535 stripes per owner record: AST num_blocks is
 * u16) via ordinary L2P maps, so fsck sees them as live. Sealing is
 * check-and-update: stripes are recomputed in memory and rewritten only
 * when the parity changed -- never delete-then-regenerate. */
typedef struct {
    uint64_t stripes;        /* stripes with >=1 covered block */
    uint64_t parity_blocks;  /* live parity blocks after the run */
    uint64_t updated;        /* parity blocks (re)written this run */
    uint64_t unchanged;      /* parity already correct (idempotent no-op) */
    uint64_t added;          /* stripes that gained parity this run */
    uint64_t freed;          /* parity blocks freed (empty stripes/unseal) */
    uint64_t unprotected;    /* stripes that wanted parity but got none */
    double   overhead_pct;   /* parity_blocks / covered blocks * 100 */
    /* WP20b: stripes skipped because no block in them changed since the
     * last successful reseal (the dirty bitmap; a fresh mount always
     * starts all-dirty, so this is nonzero only for second and later
     * reseals of one session) */
    uint64_t dirty_skipped;
    /* WP20b layer 2 (RS(32+m2,32) over GF(2^8)); all zero when off */
    uint64_t l2_stripes;
    uint64_t l2_parity_blocks;
    uint64_t l2_updated;
    uint64_t l2_unchanged;
    uint64_t l2_added;
    uint64_t l2_freed;
    uint64_t l2_unprotected;
    uint64_t l2_dirty_skipped;
    double   l2_overhead_pct;
} invfs_seal_report;

/* WP20b: set the redundancy configuration the next vol_seal applies and
 * persists in the RDP0 descriptor. k1 == 0 keeps the persisted/default
 * layer-1 stripe size; l2_algo < 0 keeps the persisted layer-2 shape,
 * l2_algo == 0 turns layer 2 off, l2_algo > 0 selects the codec
 * (INVFS_RDP0_L2_*, see invarifs.h/rs.h); m2 == 0 keeps the persisted
 * layer-2 width. Any change forces the next seal to a full pass. */
void vol_redun_config(invfs_volume *v, uint32_t k1, int l2_algo, uint32_t m2);
/* current effective config (k1 always >= 8; l2_algo/m2 0 = layer 2 off).
 * Returns 1 when a live RDP0 descriptor was loaded at open. */
int  vol_redun_state(const invfs_volume *v, uint32_t *k1, int *l2_algo,
                     uint32_t *m2);

/* unseal != 0: free every parity block and remove the owners.
 * 0 = ok, -1 = error (incl. read-only volume: sealing mutates). */
int vol_seal(invfs_volume *v, int unseal, invfs_seal_report *rep);
/* WP404: vol_seal with an explicit full-recompute escape hatch.
 * force_full != 0 skips the incremental gate (dirty bitmap, baseline
 * validation) and recomputes every group — the pre-WP404 behaviour.
 * The default stays incremental-when-provable: a group is skipped only
 * when a fresh encoding of the live bytes compares equal to the stored
 * parity (counted in unchanged AND dirty_skipped), and any doubt
 * (fresh mount, config change, unreadable footer/parity, changed group
 * count) falls back to the full pass. unseal/return contract as vol_seal. */
int vol_seal_ex(invfs_volume *v, int unseal, int force_full,
                invfs_seal_report *rep);

/* verify --deep leg: recompute every sealed stripe against its stored
 * parity block. All four counters are 0 on an unsealed volume. */
typedef struct {
    uint64_t sealed;       /* sealed stripes re-verified */
    uint64_t mismatched;   /* stored parity != recomputed (drift/corruption) */
    uint64_t missing;      /* occupied stripes without parity */
    uint64_t extra;        /* parity blocks over stripes with no content */
    /* WP20b layer 2 (RS); all zero when layer 2 is off */
    uint64_t sealed2;
    uint64_t mismatched2;
    uint64_t missing2;
    uint64_t extra2;
} invfs_seal_verify;

int vol_seal_verify(invfs_volume *v, invfs_seal_verify *out);

/* WP401 seal scrub: read-only per-group parity report. The scrub walks
 * the same re-encode-and-compare path vol_seal_verify does and, on top
 * of its counters, records WHICH groups drifted for WP402's --heal.
 * group is the 0-based index in parity-file order. reason is one of
 * "mismatched" (stored parity reads but disagrees), "missing" (the
 * group cannot be proven: parity unreadable, content hole where a sealed
 * file was deleted, trailing groups the live stream never completed, or
 * no parity file at all), "extra" (content past the sealed group
 * count). Precedence on a group marked twice is mismatched > missing /
 * extra (a positive disagreement beats "cannot prove").
 *
 * totals_out counts EXACTLY as vol_seal_verify would on the same volume
 * (same code path, same increments -- the scrub's `parity:` summary line
 * and verify --deep's agree), except the ledger carries the precise
 * reason where verify only has a counter: an unreadable parity block, a
 * trailing unprovable group, and an overflow group are listed missing /
 * missing / extra but counted mismatched, as verify counts them.
 *
 * Returns 0 = scrubbed (totals + ledger filled; ngroups may be 0),
 *         1 = unsealed (no footer file; totals zeroed, *nbad_out = 0),
 *         2 = footer present but untrusted/torn (the shapes verify
 *             reports as "treated as unsealed, never trusted"; totals
 *             zeroed, *nbad_out = 0),
 *        -1 = I/O or namespace failure (totals undefined).
 * Never writes. One walk fills a caller-owned ledger (*bad_out set,
 * NULL when no group drifted); free(*bad_out) when done. Layer 2 (RS)
 * has no live stripes on  (sealed2 et al. stay zero); the scrub covers
 * the native v1 seal only. */
typedef struct {
    uint32_t group;      /* group index in parity-file order */
    char reason[16];    /* "mismatched" | "missing" | "extra" */
} invfs_seal_badgroup;

int vol_seal_scrub(invfs_volume *v, invfs_seal_badgroup **bad_out,
                   size_t *nbad_out, invfs_seal_verify *totals_out);
/* WP402 explicit heal (invf-sweep --heal): reconstruct drifted groups
 * from parity, verify the reconstruction (whole-file BLAKE3s, never a
 * bare parity memcmp), write back only verified bytes, reverify.
 * gids == NULL heals every group detection names; explicit gids heal
 * exactly those. dry != 0 detects + prints the plan, writes nothing.
 * Groups whose erased symbols implicate symlink bytes, type-changed
 * names, or more losses than the m parity symbols cover are refused
 * per group (untouched); the footer is never rewritten. 0 = every
 * targeted group healed-or-clean and reverified, -1 otherwise. */
typedef struct {
    uint64_t groups_scanned;    /* sealed groups examined */
    uint64_t groups_targeted;   /* groups detection named (or listed) */
    uint64_t groups_healed;     /* data reconstructed + written + reverified */
    uint64_t groups_parity;     /* parity rewritten over intact data */
    uint64_t groups_clean;      /* targeted but already good (no writes) */
    uint64_t groups_failed;     /* refused or missed reverify, untouched */
    uint64_t bytes_rewritten;   /* file + parity bytes committed */
} invfs_seal_heal_report;

int vol_seal_heal(invfs_volume *v, const uint32_t *gids, size_t ngids,
                  int dry, invfs_seal_heal_report *rep);

/* WP20b layer-2 repair (invf-fsck --repair): scan every live shadow-zone
 * segment's framing CRC, then for each layer-2 stripe with failures try to
 * reconstruct the bad blocks with rs_decode (erasure search bounded by the
 * descriptor's m2, arbitrated by the stripes' stored parity AND the failed
 * segments' own CRC32C) and write the recovered blocks back. Stripes with
 * more damage than m2 (or whose reconstruction cannot prove itself) are
 * reported and left untouched -- never written with garbage. All counters
 * zero when no layer-2 seal is configured. */
typedef struct {
    uint64_t stripes_scanned;    /* layer-2 stripes holding a failed segment */
    uint64_t stripes_repaired;
    uint64_t blocks_rewritten;
    uint64_t unrecoverable;      /* stripes beyond repair, left untouched */
    uint64_t hypotheses;         /* decode attempts the erasure search spent */
} invfs_seal2_repair;

int vol_seal2_repair(invfs_volume *v, invfs_seal2_repair *rep);

/* 1 = the previous session did not close cleanly (and did not
 * auto-recover); rollback tools proceed anyway -- they ARE the recovery */
int  vol_needs_recovery(invfs_volume *v);
/* 1 = a flush/sync failure latched the volume THIS session (WP22c). The
 * FUSE read path refuses on it (loud beats maybe-phantom); a volume that
 * merely opened dirty stays readable for inspection. */
int  vol_io_latched(invfs_volume *v);

/* WP-M21: inode-area compaction retired. The  inode area lives in
 * dynamic metadata extents (WP30), and dead-record reclaim happens via
 * the fold (vol_fold, vol_reclaim_schedule). Per-extent reclaim runs
 * inside invf-sweep via vol_fold_request; readers see no difference
 * from the old cut-and-replay shape, but no on-line cut has to keep an
 * absolute-position tombstone alive. The CMP0/CMPS descriptors + their
 * reserved block-0 slots are gone. */

/* WP22e --fast sweep mode: the per-file decision narrowed to "generic or
 * nothing" -- RAW segments are recompressed per-segment at the volume's
 * profile level (the generic floor); classification, container
 * decomposition, codec transcodes and batching never run. Returns
 * vol_sweep_file_inner's: 0 swept, 1 nothing to do, -1 hard error. */
int  vol_sweep_file_generic(invfs_volume *v, uint64_t inode_id);

/* ---- WP25: two-device volumes (DEVT descriptor, invarifs.h) ----
 * vol_ndev: 1 or 2 backing devices. vol_degraded: the volume is open
 * READ-ONLY with dev0 absent -- metadata comes from the dev1 mirror.
 *
 * Whether every live block is then readable depends on the DATA leg, which
 * is a separate axis and is NOT guaranteed by the mirror:
 *   - raw_mirror=0 (the actual default, see vol_tier.c) -> file contents live
 *     only in dev0's RAW zone, so a dev0-absent mount can resolve names and
 *     sizes but cannot read the bytes;
 *   - raw_mirror=1 -> every RAW segment also lands in dev1's shadow and reads
 *     fail over to it;
 *   - after a sweep -> the swept segments are canonical on dev1 and readable.
 * The earlier wording here ("canonical data lives on dev1 by the WP25
 * placement rules") read like a guarantee and was believed as one: measured
 * on the stand, the default volume has no data on dev1 at all. See
 * impl_docs/CONCEPTS.md sections 2 and 6. */
int  vol_ndev(const invfs_volume *v);
int  vol_degraded(const invfs_volume *v);
/* 1 = the metadata mirror devices disagree (a resync runs at the next
 * flush, newest state wins). */
int  vol_mirror_stale(const invfs_volume *v);
/* WP99: ask the DEVICES which of the two is behind, from the on-disk
 * signals only (DEVT sync_seq, and the block-0 RT30 root generation on
 * metadata store). `stale` receives the losing device (0/1) or -1 when the
 * devices agree or cannot be compared; `why` names the signal that fired
 * (or why there is nothing to compare). Returns 0 when the comparison
 * happened, -1 otherwise. The mount path and the reporting tools both use
 * it, so they can never disagree about whether the mirror is safe. */
int  vol_mirror_compare(invfs_volume *v, int *stale, const char **why);
/* tiering (dev0 acceleration copies): live copy count + their block total;
 * for tools/tests. first_cpba/first_dpba optionally take one sample. */
uint64_t vol_tier_count(invfs_volume *v, uint64_t *blocks_out,
                        uint64_t *first_cpba, uint64_t *first_dpba);
/* RAW mirror: live mirrored segment count + blocks. */
uint64_t vol_rawm_count(invfs_volume *v, uint64_t *blocks_out);
/* WP25 rule 9: the sweep's tier-migration pass. After the WP19 decay +
 * promotion: copy read-hot canonical (dev1) segments into the dev0 tier
 * arena (canonical never moves), and demote (free) the coldest dev0
 * copies while the arena free share is under 20%. No-op on single-device
 * and degraded volumes. 0 = ok (the pass prints its own counts),
 * <0 = error. */
int  vol_tier_migrate(invfs_volume *v);

/* WP-M21: extent shrink/merge run retired. The mapper is pre-allocated at
 * mkfs; fold (vol_fold) is the reclaim path. */

#endif /* VOL_INTERNALS_H */