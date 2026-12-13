/*
 * fntfs.h — FastNTFS bridge API
 *
 * A thin, FSKit-shaped C facade over libntfs-3g. All calls are serialized
 * internally; callers may invoke from any thread. Functions return 0 or a
 * positive byte count on success, and -errno on failure.
 *
 * Device I/O is delegated to caller-supplied callbacks so the volume can sit
 * on top of an FSBlockDeviceResource (or a plain file in tests). The bridge
 * handles sector alignment internally: callbacks only ever see sector-aligned
 * offsets and lengths.
 */

#ifndef FNTFS_H
#define FNTFS_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct fntfs_vol fntfs_vol;

/* I/O callbacks. `ctx` is an opaque handle passed straight back to the caller
   (never dereferenced by the bridge), so it may be NULL. Return bytes
   transferred, or -errno. */
typedef int64_t (*fntfs_pread_cb)(void *_Nullable ctx, void *_Nonnull buf,
                                  int64_t count, int64_t offset);
typedef int64_t (*fntfs_pwrite_cb)(void *_Nullable ctx, const void *_Nonnull buf,
                                   int64_t count, int64_t offset);
/* Synchronize the caller's backend. Return 0 or -errno; the caller must
   document whether this includes a hardware-cache flush. */
typedef int (*fntfs_flush_cb)(void *_Nullable ctx);

enum {
    FNTFS_TYPE_UNKNOWN = 0,
    FNTFS_TYPE_FILE    = 1,
    FNTFS_TYPE_DIR     = 2,
    FNTFS_TYPE_SYMLINK = 3,
    FNTFS_TYPE_REPARSE = 4, /* opaque unsupported reparse point */
};

/* Windows file attribute bits we surface (subset of FILE_ATTR_*). */
#define FNTFS_WINATTR_READONLY 0x0001u
#define FNTFS_WINATTR_HIDDEN   0x0002u
#define FNTFS_WINATTR_SYSTEM   0x0004u

typedef struct {
    uint64_t inum;
    int32_t  type;          /* FNTFS_TYPE_* */
    uint32_t nlink;
    uint64_t size;
    uint64_t alloc_size;
    uint32_t win_attrs;
    uint32_t reparse_tag;
    int64_t  crtime_sec; int32_t crtime_nsec;   /* birth   */
    int64_t  mtime_sec;  int32_t mtime_nsec;    /* data    */
    int64_t  ctime_sec;  int32_t ctime_nsec;    /* meta    */
    int64_t  atime_sec;  int32_t atime_nsec;    /* access  */
} fntfs_attrs;

/* Bit mask for fntfs_settimes. */
#define FNTFS_SET_CRTIME (1u << 0)
#define FNTFS_SET_MTIME  (1u << 1)
#define FNTFS_SET_ATIME  (1u << 2)

typedef struct {
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint32_t cluster_size;
    uint64_t total_files;
} fntfs_statfs_t;

/* Probe result codes. */
enum {
    FNTFS_PROBE_USABLE      = 0,  /* recognized, mountable            */
    FNTFS_PROBE_RECOGNIZED  = 1,  /* NTFS, but not safely mountable   */
    FNTFS_PROBE_UNRECOGNIZED = 2, /* not NTFS                         */
};

/* Volume-state flags reported by fntfs_check_state. */
#define FNTFS_VSTATE_DIRTY      (1u << 0)  /* dirty bit set in $Volume        */
#define FNTFS_VSTATE_HIBERNATED (1u << 1)  /* valid hibernation image present */
#define FNTFS_VSTATE_LOG_DIRTY  (1u << 2)  /* $LogFile has pending state      */
#define FNTFS_VSTATE_UNKNOWN    (1u << 3)  /* a safety check could not finish */
/* fntfs_mount_state only: macOS asked for a read-only mount. Disk Arbitration
   does this after the pre-mount check (startCheck) fails, so the bits above
   are still inspected and reported to explain why. */
#define FNTFS_VSTATE_RO_REQUESTED (1u << 4)
/* Never discard a dirty flag. A dirty flag combined with any other state
   also forbids resetting the journal or deleting the hibernation image. */
#define FNTFS_VSTATE_DISCARDABLE (FNTFS_VSTATE_HIBERNATED | FNTFS_VSTATE_LOG_DIRTY)

/*
 * Inspect an unmounted volume's consistency state without modifying anything
 * (read-only mount). Returns 0 with *state_out filled (0 == clean), or -errno
 * if the device cannot be read as NTFS at all.
 */
int fntfs_check_state(void *_Nullable ctx, fntfs_pread_cb _Nonnull pread_cb,
                      uint64_t dev_size, uint32_t sector_size,
                      uint32_t *_Nonnull state_out);

/*
 * Probe a device. Attempts a read-only mount to fetch the volume label and
 * serial; falls back to a boot-sector check. name_out must hold >= 256 bytes.
 */
int fntfs_probe(void *_Nullable ctx, fntfs_pread_cb _Nonnull pread_cb,
                uint64_t dev_size, uint32_t sector_size,
                char *_Nonnull name_out, uint64_t *_Nonnull serial_out);

/*
 * Initial open. A requested writable mount falls back to read-only if the dirty bit,
 * hibernation image or journal is unsafe/unknown. Never resets the journal or
 * removes hiberfil.sys. Query the effective mode with fntfs_is_readonly.
 * On success returns a volume handle and fills name/serial.
 * On failure returns NULL and sets *err_out to a positive errno.
 */
fntfs_vol *_Nullable fntfs_mount(void *_Nullable ctx,
                                 fntfs_pread_cb _Nonnull pread_cb,
                                 fntfs_pwrite_cb _Nullable pwrite_cb,
                                 fntfs_flush_cb _Nullable flush_cb,
                                 uint64_t dev_size, uint32_t sector_size,
                                 bool readonly,
                                 char *_Nullable name_out,
                                 uint64_t *_Nullable serial_out,
                                 int *_Nonnull err_out);

/* After FSKit has supplied its mount options, reopen a dirty volume for
   writing only if a new read-only check still finds exactly the dirty bit.
   Retain the bit on disk and in the reported state. Never discard anything. */
fntfs_vol *_Nullable fntfs_mount_dirty(void *_Nullable ctx,
                                      fntfs_pread_cb _Nonnull pread_cb,
                                      fntfs_pwrite_cb _Nonnull pwrite_cb,
                                      fntfs_flush_cb _Nonnull flush_cb,
                                      uint64_t dev_size, uint32_t sector_size,
                                      int *_Nonnull err_out);

/*
 * A writable mount that discards the Windows state bits in `discard` (masked
 * to FNTFS_VSTATE_DISCARDABLE). Only when `discard` covers every unsafe bit:
 * hiberfil.sys is deleted and $LogFile is reset (not
 * replayed), then the volume is re-inspected and mounted read-write if clean.
 * Otherwise it behaves exactly like fntfs_mount and changes nothing.
 * A failed pass keeps the volume read-only (FNTFS_VSTATE_UNKNOWN is added)
 * even if it then reads clean. *discarded_out receives the bits that are gone
 * after the pass, also on failure or a NULL return (0 if none).
 */
fntfs_vol *_Nullable fntfs_mount_discarding(void *_Nullable ctx,
                                            fntfs_pread_cb _Nonnull pread_cb,
                                            fntfs_pwrite_cb _Nonnull pwrite_cb,
                                            fntfs_flush_cb _Nonnull flush_cb,
                                            uint64_t dev_size,
                                            uint32_t sector_size,
                                            uint32_t discard,
                                            uint32_t *_Nonnull discarded_out,
                                            char *_Nullable name_out,
                                            uint64_t *_Nullable serial_out,
                                            int *_Nonnull err_out);

bool fntfs_is_readonly(fntfs_vol *_Nonnull v);
/* First device/writeback failure, positive errno; 0 until a failure occurs.
   The handle rejects new mutations until unmount, even if the device recovers. */
int fntfs_io_error(fntfs_vol *_Nonnull v);
/* FNTFS_VSTATE_* found at mount time. A requested read-only mount sets
   FNTFS_VSTATE_RO_REQUESTED plus whatever the read-only inspection found. */
uint32_t fntfs_mount_state(fntfs_vol *_Nonnull v);

/* Flush everything and release the volume. Returns 0 or -errno. */
int fntfs_unmount(fntfs_vol *_Nonnull v);

/* Flush all dirty state (inodes, MFT, device). */
int fntfs_sync(fntfs_vol *_Nonnull v);

int fntfs_statfs(fntfs_vol *_Nonnull v, fntfs_statfs_t *_Nonnull out);

/* Root directory inode number (FILE_root == 5). */
uint64_t fntfs_root_inum(void);

int fntfs_getattr(fntfs_vol *_Nonnull v, uint64_t inum,
                  fntfs_attrs *_Nonnull out);

/* Look up `name` (UTF-8) inside directory `dir`. */
int fntfs_lookup(fntfs_vol *_Nonnull v, uint64_t dir,
                 const char *_Nonnull name, fntfs_attrs *_Nonnull out);

/*
 * Directory enumeration. The callback receives each entry; return false to
 * stop early (e.g. reply buffer full). `next_cookie` resumes enumeration
 * *after* the delivered entry when passed as `cookie` to the next call.
 * Entries "." and ".." are delivered first. DOS-only 8.3 aliases and NTFS
 * metadata files are filtered out.
 */
typedef bool (*fntfs_dirent_cb)(void *_Nullable cbctx,
                                const char *_Nonnull name, int32_t type,
                                uint64_t inum, int64_t next_cookie);
int fntfs_readdir(fntfs_vol *_Nonnull v, uint64_t dir, int64_t cookie,
                  void *_Nullable cbctx, fntfs_dirent_cb _Nonnull cb);

/* Returns bytes read (0 at/past EOF) or -errno. */
int64_t fntfs_read(fntfs_vol *_Nonnull v, uint64_t inum,
                   void *_Nonnull buf, int64_t len, int64_t off);

/* Returns bytes written or -errno. Extends the file as needed. */
int64_t fntfs_write(fntfs_vol *_Nonnull v, uint64_t inum,
                    const void *_Nonnull buf, int64_t len, int64_t off);

int fntfs_create(fntfs_vol *_Nonnull v, uint64_t dir,
                 const char *_Nonnull name, bool is_dir,
                 fntfs_attrs *_Nonnull out);

/* POSIX symlinks are stored as WSL reparse points. Native Windows symlinks,
   same-volume junctions and legacy Interix links are readable too. */
int fntfs_symlink(fntfs_vol *_Nonnull v, uint64_t dir,
                  const char *_Nonnull name, const char *_Nonnull target,
                  fntfs_attrs *_Nonnull out);
/* Two-pass buffer APIs: NULL/0 queries length; insufficient space -> -ERANGE. */
int64_t fntfs_readlink(fntfs_vol *_Nonnull v, uint64_t inum,
                       void *_Nullable buffer, size_t size);
int64_t fntfs_get_reparse(fntfs_vol *_Nonnull v, uint64_t inum,
                          void *_Nullable buffer, size_t size);

#define FNTFS_MAX_XATTR_SIZE (16u << 20)
enum { FNTFS_XATTR_SET = 0, FNTFS_XATTR_CREATE = 1,
       FNTFS_XATTR_REPLACE = 2, FNTFS_XATTR_DELETE = 3 };
/* macOS xattrs map literally to named NTFS $DATA streams. Listing returns
   NUL-terminated UTF-8 names; streams outside macOS limits stay untouched. */
int64_t fntfs_getxattr(fntfs_vol *_Nonnull v, uint64_t inum,
                       const char *_Nonnull name, void *_Nullable buffer, size_t size);
int64_t fntfs_listxattr(fntfs_vol *_Nonnull v, uint64_t inum,
                        void *_Nullable buffer, size_t size);
int fntfs_setxattr(fntfs_vol *_Nonnull v, uint64_t inum,
                    const char *_Nonnull name, const void *_Nullable value,
                    size_t size, int policy);

int fntfs_remove(fntfs_vol *_Nonnull v, uint64_t dir,
                 const char *_Nonnull name, uint64_t inum);

/*
 * Unlink dir/name for a file that is still open, honouring POSIX open-unlink
 * semantics. If this is the inode's only real name (DOS 8.3 aliases don't
 * count), the inode is kept alive under a hidden "ghost" name in the root
 * directory and ghost_out (>= 64 bytes) receives that name; the caller
 * finalizes the delete later with fntfs_remove(v, fntfs_root_inum(), ghost,
 * inum) once the last handle closes. If other names remain, this is a plain
 * remove and ghost_out is set to "". The link-count decision happens inside
 * the volume lock, so concurrent unlinks of sibling hard links cannot both
 * conclude "others remain". Ghost entries are hidden from fntfs_readdir and
 * swept on the next read-write mount, so nothing leaks even if the process
 * dies before finalizing.
 */
int fntfs_unlink_keep(fntfs_vol *_Nonnull v, uint64_t dir,
                      const char *_Nonnull name, uint64_t inum,
                      char *_Nonnull ghost_out);

/* Hard link `inum` into `dir` as `name`. */
int fntfs_link(fntfs_vol *_Nonnull v, uint64_t inum, uint64_t dir,
               const char *_Nonnull name);

/*
 * Rename/move `inum` from src_dir/src_name to dst_dir/dst_name. Works for files
 * and directories. If `over_inum` is non-zero the destination name already
 * exists and holds that inode; it is replaced atomically-safely (the old target
 * is kept under a temporary name until the move fully succeeds, so a mid-way
 * failure never loses the destination file). Pass over_inum == 0 when the
 * destination does not exist.
 */
int fntfs_rename(fntfs_vol *_Nonnull v, uint64_t inum,
                 uint64_t src_dir, const char *_Nonnull src_name,
                 uint64_t dst_dir, const char *_Nonnull dst_name,
                 uint64_t over_inum);

/*
 * Like fntfs_rename, but when `over_ghost_out` (>= 64 bytes) is non-NULL and
 * the replaced inode's last real name is the destination name, the inode is
 * NOT deleted: it survives under a hidden del-ghost in the root directory
 * whose name is returned in over_ghost_out (same finalize contract as
 * fntfs_unlink_keep). Use when the destination item is still open somewhere.
 * over_ghost_out is set to "" when nothing was kept (no overwrite, or other
 * names keep the inode alive anyway).
 */
int fntfs_rename2(fntfs_vol *_Nonnull v, uint64_t inum,
                  uint64_t src_dir, const char *_Nonnull src_name,
                  uint64_t dst_dir, const char *_Nonnull dst_name,
                  uint64_t over_inum, char *_Nullable over_ghost_out);

int fntfs_truncate(fntfs_vol *_Nonnull v, uint64_t inum, uint64_t size);

int fntfs_settimes(fntfs_vol *_Nonnull v, uint64_t inum,
                   const fntfs_attrs *_Nonnull times, uint32_t mask);

/* Set/clear FNTFS_WINATTR_* bits. */
int fntfs_setwinattrs(fntfs_vol *_Nonnull v, uint64_t inum, uint32_t win_attrs);

/* Drop a cached open file handle, if any (call from reclaim). Returns 0, or
   -errno if flushing the handle's dirty state to disk failed. */
int fntfs_forget(fntfs_vol *_Nonnull v, uint64_t inum);

/* Volume label (UTF-8, may be empty). Buffer >= 256 bytes. */
void fntfs_volname(fntfs_vol *_Nonnull v, char *_Nonnull out);

#ifdef __cplusplus
}
#endif

#endif /* FNTFS_H */
