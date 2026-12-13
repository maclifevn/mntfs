/*
 * fntfs.c — FastNTFS bridge implementation over libntfs-3g.
 *
 * Threading model: one big lock per volume. libntfs-3g is not thread-safe;
 * every public entry point takes the volume mutex. Device callbacks are only
 * invoked with the mutex held.
 *
 * Inode instance discipline: at most one open ntfs_inode exists per MFT
 * record at any time. Regular-file inodes used for I/O live in a small cache
 * (with their $DATA attribute kept open); every other operation opens and
 * closes inodes within the call. Before any namespace operation (remove,
 * rename, truncate-via-fresh-handle) the cache entry is evicted.
 */

#include "fntfs.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/disk.h>
#include <sys/stat.h>
#include <unistd.h>
#include <CoreFoundation/CoreFoundation.h>

#include "types.h"
#include "device.h"
#include "volume.h"
#include "inode.h"
#include "dir.h"
#include "attrib.h"
#include "unistr.h"
#include "ntfstime.h"
#include "layout.h"
#include "logfile.h"
#include "reparse.h"

/*
 * Ghost names: temporary directory entries the bridge creates for two jobs —
 * parking the target of an overwrite-rename until the move succeeds
 * (".mntfs-mv-…"), and keeping deleted-but-still-open files alive
 * (".mntfs-del-…"). Both prefixes are a reserved namespace: creating, linking
 * or renaming user files to them is refused with EINVAL, and only names that
 * match the exact generated format (with the entry's own MFT number embedded)
 * are ever treated as ghosts. "del" ghosts are invisible to fntfs_readdir and
 * are deleted by the sweep at the next read-write mount (their file was
 * already unlinked; a crash counts as the last close). "mv" ghosts hold live
 * data, so the sweep never destroys them: a redundant leaked link is removed,
 * but a ghost that is a file's LAST name (crash mid-rename) is recovered
 * under a visible "mntfs-recovered-…" name instead.
 */
#define GHOST_MV_PREFIX   ".mntfs-mv-"
#define GHOST_DEL_PREFIX  ".mntfs-del-"
#define GHOST_RECOVER_PREFIX "mntfs-recovered-"

/* ---------------------------------------------------------------- device */

/* libntfs-3g repeatedly reads the allocation bitmap and MFT during a copy.
   Each direct FSKit access has device/IPC latency. Cache only small reads;
   large file I/O bypasses this cache. Writes remain synchronous, invalidate
   every overlapping entry BEFORE I/O, and seed the cache only on full success.
   There is no dirty data here to lose on an eviction or a failed write. */
enum { SMALL_IO_SIZE = 16 << 10, SMALL_IO_SLOTS = 16 };
typedef struct {
    int64_t offset, length;             /* length == 0: empty */
    uint64_t stamp;
    char data[SMALL_IO_SIZE];
} small_io_entry;

typedef struct {
    uint64_t clock;
    small_io_entry entries[SMALL_IO_SLOTS];
} small_io_cache;

typedef struct {
    void           *swift_ctx;
    fntfs_pread_cb  pread_cb;
    fntfs_pwrite_cb pwrite_cb;
    fntfs_flush_cb  flush_cb;
    int64_t         size;      /* device size, bytes  */
    uint32_t        sector;    /* alignment unit      */
    int64_t         pos;       /* for seek/read/write */
    bool            readonly;
    bool            read_failed; /* even a recovered read can invalidate inspection */
    int             terminal_error; /* first failed device/writeback errno */
    small_io_cache *read_cache; /* optional, protected by the volume lock */
} fntfs_dev_ctx;

static bool device_readonly(const fntfs_dev_ctx *c)
{
    return c->readonly || c->terminal_error;
}

/* Once writeback becomes uncertain, never resume writes on this handle.
   This also gates libntfs-3g's internal rollback/close writes. Keep the first
   failure distinct from a requested RO mount so sync cannot report success. */
static void device_fail(fntfs_dev_ctx *c, int error)
{
    if (c->readonly || c->terminal_error) return;
    c->terminal_error = error > 0 ? error : EIO;
    if (c->read_cache) memset(c->read_cache, 0, sizeof(*c->read_cache));
}

static void small_io_store(small_io_cache *cache, const void *buf,
                            int64_t count, int64_t offset)
{
    if (!cache || count <= 0 || count > SMALL_IO_SIZE) return;
    int victim = 0;
    for (int i = 0; i < SMALL_IO_SLOTS; i++) {
        small_io_entry *e = &cache->entries[i];
        if (!e->length || (e->offset == offset && e->length == count)) {
            victim = i;
            break;
        }
        if (e->stamp < cache->entries[victim].stamp) victim = i;
    }
    small_io_entry *e = &cache->entries[victim];
    memcpy(e->data, buf, (size_t)count);
    e->offset = offset;
    e->length = count;
    e->stamp = ++cache->clock;
}

static int64_t device_read(fntfs_dev_ctx *c, void *buf, int64_t count,
                            int64_t offset)
{
    if (!c->terminal_error && c->read_cache && count <= SMALL_IO_SIZE) {
        for (int i = 0; i < SMALL_IO_SLOTS; i++) {
            small_io_entry *e = &c->read_cache->entries[i];
            if (e->length == count && e->offset == offset) {
                memcpy(buf, e->data, (size_t)count);
                e->stamp = ++c->read_cache->clock;
                return count;
            }
        }
    }
    int64_t r = c->pread_cb(c->swift_ctx, buf, count, offset);
    if (r != count) c->read_failed = true;
    if (r > count) r = -EIO;
    if (r == -EIO || r == -ENXIO || r == -ENODEV || (r >= 0 && r != count))
        device_fail(c, r < 0 ? (int)-r : EIO);
    if (r == count && !c->terminal_error) small_io_store(c->read_cache, buf, count, offset);
    return r;
}

static int64_t device_write(fntfs_dev_ctx *c, const void *buf, int64_t count,
                             int64_t offset)
{
    if (c->terminal_error) return -c->terminal_error;
    if (c->readonly || !c->pwrite_cb) return -EROFS;
    if (c->read_cache) {
        for (int i = 0; i < SMALL_IO_SLOTS; i++) {
            small_io_entry *e = &c->read_cache->entries[i];
            if (e->length && offset < e->offset + e->length &&
                e->offset < offset + count)
                e->length = 0;
        }
    }
    int64_t w = c->pwrite_cb(c->swift_ctx, buf, count, offset);
    if (w > count) w = -EIO;
    if (w != count) device_fail(c, w < 0 && w >= -INT_MAX ? (int)-w : EIO);
    if (w == count && !c->terminal_error) small_io_store(c->read_cache, buf, count, offset);
    return w;
}

/* Cap on any single bounce allocation used for unaligned I/O. A multiple of
   both common sector sizes (512, 4096); large unaligned requests are processed
   in chunks of this size instead of one giant malloc. */
enum { BOUNCE_CHUNK = 1 << 20 };   /* 1 MiB */

static bool valid_geometry(uint64_t size, uint32_t sector)
{
    return sector >= 512 && sector <= BOUNCE_CHUNK &&
        (sector & (sector - 1)) == 0 && size >= sector &&
        size <= INT64_MAX && size % sector == 0;
}

static int64_t dev_pread_aligned(fntfs_dev_ctx *c, void *buf, int64_t count,
                                 int64_t offset)
{
    if (offset < 0 || count < 0) return -EINVAL;
    if (offset >= c->size) return 0;
    if (count > c->size - offset) count = c->size - offset;   /* overflow-safe */
    if (count == 0) return 0;

    const uint32_t ss = c->sector;
    if ((offset % ss) == 0 && (count % ss) == 0)
        return device_read(c, buf, count, offset);

    /* Unaligned: bounce through a size-capped aligned buffer, chunk by chunk.
       The aligned span covers only the remaining request (rounded to sectors),
       so a tiny unaligned read costs one sector of I/O, not a whole chunk. */
    char *tmp = malloc(BOUNCE_CHUNK);
    if (!tmp) return -ENOMEM;
    int64_t done = 0;
    while (done < count) {
        int64_t o = offset + done;
        int64_t astart = (o / ss) * ss;                 /* align down */
        int64_t alen = ((o - astart) + (count - done) + ss - 1) / ss * ss;
        if (alen > BOUNCE_CHUNK) alen = BOUNCE_CHUNK;    /* ss divides 1 MiB */
        if (astart + alen > c->size) alen = c->size - astart;
        int64_t r = device_read(c, tmp, alen, astart);
        if (r < 0) { free(tmp); return done ? done : r; }
        int64_t skip = o - astart;                       /* 0 .. ss-1 */
        int64_t avail = r - skip;
        if (avail <= 0) break;                            /* short read / EOF */
        int64_t chunk = count - done;
        if (chunk > avail) chunk = avail;
        memcpy((char *)buf + done, tmp + skip, (size_t)chunk);
        done += chunk;
        if (r < alen) break;                              /* EOF inside span */
    }
    free(tmp);
    return done;
}

static int64_t dev_pwrite_aligned(fntfs_dev_ctx *c, const void *buf,
                                  int64_t count, int64_t offset)
{
    if (device_readonly(c) || !c->pwrite_cb) return -EROFS;
    if (offset < 0 || count < 0) return -EINVAL;
    if (offset >= c->size || count > c->size - offset) return -EIO;  /* overflow-safe */
    if (count == 0) return 0;

    const uint32_t ss = c->sector;
    if ((offset % ss) == 0 && (count % ss) == 0)
        return device_write(c, buf, count, offset);

    /* Keep small metadata updates in one device write. Splitting a bitmap
       update into head/body/tail increases IPC and invalidates the whole
       cached bitmap read. Its exact aligned span can be read from our cache. */
    if (count <= SMALL_IO_SIZE) {
        int64_t astart = offset / ss * ss;
        int64_t skip = offset - astart;
        int64_t alen = (skip + count + ss - 1) / ss * ss;
        if (alen <= SMALL_IO_SIZE) {
            char *tmp = malloc((size_t)alen);
            if (!tmp) return -ENOMEM;
            int64_t r = device_read(c, tmp, alen, astart);
            if (r < alen) { free(tmp); return r < 0 ? r : -EIO; }
            memcpy(tmp + skip, buf, (size_t)count);
            int64_t w = device_write(c, tmp, alen, astart);
            free(tmp);
            return w == alen ? count : (w < 0 ? w : -EIO);
        }
    }

    /* Only partial edge sectors require read-modify-write. Send complete
       sectors directly: reading the entire span first doubles device traffic
       for a large write with an odd offset or length. */
    char *tmp = malloc(ss);
    if (!tmp) return -ENOMEM;
    int64_t done = 0;
    while (done < count) {
        int64_t o = offset + done;
        int64_t skip = o % ss;
        int64_t chunk = count - done;
        if (!skip && chunk >= ss) {
            chunk = chunk / ss * ss;
            if (chunk > BOUNCE_CHUNK) chunk = BOUNCE_CHUNK;
            int64_t w = device_write(c, (const char *)buf + done, chunk, o);
            if (w <= 0) { free(tmp); return done ? done : (w < 0 ? w : -EIO); }
            done += w;
            if (w < chunk) { free(tmp); return done; }
            continue;
        }
        int64_t astart = o - skip;
        if (chunk > ss - skip) chunk = ss - skip;
        int64_t r = device_read(c, tmp, ss, astart);
        if (r < ss) { free(tmp); return done ? done : (r < 0 ? r : -EIO); }
        memcpy(tmp + skip, (const char *)buf + done, (size_t)chunk);
        int64_t w = device_write(c, tmp, ss, astart);
        if (w < ss) { free(tmp); return done ? done : (w < 0 ? w : -EIO); }
        done += chunk;
    }
    free(tmp);
    return done;
}

/* errno-style adapters for ntfs_device_operations */

static int fdev_open(struct ntfs_device *dev, int flags)
{
    fntfs_dev_ctx *c = dev->d_private;
    if (((flags & O_ACCMODE) != O_RDONLY) && c->readonly) {
        errno = EROFS;
        return -1;
    }
    if ((flags & O_ACCMODE) == O_RDONLY)
        NDevSetReadOnly(dev);
    NDevSetBlock(dev);
    NDevSetOpen(dev);
    return 0;
}

static int fdev_close(struct ntfs_device *dev)
{
    NDevClearOpen(dev);
    return 0;
}

static s64 fdev_seek(struct ntfs_device *dev, s64 offset, int whence)
{
    fntfs_dev_ctx *c = dev->d_private;
    s64 npos;
    switch (whence) {
    case SEEK_SET: npos = offset; break;
    case SEEK_CUR: npos = c->pos + offset; break;
    case SEEK_END: npos = c->size + offset; break;
    default: errno = EINVAL; return -1;
    }
    if (npos < 0) { errno = EINVAL; return -1; }
    c->pos = npos;
    return npos;
}

static s64 fdev_pread(struct ntfs_device *dev, void *buf, s64 count, s64 offset)
{
    int64_t r = dev_pread_aligned(dev->d_private, buf, count, offset);
    if (r < 0) { errno = (int)-r; return -1; }
    return r;
}

static s64 fdev_pwrite(struct ntfs_device *dev, const void *buf, s64 count,
                       s64 offset)
{
    if (NDevReadOnly(dev)) { errno = EROFS; return -1; }
    int64_t r = dev_pwrite_aligned(dev->d_private, buf, count, offset);
    if (r < 0) { errno = (int)-r; return -1; }
    NDevSetDirty(dev);
    return r;
}

static s64 fdev_read(struct ntfs_device *dev, void *buf, s64 count)
{
    fntfs_dev_ctx *c = dev->d_private;
    s64 r = fdev_pread(dev, buf, count, c->pos);
    if (r > 0) c->pos += r;
    return r;
}

static s64 fdev_write(struct ntfs_device *dev, const void *buf, s64 count)
{
    fntfs_dev_ctx *c = dev->d_private;
    s64 r = fdev_pwrite(dev, buf, count, c->pos);
    if (r > 0) c->pos += r;
    return r;
}

static int fdev_sync(struct ntfs_device *dev)
{
    fntfs_dev_ctx *c = dev->d_private;
    if (c->terminal_error) { errno = c->terminal_error; return -1; }
    if (c->readonly) return 0;
    if (!c->flush_cb) { device_fail(c, ENOTSUP); errno = ENOTSUP; return -1; }
    int r = c->flush_cb(c->swift_ctx);
    if (r) {
        device_fail(c, r < 0 && r != INT_MIN ? -r : EIO);
        errno = c->terminal_error;
        return -1;
    }
    NDevClearDirty(dev);
    return 0;
}

static int fdev_stat(struct ntfs_device *dev, struct stat *buf)
{
    fntfs_dev_ctx *c = dev->d_private;
    memset(buf, 0, sizeof(*buf));
    buf->st_mode = S_IFBLK;
    buf->st_size = c->size;
    return 0;
}

static int fdev_ioctl(struct ntfs_device *dev, unsigned long request, void *argp)
{
    fntfs_dev_ctx *c = dev->d_private;
    switch (request) {
    case DKIOCGETBLOCKSIZE:
        *(uint32_t *)argp = c->sector;
        return 0;
    case DKIOCGETBLOCKCOUNT:
        *(uint64_t *)argp = (uint64_t)c->size / c->sector;
        return 0;
    default:
        errno = ENOTTY;
        return -1;
    }
}

static struct ntfs_device_operations fntfs_dops = {
    .open   = fdev_open,
    .close  = fdev_close,
    .seek   = fdev_seek,
    .read   = fdev_read,
    .write  = fdev_write,
    .pread  = fdev_pread,
    .pwrite = fdev_pwrite,
    .sync   = fdev_sync,
    .stat   = fdev_stat,
    .ioctl  = fdev_ioctl,
};

/* ---------------------------------------------------------------- volume */

#define FCACHE_SIZE 8

typedef struct {
    uint64_t    inum;   /* 0 == empty slot */
    ntfs_inode *ni;
    ntfs_attr  *na;     /* unnamed $DATA */
    uint64_t    stamp;  /* LRU clock */
} fcache_ent;

struct fntfs_vol {
    ntfs_volume       *vol;
    struct ntfs_device *dev;
    fntfs_dev_ctx      devctx;
    pthread_mutex_t    lock;
    fcache_ent         cache[FCACHE_SIZE];
    uint64_t           clock;
    uint32_t           mount_state;
};

#define LOCK(v)   pthread_mutex_lock(&(v)->lock)
#define UNLOCK(v) pthread_mutex_unlock(&(v)->lock)

/* Forward declarations (used by the mount-time ghost sweep). */
static int do_link(fntfs_vol *v, uint64_t inum, uint64_t dir,
                   const char *name);
static int count_real_names(fntfs_vol *v, uint64_t inum);

/* Is `name` inside the reserved ghost namespace? User files must never be
   created there — the readdir filter and mount sweep would eat them. */
static bool is_reserved_name(const char *name)
{
    return !strncmp(name, GHOST_MV_PREFIX, strlen(GHOST_MV_PREFIX)) ||
           !strncmp(name, GHOST_DEL_PREFIX, strlen(GHOST_DEL_PREFIX));
}

/*
 * Does `name` match the exact generated ghost format for `prefix`
 * ("<prefix><seq-hex>-<inum-hex>") with the embedded inode number equal to
 * `inum`? Only such names are treated as ghosts by the readdir filter and
 * the sweep, so a foreign file that merely starts with the prefix (created
 * on Windows/Linux, or predating the EINVAL guard) is left strictly alone.
 */
static bool ghost_name_matches(const char *name, const char *prefix,
                               uint64_t inum)
{
    size_t plen = strlen(prefix);
    if (strncmp(name, prefix, plen))
        return false;
    unsigned long seq;
    unsigned long long ino;
    char extra;
    if (sscanf(name + plen, "%8lx-%llx%c", &seq, &ino, &extra) != 2)
        return false;
    return ino == (unsigned long long)inum;
}

uint64_t fntfs_root_inum(void) { return FILE_root; }

/* --- open-file cache ---------------------------------------------------- */

/* Returns 0, or -errno if the entry's dirty state failed to reach the disk.
   The slot is emptied either way (the handles are gone), but the caller must
   surface the error instead of silently losing data. */
static int fcache_drop_ent(fntfs_vol *v, fcache_ent *e)
{
    if (!e->inum) return 0;
    int err = 0;
    if (e->ni && ntfs_inode_sync(e->ni))
        err = -(errno ? errno : EIO);
    if (e->na) ntfs_attr_close(e->na);
    if (e->ni && ntfs_inode_close(e->ni) && !err)
        err = -(errno ? errno : EIO);
    e->inum = 0; e->ni = NULL; e->na = NULL;
    if (err) device_fail(&v->devctx, -err);
    return err;
}

static int fcache_drop(fntfs_vol *v, uint64_t inum)
{
    int err = 0;
    for (int i = 0; i < FCACHE_SIZE; i++)
        if (v->cache[i].inum == inum) {
            int r = fcache_drop_ent(v, &v->cache[i]);
            if (r && !err) err = r;
        }
    return err;
}

static int fcache_drop_all(fntfs_vol *v)
{
    int err = 0;
    for (int i = 0; i < FCACHE_SIZE; i++) {
        int r = fcache_drop_ent(v, &v->cache[i]);
        if (r && !err) err = r;
    }
    return err;
}

/* Get an open (ni, na) pair for a regular file, from cache or fresh. */
static int fcache_get(fntfs_vol *v, uint64_t inum, ntfs_inode **nip,
                      ntfs_attr **nap)
{
    for (int i = 0; i < FCACHE_SIZE; i++) {
        if (v->cache[i].inum == inum) {
            v->cache[i].stamp = ++v->clock;
            *nip = v->cache[i].ni;
            *nap = v->cache[i].na;
            return 0;
        }
    }
    ntfs_inode *ni = ntfs_inode_open(v->vol, MK_MREF(inum, 0));
    if (!ni) return -errno;
    if (ni->flags & FILE_ATTR_REPARSE_POINT) {
        ntfs_inode_close(ni);
        return -ENOTSUP;
    }
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) {
        int e = errno;
        ntfs_inode_close(ni);
        return -e;
    }
    /* Evict LRU. If the victim's dirty state can't be flushed, fail this
       operation rather than silently dropping the victim's data. */
    int victim = 0;
    for (int i = 1; i < FCACHE_SIZE; i++) {
        if (!v->cache[i].inum) { victim = i; break; }
        if (v->cache[i].stamp < v->cache[victim].stamp) victim = i;
    }
    int derr = fcache_drop_ent(v, &v->cache[victim]);
    if (derr) {
        ntfs_attr_close(na);
        ntfs_inode_close(ni);
        return derr;
    }
    v->cache[victim] = (fcache_ent){ inum, ni, na, ++v->clock };
    *nip = ni;
    *nap = na;
    return 0;
}

/*
 * Open an inode for a metadata operation. If the file is in the I/O cache,
 * reuse that instance (never two ntfs_inode for one MFT record); the caller
 * must then NOT close it. Sets *cached accordingly.
 */
static ntfs_inode *inode_get(fntfs_vol *v, uint64_t inum, bool *cached)
{
    for (int i = 0; i < FCACHE_SIZE; i++) {
        if (v->cache[i].inum == inum) {
            *cached = true;
            return v->cache[i].ni;
        }
    }
    *cached = false;
    return ntfs_inode_open(v->vol, MK_MREF(inum, 0));
}

static int inode_put(ntfs_inode *ni, bool cached)
{
    if (!cached && ni && ntfs_inode_close(ni))
        return -(errno ? errno : EIO);
    return 0;
}

/* --- attrs --------------------------------------------------------------- */

static void set_ts(int64_t *sec, int32_t *nsec, ntfs_time t)
{
    struct timespec ts = ntfs2timespec(t);
    *sec = ts.tv_sec;
    *nsec = (int32_t)ts.tv_nsec;
}

static char *symlink_target(ntfs_inode *ni);

static void fill_attrs(ntfs_inode *ni, fntfs_attrs *out)
{
    memset(out, 0, sizeof(*out));
    out->inum = ni->mft_no;
    bool isdir = (ni->mrec->flags & MFT_RECORD_IS_DIRECTORY) != 0;
    out->type = isdir ? FNTFS_TYPE_DIR : FNTFS_TYPE_FILE;
    if (ni->flags & FILE_ATTR_REPARSE_POINT) {
        out->type = ntfs_possible_symlink(ni) ? FNTFS_TYPE_SYMLINK : FNTFS_TYPE_REPARSE;
        REPARSE_POINT header;
        ntfs_attr *na = ntfs_attr_open(ni, AT_REPARSE_POINT, AT_UNNAMED, 0);
        if (na) {
            if (ntfs_attr_pread(na, 0, sizeof(header), &header) == sizeof(header))
                out->reparse_tag = le32_to_cpu(header.reparse_tag);
            ntfs_attr_close(na);
        }
    } else if (!isdir && (ni->flags & FILE_ATTR_SYSTEM) &&
               ntfs_interix_types(ni) == NTFS_DT_LNK) {
        out->type = FNTFS_TYPE_SYMLINK;
    }
    out->nlink = le16_to_cpu(ni->mrec->link_count);
    if (!isdir) {
        out->size = (uint64_t)ni->data_size;
        out->alloc_size = (uint64_t)ni->allocated_size;
    }
    if (out->type == FNTFS_TYPE_SYMLINK) {
        char *target = symlink_target(ni);
        if (target) { out->size = strlen(target); free(target); }
    }
    uint32_t fl = le32_to_cpu(ni->flags);
    if (fl & 0x0001) out->win_attrs |= FNTFS_WINATTR_READONLY;
    if (fl & 0x0002) out->win_attrs |= FNTFS_WINATTR_HIDDEN;
    if (fl & 0x0004) out->win_attrs |= FNTFS_WINATTR_SYSTEM;
    set_ts(&out->crtime_sec, &out->crtime_nsec, ni->creation_time);
    set_ts(&out->mtime_sec, &out->mtime_nsec, ni->last_data_change_time);
    set_ts(&out->ctime_sec, &out->ctime_nsec, ni->last_mft_change_time);
    set_ts(&out->atime_sec, &out->atime_nsec, ni->last_access_time);
}

/* --- probe / mount ------------------------------------------------------- */

static void ghost_name(char *out, size_t cap, const char *prefix,
                       uint64_t inum)
{
    static unsigned long seq;   /* under the volume lock in every caller */
    snprintf(out, cap, "%s%08lx-%llx", prefix, ++seq,
             (unsigned long long)inum);
}

/* Collect leftover ghost entries in the root directory. */
typedef struct {
    char     names[128][64];
    uint64_t inums[128];
    uint8_t  is_mv[128];
    int      n;
} sweep_list;

static int sweep_filldir(void *ctxp, const ntfschar *name, const int name_len,
                         const int name_type, const s64 pos,
                         const MFT_REF mref, const unsigned dt_type)
{
    sweep_list *sl = ctxp;
    (void)pos; (void)dt_type;
    if (name_type == FILE_NAME_DOS || sl->n >= 128)
        return 0;
    char *utf8 = NULL;
    if (ntfs_ucstombs(name, name_len, &utf8, 0) < 0)
        return 0;
    /* Strict match only: generated format with this entry's own MFT number.
       Anything else keeps its hands off foreign files. */
    uint64_t inum = MREF(mref);
    int is_del = ghost_name_matches(utf8, GHOST_DEL_PREFIX, inum);
    int is_mv  = !is_del && ghost_name_matches(utf8, GHOST_MV_PREFIX, inum);
    if (is_del || is_mv) {
        snprintf(sl->names[sl->n], sizeof(sl->names[0]), "%s", utf8);
        sl->inums[sl->n] = inum;
        sl->is_mv[sl->n] = (uint8_t)is_mv;
        sl->n++;
    }
    free(utf8);
    return 0;
}

/*
 * Clean up ghost entries a previous crashed/killed instance left behind.
 * del-ghosts are files that were already unlinked (the crash was the last
 * close): delete them. mv-ghosts hold LIVE data from an interrupted rename:
 * if the inode still has another real name the ghost is just a leaked extra
 * link and is removed; if the ghost is the inode's last name, deleting it
 * would destroy the user's file, so it is renamed to a visible
 * "mntfs-recovered-…" entry instead.
 */
static void sweep_ghosts(fntfs_vol *v)
{
    sweep_list sl = { .n = 0 };
    ntfs_inode *root = ntfs_inode_open(v->vol, FILE_root);
    if (!root)
        return;
    s64 pos = 0;
    ntfs_readdir(root, &pos, &sl, sweep_filldir);
    ntfs_inode_close(root);
    for (int i = 0; i < sl.n; i++) {
        if (!sl.is_mv[i]) {
            fntfs_remove(v, FILE_root, sl.names[i], sl.inums[i]);
            continue;
        }
        int names = count_real_names(v, sl.inums[i]);
        if (names > 1) {
            /* Redundant leaked link; the file survives under its real name. */
            fntfs_remove(v, FILE_root, sl.names[i], sl.inums[i]);
        } else if (names == 1) {
            char rec[80];
            snprintf(rec, sizeof rec, "%s%s", GHOST_RECOVER_PREFIX,
                     sl.names[i] + strlen(GHOST_MV_PREFIX));
            if (!do_link(v, sl.inums[i], FILE_root, rec)) {
                fntfs_remove(v, FILE_root, sl.names[i], sl.inums[i]);
                ntfs_log_error("MNtfs: recovered file stranded by an "
                               "interrupted rename as '%s'\n", rec);
            }
            /* If the link failed, leave the ghost: data stays reachable. */
        }
    }
    if (sl.n)
        ntfs_log_info("MNtfs: processed %d leftover ghost entr%s\n", sl.n,
                      sl.n == 1 ? "y" : "ies");
}

static bool boot_sector_is_ntfs(void *ctx, fntfs_pread_cb pread_cb,
                                uint32_t sector, uint64_t *serial_out)
{
    size_t blen = sector > 512 ? sector : 512;
    char *b = calloc(1, blen);
    if (!b) return false;
    fntfs_dev_ctx tmp = { .swift_ctx = ctx, .pread_cb = pread_cb,
                          .size = (int64_t)blen, .sector = sector };
    bool ok = false;
    if (dev_pread_aligned(&tmp, b, (int64_t)blen, 0) >= 512 &&
        memcmp(b + 3, "NTFS    ", 8) == 0) {
        memcpy(serial_out, b + 0x48, 8);
        ok = true;
    }
    free(b);
    return ok;
}

static fntfs_vol *mount_impl(void *ctx, fntfs_pread_cb pread_cb,
                             fntfs_pwrite_cb pwrite_cb, fntfs_flush_cb flush_cb,
                             uint64_t dev_size, uint32_t sector_size,
                             bool readonly, bool inspect_ro, uint32_t policy,
                             uint32_t *discarded_out, char *name_out,
                             uint64_t *serial_out, int *err_out);

int fntfs_probe(void *ctx, fntfs_pread_cb pread_cb, uint64_t dev_size,
                uint32_t sector_size, char *name_out, uint64_t *serial_out)
{
    name_out[0] = '\0';
    *serial_out = 0;
    if (!sector_size) sector_size = 512;
    if (!valid_geometry(dev_size, sector_size))
        return FNTFS_PROBE_UNRECOGNIZED;

    if (!boot_sector_is_ntfs(ctx, pread_cb, sector_size, serial_out))
        return FNTFS_PROBE_UNRECOGNIZED;

    /* Try a real read-only mount to fetch the label and validate state. */
    int err = 0;
    fntfs_vol *v = mount_impl(ctx, pread_cb, NULL, NULL, dev_size, sector_size,
                              true, false, 0, NULL, name_out, serial_out, &err);
    if (!v)
        return FNTFS_PROBE_RECOGNIZED;
    fntfs_unmount(v);
    return FNTFS_PROBE_USABLE;
}

/* Read-only inspection of a mounted volume's Windows safety state. */
static uint32_t inspect_state(ntfs_volume *vol)
{
    uint32_t state = (vol->flags & VOLUME_IS_DIRTY) ? FNTFS_VSTATE_DIRTY : 0;

    errno = 0;
    if (ntfs_volume_check_hiberfile(vol, 0)) {
        state |= errno == EPERM ? FNTFS_VSTATE_HIBERNATED : FNTFS_VSTATE_UNKNOWN;
    }

    ntfs_inode *ni = ntfs_inode_open(vol, FILE_LogFile);
    ntfs_attr *na = ni ? ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0) : NULL;
    if (na) {
        RESTART_PAGE_HEADER *rp = NULL;
        if (!ntfs_check_logfile(na, &rp))
            state |= FNTFS_VSTATE_UNKNOWN;
        else if (!ntfs_is_logfile_clean(na, rp) ||
                 (rp && rp->major_ver == const_cpu_to_le16(2) &&
                        rp->minor_ver == const_cpu_to_le16(0)))
            state |= FNTFS_VSTATE_LOG_DIRTY;
        free(rp);
        ntfs_attr_close(na);
    } else {
        state |= FNTFS_VSTATE_UNKNOWN;
    }
    if (ni) ntfs_inode_close(ni);
    return state;
}

/* Delete a confirmed hibernation image (ntfs-3g's remove_hiberfile policy).
   Only reached when the mount discards Windows hibernation state. */
static int drop_hibernation_image(ntfs_volume *vol)
{
    errno = 0;
    if (!ntfs_volume_check_hiberfile(vol, 0))
        return 0;                               /* absent, or no valid image */
    if (errno != EPERM)
        return -(errno ? errno : EIO);          /* unreadable: state unknown */

    int err;
    ntfs_inode *ni = ntfs_pathname_to_inode(vol, NULL, "hiberfil.sys");
    if (!ni)
        return -(errno ? errno : EIO);
    ntfschar *uname = NULL;
    int ulen = ntfs_mbstoucs("hiberfil.sys", &uname);
    ntfs_inode *root = ntfs_inode_open(vol, FILE_root);
    if (ulen > 0 && root) {
        /* ntfs_delete closes both inodes, success or failure. */
        err = ntfs_delete(vol, NULL, ni, root, uname, (u8)ulen)
            ? -(errno ? errno : EIO) : 0;
    } else {
        err = -(errno ? errno : EIO);
        ntfs_inode_close(ni);
        if (root) ntfs_inode_close(root);
    }
    free(uname);
    return err;
}

/* Flush everything a pass changed: metadata inodes, then the device. */
static int sync_forensic_pass(ntfs_volume *vol, struct ntfs_device *dev)
{
    int err = 0;
    ntfs_inode *metadata[] = { vol->vol_ni, vol->lcnbmp_ni, vol->mft_ni,
                               vol->mftmirr_ni, vol->secure_ni };
    for (size_t i = 0; i < sizeof(metadata) / sizeof(metadata[0]); i++)
        if (metadata[i] && ntfs_inode_sync(metadata[i]) && !err)
            err = -(errno ? errno : EIO);
    if (dev->d_ops->sync(dev) && !err)
        err = -(errno ? errno : EIO);
    return err;
}

/* A volume Windows left in Fast Startup / hibernation state is made writable
   (MNtfs 0.1.1 policy). Change exactly the requested items, durably, before
   the normal writable mount re-inspects the volume from scratch:
     FNTFS_VSTATE_LOG_DIRTY  -> reset (not replay) $LogFile, then flush
     FNTFS_VSTATE_HIBERNATED -> delete hiberfil.sys (the saved session is lost)
   The journal goes first, as upstream does: no metadata may change on disk
   while a live Windows journal could still replay over it. If deleting the
   image fails after that, only $LogFile changed and the image survives.
   FORENSIC only skips upstream's refusal for this one pass; it performs no
   ghost sweep or $TXF_DATA fix of its own. */
static int discard_windows_state(void *ctx, fntfs_pread_cb pread_cb,
                                 fntfs_pwrite_cb pwrite_cb,
                                 fntfs_flush_cb flush_cb, uint64_t dev_size,
                                 uint32_t sector_size, uint32_t state)
{
    fntfs_dev_ctx dc = {
        .swift_ctx = ctx, .pread_cb = pread_cb, .pwrite_cb = pwrite_cb,
        .flush_cb = flush_cb, .size = (int64_t)dev_size, .sector = sector_size,
    };
    struct ntfs_device *dev = ntfs_device_alloc("fastntfs", 0, &fntfs_dops, &dc);
    if (!dev) return -ENOMEM;
    ntfs_volume *vol = ntfs_device_mount(dev, NTFS_MNT_FORENSIC);
    if (!vol) {
        int e = errno ? errno : EIO;
        ntfs_device_free(dev);
        return -e;
    }
    ntfs_set_ignore_case(vol);
    int err = 0;
    if ((state & FNTFS_VSTATE_LOG_DIRTY) && ntfs_logfile_reset(vol))
        err = -(errno ? errno : EIO);
    if (!err && (state & FNTFS_VSTATE_LOG_DIRTY))
        err = sync_forensic_pass(vol, dev);       /* barrier before metadata */
    if (!err && (state & FNTFS_VSTATE_HIBERNATED)) {
        err = drop_hibernation_image(vol);
        int serr = sync_forensic_pass(vol, dev);
        if (!err) err = serr;
    }
    if (ntfs_umount(vol, FALSE) && !err)        /* also frees the device */
        err = -(errno ? errno : EIO);
    if (dc.terminal_error && !err)
        err = -dc.terminal_error;
    return err;
}

fntfs_vol *fntfs_mount(void *ctx, fntfs_pread_cb pread_cb,
                       fntfs_pwrite_cb pwrite_cb, fntfs_flush_cb flush_cb,
                       uint64_t dev_size, uint32_t sector_size, bool readonly,
                       char *name_out, uint64_t *serial_out, int *err_out)
{
    return mount_impl(ctx, pread_cb, pwrite_cb, flush_cb, dev_size,
                      sector_size, readonly, true, 0, NULL, name_out,
                      serial_out, err_out);
}

fntfs_vol *fntfs_mount_dirty(void *ctx, fntfs_pread_cb pread_cb,
                             fntfs_pwrite_cb pwrite_cb, fntfs_flush_cb flush_cb,
                             uint64_t dev_size, uint32_t sector_size, int *err_out)
{
    return mount_impl(ctx, pread_cb, pwrite_cb, flush_cb, dev_size,
                      sector_size, false, true, FNTFS_VSTATE_DIRTY,
                      NULL, NULL, NULL, err_out);
}

fntfs_vol *fntfs_mount_discarding(void *ctx, fntfs_pread_cb pread_cb,
                                  fntfs_pwrite_cb pwrite_cb,
                                  fntfs_flush_cb flush_cb, uint64_t dev_size,
                                  uint32_t sector_size, uint32_t discard,
                                  uint32_t *discarded_out, char *name_out,
                                  uint64_t *serial_out, int *err_out)
{
    return mount_impl(ctx, pread_cb, pwrite_cb, flush_cb, dev_size,
                      sector_size, false, true, discard & FNTFS_VSTATE_DISCARDABLE, discarded_out,
                      name_out, serial_out, err_out);
}

/* inspect_ro: a mount the caller will use as a volume. On a requested
   read-only mount it still inspects (read-only) why the volume is unsafe so
   the live status names the real reason. Internal probe/check mounts skip
   that and the free-space scan of the whole $Bitmap. */
static fntfs_vol *mount_impl(void *ctx, fntfs_pread_cb pread_cb,
                             fntfs_pwrite_cb pwrite_cb, fntfs_flush_cb flush_cb,
                             uint64_t dev_size, uint32_t sector_size,
                             bool readonly, bool inspect_ro, uint32_t policy,
                             uint32_t *discarded_out, char *name_out,
                             uint64_t *serial_out, int *err_out)
{
    *err_out = 0;
    if (discarded_out) *discarded_out = 0;
    if (!sector_size) sector_size = 512;
    if (!valid_geometry(dev_size, sector_size)) { *err_out = EINVAL; return NULL; }
    if (!readonly && (!pwrite_cb || !flush_cb)) { *err_out = EINVAL; return NULL; }

    /* Inspect through a read-only device before ANY writable mount. Unknown
       state is not permission to discard Windows recovery data. */
    const bool requested_ro = readonly;
    uint32_t state = FNTFS_VSTATE_RO_REQUESTED | FNTFS_VSTATE_UNKNOWN;
    if (!readonly) {
        int rc = fntfs_check_state(ctx, pread_cb, dev_size, sector_size, &state);
        if (rc) { *err_out = -rc; return NULL; }
        /* Dirty-only and discard are disjoint. Never permit a dirty bit
           found during the second inspection of a discard pass. */
        const bool allow_dirty = policy == FNTFS_VSTATE_DIRTY;
        const uint32_t discard = policy & FNTFS_VSTATE_DISCARDABLE;
        if (state && !(state & ~discard)) {
            const uint32_t before = state;
            int derr = discard_windows_state(ctx, pread_cb, pwrite_cb, flush_cb,
                                             dev_size, sector_size, before);
            /* Re-inspect from scratch whatever happened. Report what is gone
               even on failure: the journal may be reset with the image kept. */
            rc = fntfs_check_state(ctx, pread_cb, dev_size, sector_size, &state);
            if (discarded_out && !rc)
                *discarded_out = before & ~state & FNTFS_VSTATE_DISCARDABLE;
            if (rc) { *err_out = -rc; return NULL; }
            /* A failed pass is never trusted, even if the volume now reads
               clean: its writes may not be durable or complete. */
            if (derr) state |= FNTFS_VSTATE_UNKNOWN;
        }
        readonly = allow_dirty ? state != FNTFS_VSTATE_DIRTY : state != 0;
    }

    fntfs_vol *v = calloc(1, sizeof(*v));
    if (!v) { *err_out = ENOMEM; return NULL; }
    v->mount_state = state;
    /* Recursive: FSKit's directory enumeration calls back into fntfs_getattr
       from inside the fntfs_readdir packer callback, on the same thread. */
    pthread_mutexattr_t mattr;
    pthread_mutexattr_init(&mattr);
    pthread_mutexattr_settype(&mattr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&v->lock, &mattr);
    pthread_mutexattr_destroy(&mattr);
    v->devctx = (fntfs_dev_ctx){
        .swift_ctx = ctx,
        .pread_cb = pread_cb,
        .pwrite_cb = readonly ? NULL : pwrite_cb,
        .flush_cb = readonly ? NULL : flush_cb,
        .size = (int64_t)dev_size,
        .sector = sector_size ? sector_size : 512,
        .readonly = readonly,
    };
    v->dev = ntfs_device_alloc("fastntfs", 0, &fntfs_dops, &v->devctx);
    if (!v->dev) {
        *err_out = ENOMEM;
        pthread_mutex_destroy(&v->lock);
        free(v);
        return NULL;
    }

    /* No RECOVER or IGNORE_HIBERFILE: journal reset is not journal replay. */
    ntfs_mount_flags flags = readonly ? NTFS_MNT_RDONLY : 0;

    v->vol = ntfs_device_mount(v->dev, flags);
    if (!v->vol) {
        *err_out = errno ? errno : EIO;
        ntfs_device_free(v->dev);
        pthread_mutex_destroy(&v->lock);
        free(v);
        return NULL;
    }

    /* Optional optimization: allocation failure leaves uncached I/O working.
       Each mount owns its cache, so remounts never reuse stale device data. */
    v->devctx.read_cache = calloc(1, sizeof(small_io_cache));

    v->vol->special_files = NTFS_FILES_WSL;
    /* Reparse conversion uses a sentinel rather than a guessed host path.
       symlink_target turns same-volume absolute results into relative links. */
    v->vol->abs_mnt_point = "/.mntfs-volume-root";
    NVolSetShowHidFiles(v->vol);            /* surface hidden files      */
    NVolClearShowSysFiles(v->vol);          /* hide $MFT & co. (default on!) */

    /* Honour the case-insensitive/case-preserving contract the FSKit layer
       advertises: fold case in lookups exactly like Windows does. Failure
       (allocation only) degrades to case-sensitive lookups; not fatal. */
    ntfs_set_ignore_case(v->vol);

    if (requested_ro && inspect_ro)
        v->mount_state = FNTFS_VSTATE_RO_REQUESTED | inspect_state(v->vol);

    /* Avoid automatic metadata cleanup on a volume that still needs a check. */
    if (!readonly && !state) sweep_ghosts(v);
    /* Prime the free-cluster count; this reads all of $Bitmap, so internal
       probe/check mounts (several per Disk Arbitration mount) skip it. */
    if (inspect_ro)
        ntfs_volume_get_free_space(v->vol);

    if (name_out) {
        name_out[0] = '\0';
        if (v->vol->vol_name)
            snprintf(name_out, 256, "%s", v->vol->vol_name);
    }
    if (serial_out) {
        *serial_out = 0;
        char bs[512];
        if (dev_pread_aligned(&v->devctx, bs, sizeof(bs), 0) == sizeof(bs))
            memcpy(serial_out, bs + 0x48, 8);
    }
    return v;
}

static int sync_all_locked(fntfs_vol *v)
{
    if (v->devctx.terminal_error) return -v->devctx.terminal_error;
    if (v->devctx.readonly) return 0;
    int err = 0;
    for (int i = 0; i < FCACHE_SIZE; i++)
        if (v->cache[i].inum && ntfs_inode_sync(v->cache[i].ni) && !err)
            err = -(errno ? errno : EIO);
    /* libntfs-3g keeps these metadata inodes open outside our file cache.
       In particular, allocation can dirty $MFT/$Bitmap without dirtying a
       cached regular file. Flush them before the device's sync callback. */
    ntfs_inode *metadata[] = { v->vol->vol_ni, v->vol->lcnbmp_ni,
        v->vol->mft_ni, v->vol->mftmirr_ni, v->vol->secure_ni };
    for (size_t i = 0; i < sizeof(metadata) / sizeof(metadata[0]); i++)
        if (metadata[i] && ntfs_inode_sync(metadata[i]) && !err)
            err = -(errno ? errno : EIO);
    if (v->dev->d_ops->sync(v->dev) && !err)
        err = -(errno ? errno : EIO);
    if (err) device_fail(&v->devctx, -err);
    return v->devctx.terminal_error ? -v->devctx.terminal_error : err;
}

int fntfs_sync(fntfs_vol *v)
{
    LOCK(v);
    int err = sync_all_locked(v);
    UNLOCK(v);
    return err;
}

int fntfs_unmount(fntfs_vol *v)
{
    LOCK(v);
    int err = sync_all_locked(v);
    int drop_err = fcache_drop_all(v);
    if (!err) err = drop_err;
    if (ntfs_umount(v->vol, FALSE) && !err)   /* also frees the device */
        err = -(errno ? errno : EIO);
    v->vol = NULL;
    UNLOCK(v);
    pthread_mutex_destroy(&v->lock);
    free(v->devctx.read_cache);
    free(v);
    return err;
}

int fntfs_statfs(fntfs_vol *v, fntfs_statfs_t *out)
{
    LOCK(v);
    ntfs_volume *vol = v->vol;
    out->cluster_size = (uint32_t)vol->cluster_size;
    out->total_bytes = (uint64_t)vol->nr_clusters * vol->cluster_size;
    out->free_bytes = (uint64_t)vol->free_clusters * vol->cluster_size;
    out->total_files = vol->mft_na
        ? (uint64_t)(vol->mft_na->data_size >> vol->mft_record_size_bits)
        : 0;
    UNLOCK(v);
    return 0;
}

void fntfs_volname(fntfs_vol *v, char *out)
{
    LOCK(v);
    out[0] = '\0';
    if (v->vol->vol_name)
        snprintf(out, 256, "%s", v->vol->vol_name);
    UNLOCK(v);
}

#ifdef FNTFS_TESTING
/* Simulate dirty metadata outside the regular-file cache. */
void fntfs_test_dirty_metadata(fntfs_vol *v)
{
    ntfs_inode_mark_dirty(v->vol->mft_ni);
    ntfs_inode_mark_dirty(v->vol->lcnbmp_ni);
}

bool fntfs_test_metadata_is_dirty(fntfs_vol *v)
{
    return NInoDirty(v->vol->mft_ni) || NInoDirty(v->vol->lcnbmp_ni);
}

/* Bypass the reserved-namespace guard, to simulate crash-leaked ghosts and
   foreign files created by other operating systems. */
int fntfs_test_link_raw(fntfs_vol *v, uint64_t inum, uint64_t dir,
                        const char *name)
{
    return do_link(v, inum, dir, name);
}

/* White-box access to the sector-alignment layer for the standalone tests. */
int64_t fntfs_test_pread_aligned(void *ctx, fntfs_pread_cb pr,
                                 uint64_t dev_size, uint32_t sector,
                                 void *buf, int64_t count, int64_t off)
{
    fntfs_dev_ctx c = { .swift_ctx = ctx, .pread_cb = pr,
                        .size = (int64_t)dev_size, .sector = sector };
    return dev_pread_aligned(&c, buf, count, off);
}

int64_t fntfs_test_pwrite_aligned(void *ctx, fntfs_pread_cb pr,
                                  fntfs_pwrite_cb pw, uint64_t dev_size,
                                  uint32_t sector, const void *buf,
                                  int64_t count, int64_t off)
{
    fntfs_dev_ctx c = { .swift_ctx = ctx, .pread_cb = pr, .pwrite_cb = pw,
                        .size = (int64_t)dev_size, .sector = sector };
    return dev_pwrite_aligned(&c, buf, count, off);
}
#endif

/* --- namespace ops ------------------------------------------------------- */

int fntfs_getattr(fntfs_vol *v, uint64_t inum, fntfs_attrs *out)
{
    LOCK(v);
    bool cached;
    ntfs_inode *ni = inode_get(v, inum, &cached);
    if (!ni) { int e = -errno; UNLOCK(v); return e; }
    fill_attrs(ni, out);
    inode_put(ni, cached);
    UNLOCK(v);
    return 0;
}

int fntfs_lookup(fntfs_vol *v, uint64_t dir, const char *name,
                 fntfs_attrs *out)
{
    LOCK(v);
    bool dcached;
    ntfs_inode *dir_ni = inode_get(v, dir, &dcached);
    if (!dir_ni) { int e = -errno; UNLOCK(v); return e; }
    ntfs_inode *ni = ntfs_pathname_to_inode(v->vol, dir_ni, name);
    int err = ni ? 0 : -errno;
    if (ni) {
        /*
         * If the found inode is already open in the I/O cache we now hold a
         * second instance; close ours and read attrs from the cached one.
         */
        uint64_t inum = ni->mft_no;
        bool have_cached = false;
        for (int i = 0; i < FCACHE_SIZE; i++) {
            if (v->cache[i].inum == inum) { have_cached = true; break; }
        }
        if (have_cached) {
            ntfs_inode_close(ni);
            bool c2;
            ntfs_inode *cni = inode_get(v, inum, &c2);
            fill_attrs(cni, out);
        } else {
            fill_attrs(ni, out);
            ntfs_inode_close(ni);
        }
    }
    inode_put(dir_ni, dcached);
    UNLOCK(v);
    return err;
}

/* readdir plumbing */

typedef struct {
    fntfs_vol      *v;
    void           *cbctx;
    fntfs_dirent_cb cb;
    bool            stopped;
} readdir_ctx;

static int bridge_filldir(void *dirent, const ntfschar *name,
                          const int name_len, const int name_type,
                          const s64 pos, const MFT_REF mref,
                          const unsigned dt_type)
{
    readdir_ctx *rc = dirent;

    /* Skip DOS-only 8.3 aliases: they duplicate the Win32 name. */
    if (name_type == FILE_NAME_DOS)
        return 0;

    char *utf8 = NULL;
    if (ntfs_ucstombs(name, name_len, &utf8, 0) < 0)
        return 0; /* unconvertible name: skip entry, keep enumerating */

    /* Unlink ghosts are deleted files kept alive for still-open handles;
       they must never appear in a listing. Strict format match only, so a
       foreign file that merely starts with the prefix stays visible. */
    if (ghost_name_matches(utf8, GHOST_DEL_PREFIX, MREF(mref))) {
        free(utf8);
        return 0;
    }

    int32_t type = dt_type == NTFS_DT_DIR ? FNTFS_TYPE_DIR :
                   dt_type == NTFS_DT_LNK ? FNTFS_TYPE_SYMLINK :
                   dt_type == NTFS_DT_REPARSE ? FNTFS_TYPE_REPARSE : FNTFS_TYPE_FILE;
    bool keep_going = rc->cb(rc->cbctx, utf8, type, MREF(mref), pos + 1);
    free(utf8);
    if (!keep_going) {
        rc->stopped = true;
        return -1; /* abort enumeration; not an error for us */
    }
    return 0;
}

int fntfs_readdir(fntfs_vol *v, uint64_t dir, int64_t cookie, void *cbctx,
                  fntfs_dirent_cb cb)
{
    LOCK(v);
    bool dcached;
    ntfs_inode *dir_ni = inode_get(v, dir, &dcached);
    if (!dir_ni) { int e = -errno; UNLOCK(v); return e; }

    readdir_ctx rc = { v, cbctx, cb, false };
    s64 pos = cookie;
    int err = 0;
    if (ntfs_readdir(dir_ni, &pos, &rc, bridge_filldir) && !rc.stopped)
        err = -errno;
    inode_put(dir_ni, dcached);
    UNLOCK(v);
    return err;
}

/* --- data I/O ------------------------------------------------------------ */

int64_t fntfs_read(fntfs_vol *v, uint64_t inum, void *buf, int64_t len,
                   int64_t off)
{
    LOCK(v);
    ntfs_inode *ni; ntfs_attr *na;
    int err = fcache_get(v, inum, &ni, &na);
    if (err) { UNLOCK(v); return err; }

    int64_t total = 0;
    while (total < len) {
        s64 r = ntfs_attr_pread(na, off + total, len - total,
                                (char *)buf + total);
        if (r < 0) { total = total ? total : -errno; break; }
        if (r == 0) break; /* EOF */
        total += r;
    }
    UNLOCK(v);
    return total;
}

int64_t fntfs_write(fntfs_vol *v, uint64_t inum, const void *buf, int64_t len,
                    int64_t off)
{
    LOCK(v);
    if (device_readonly(&v->devctx)) { UNLOCK(v); return -EROFS; }
    ntfs_inode *ni; ntfs_attr *na;
    int err = fcache_get(v, inum, &ni, &na);
    if (err) { UNLOCK(v); return err; }

    int64_t total = 0;
    while (total < len) {
        s64 w = ntfs_attr_pwrite(na, off + total, len - total,
                                 (const char *)buf + total);
        if (w <= 0) { total = total ? total : -(errno ? errno : EIO); break; }
        total += w;
    }
    if (total > 0)
        ntfs_inode_update_times(ni, NTFS_UPDATE_MCTIME);
    UNLOCK(v);
    return total;
}

int fntfs_truncate(fntfs_vol *v, uint64_t inum, uint64_t size)
{
    LOCK(v);
    if (device_readonly(&v->devctx)) { UNLOCK(v); return -EROFS; }
    ntfs_inode *ni; ntfs_attr *na;
    int err = fcache_get(v, inum, &ni, &na);
    if (err) { UNLOCK(v); return err; }
    if (ntfs_attr_truncate(na, (s64)size))
        err = -errno;
    else
        ntfs_inode_update_times(ni, NTFS_UPDATE_MCTIME);
    UNLOCK(v);
    return err;
}

/* --- create / remove / link / rename ------------------------------------- */

static int name_to_ucs(const char *name, ntfschar **uname)
{
    if (!*name || !strcmp(name, ".") || !strcmp(name, "..") || strchr(name, '/'))
        return -EINVAL;
    int len = ntfs_mbstoucs(name, uname);
    if (len < 0) return -errno;
    if (len > NTFS_MAX_NAME_LEN) { free(*uname); return -ENAMETOOLONG; }
    return len;
}

int fntfs_create(fntfs_vol *v, uint64_t dir, const char *name, bool is_dir,
                 fntfs_attrs *out)
{
    if (is_reserved_name(name))
        return -EINVAL;
    LOCK(v);
    if (device_readonly(&v->devctx)) { UNLOCK(v); return -EROFS; }
    int err = 0;
    ntfschar *uname = NULL;
    int ulen = name_to_ucs(name, &uname);
    if (ulen < 0) { UNLOCK(v); return ulen; }

    ntfs_inode *dir_ni = ntfs_inode_open(v->vol, MK_MREF(dir, 0));
    if (!dir_ni) { err = -errno; free(uname); UNLOCK(v); return err; }

    /* libntfs-3g happily creates case-colliding duplicates ("foo" beside
       "FOO"); on this case-insensitive volume that must be EEXIST. The
       lookup folds case because the volume is in ignore-case mode. */
    ntfs_inode *existing = ntfs_pathname_to_inode(v->vol, dir_ni, name);
    if (existing) {
        ntfs_inode_close(existing);
        ntfs_inode_close(dir_ni);
        free(uname);
        UNLOCK(v);
        return -EEXIST;
    }

    ntfs_inode *ni = ntfs_create(dir_ni, const_cpu_to_le32(0), uname,
                                 (u8)ulen, is_dir ? S_IFDIR : S_IFREG);
    if (!ni) {
        err = -errno;
        ntfs_inode_close(dir_ni);
    } else {
        fill_attrs(ni, out);
        if (ntfs_inode_close_in_dir(ni, dir_ni) && !err)
            err = -errno;
        if (ntfs_inode_close(dir_ni) && !err)
            err = -errno;
    }
    free(uname);
    UNLOCK(v);
    return err;
}

int fntfs_remove(fntfs_vol *v, uint64_t dir, const char *name, uint64_t inum)
{
    LOCK(v);
    if (device_readonly(&v->devctx)) { UNLOCK(v); return -EROFS; }
    int err = fcache_drop(v, inum);
    if (!err) err = fcache_drop(v, dir);
    if (err) { UNLOCK(v); return err; }   /* dirty data would be lost */

    ntfschar *uname = NULL;
    int ulen = name_to_ucs(name, &uname);
    if (ulen < 0) { UNLOCK(v); return ulen; }

    ntfs_inode *dir_ni = ntfs_inode_open(v->vol, MK_MREF(dir, 0));
    if (!dir_ni) { err = -errno; free(uname); UNLOCK(v); return err; }
    ntfs_inode *ni = ntfs_inode_open(v->vol, MK_MREF(inum, 0));
    if (!ni) {
        err = -errno;
        ntfs_inode_close(dir_ni);
        free(uname);
        UNLOCK(v);
        return err;
    }
    /* ntfs_delete closes both inodes, success or failure. */
    if (ntfs_delete(v->vol, NULL, ni, dir_ni, uname, (u8)ulen))
        err = -errno;
    free(uname);
    UNLOCK(v);
    return err;
}

/* Link without the reserved-namespace guard: internal ghost parking needs to
   create names inside the reserved prefix space. */
static int do_link(fntfs_vol *v, uint64_t inum, uint64_t dir, const char *name)
{
    LOCK(v);
    if (device_readonly(&v->devctx)) { UNLOCK(v); return -EROFS; }
    int err = fcache_drop(v, inum);
    if (err) { UNLOCK(v); return err; }

    ntfschar *uname = NULL;
    int ulen = name_to_ucs(name, &uname);
    if (ulen < 0) { UNLOCK(v); return ulen; }

    ntfs_inode *dir_ni = ntfs_inode_open(v->vol, MK_MREF(dir, 0));
    ntfs_inode *ni = dir_ni ? ntfs_inode_open(v->vol, MK_MREF(inum, 0)) : NULL;
    if (!dir_ni || !ni) {
        err = -errno;
        if (dir_ni) ntfs_inode_close(dir_ni);
    } else {
        /* Case-folding duplicate guard — see fntfs_create. */
        ntfs_inode *existing = ntfs_pathname_to_inode(v->vol, dir_ni, name);
        if (existing) {
            ntfs_inode_close(existing);
            err = -EEXIST;
        } else if (ntfs_link(ni, dir_ni, uname, (u8)ulen)) {
            err = -errno;
        }
        if (ntfs_inode_close(ni) && !err) err = -errno;
        if (ntfs_inode_close(dir_ni) && !err) err = -errno;
    }
    free(uname);
    UNLOCK(v);
    return err;
}

int fntfs_link(fntfs_vol *v, uint64_t inum, uint64_t dir, const char *name)
{
    if (is_reserved_name(name))
        return -EINVAL;
    return do_link(v, inum, dir, name);
}

/* Is `inum` a directory? Uses the cached instance when one exists. */
static int inum_is_dir(fntfs_vol *v, uint64_t inum, bool *isdir)
{
    bool cached;
    ntfs_inode *ni = inode_get(v, inum, &cached);
    if (!ni) return -errno;
    *isdir = (ni->mrec->flags & MFT_RECORD_IS_DIRECTORY) != 0;
    inode_put(ni, cached);
    return 0;
}

/*
 * Number of *effective* names an inode has. The MFT link_count over-counts:
 * a Windows-created file carries a paired DOS 8.3 alias that ntfs_delete
 * removes together with its WIN32 name, so for open-unlink decisions only
 * non-DOS names matter. Returns the count, or -errno.
 */
static int count_real_names(fntfs_vol *v, uint64_t inum)
{
    bool cached;
    ntfs_inode *ni = inode_get(v, inum, &cached);
    if (!ni) return -errno;
    int names = 0, err = 0;
    ntfs_attr_search_ctx *ctx = ntfs_attr_get_search_ctx(ni, NULL);
    if (!ctx) {
        err = -ENOMEM;
    } else {
        while (!ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0, CASE_SENSITIVE,
                                 0, NULL, 0, ctx)) {
            FILE_NAME_ATTR *fn = (FILE_NAME_ATTR *)((u8 *)ctx->attr
                + le16_to_cpu(ctx->attr->value_offset));
            if (fn->file_name_type != FILE_NAME_DOS)
                names++;
        }
        ntfs_attr_put_search_ctx(ctx);
    }
    inode_put(ni, cached);
    return err ? err : names;
}

/* Do two UTF-8 names fold to the same NTFS name under $UpCase? */
static bool names_equal_fold(fntfs_vol *v, const char *a, const char *b)
{
    ntfschar *ua = NULL, *ub = NULL;
    int la = ntfs_mbstoucs(a, &ua);
    int lb = ntfs_mbstoucs(b, &ub);
    bool eq = la >= 0 && lb >= 0 &&
        ntfs_names_are_equal(ua, la, ub, lb, IGNORE_CASE,
                             v->vol->upcase, v->vol->upcase_len);
    free(ua);
    free(ub);
    return eq;
}

/* -EINVAL if `dst_dir` is `inum` itself or lies anywhere below it — a
   directory must never be moved into its own subtree. */
static int check_not_descendant(fntfs_vol *v, uint64_t inum, uint64_t dst_dir)
{
    uint64_t cur = dst_dir;
    for (int depth = 0; depth < 4096; depth++) {
        if (cur == inum)
            return -EINVAL;
        if (cur == FILE_root)
            return 0;
        bool cached;
        ntfs_inode *ni = inode_get(v, cur, &cached);
        if (!ni) return -errno;
        int err = 0;
        uint64_t parent = cur;
        ntfs_attr_search_ctx *ctx = ntfs_attr_get_search_ctx(ni, NULL);
        if (!ctx) {
            err = -ENOMEM;
        } else {
            if (ntfs_attr_lookup(AT_FILE_NAME, AT_UNNAMED, 0, CASE_SENSITIVE,
                                 0, NULL, 0, ctx)) {
                err = -EIO;
            } else {
                FILE_NAME_ATTR *fn = (FILE_NAME_ATTR *)((u8 *)ctx->attr
                    + le16_to_cpu(ctx->attr->value_offset));
                parent = MREF_LE(fn->parent_directory);
            }
            ntfs_attr_put_search_ctx(ctx);
        }
        inode_put(ni, cached);
        if (err) return err;
        if (parent == cur)      /* self-parented: nothing above us */
            return 0;
        cur = parent;
    }
    return -ELOOP;
}

/* Change only the case/spelling of a name that folds onto itself: link a
   ghost, drop the old name, add the new one. Called with the lock held. */
static int rename_case_change(fntfs_vol *v, uint64_t inum, uint64_t dir,
                              const char *src_name, const char *dst_name)
{
    char ghost[64];
    ghost_name(ghost, sizeof ghost, GHOST_MV_PREFIX, inum);

    int err = do_link(v, inum, dir, ghost);
    if (err) return err;
    err = fntfs_remove(v, dir, src_name, inum);
    if (err) {
        fntfs_remove(v, dir, ghost, inum);
        return err;
    }
    err = do_link(v, inum, dir, dst_name);
    if (err) {
        /* Put the old name back; worst case the file stays under the ghost
           name (data preserved — the mount sweep recovers root ghosts). */
        if (!do_link(v, inum, dir, src_name))
            fntfs_remove(v, dir, ghost, inum);
        return err;
    }
    fntfs_remove(v, dir, ghost, inum);   /* best-effort; visible if leaked */
    return 0;
}

int fntfs_rename2(fntfs_vol *v, uint64_t inum, uint64_t src_dir,
                  const char *src_name, uint64_t dst_dir, const char *dst_name,
                  uint64_t over_inum, char *over_ghost_out)
{
    /* The recursive lock is held across the whole sequence so the individual
       link/remove steps (each of which also locks) can't interleave with other
       operations — the rename is atomic with respect to the rest of the driver.
       NTFS keeps a file's parent in its $FILE_NAME attribute, so link-to-new +
       remove-old correctly re-parents files AND directories (ntfs_link permits
       directory links, which is exactly how ntfs-3g's own rename moves dirs). */
    if (is_reserved_name(dst_name))
        return -EINVAL;
    LOCK(v);
    if (device_readonly(&v->devctx)) { UNLOCK(v); return -EROFS; }
    int err;
    if (over_ghost_out)
        over_ghost_out[0] = '\0';

    /* Same directory entry, byte for byte: POSIX no-op. */
    if (src_dir == dst_dir && strcmp(src_name, dst_name) == 0) {
        UNLOCK(v);
        return 0;
    }

    /* Same-directory rename where the names fold together ("foo" → "FOO"):
       a case-preserving volume must apply the new spelling. This needs its
       own path because linking the new name would collide with the old one. */
    if (src_dir == dst_dir && (over_inum == 0 || over_inum == inum)
        && names_equal_fold(v, src_name, dst_name)) {
        err = rename_case_change(v, inum, dst_dir, src_name, dst_name);
        UNLOCK(v);
        return err;
    }

    /* Source and destination are hard links to the same file: POSIX says
       rename does nothing and reports success. */
    if (over_inum == inum) {
        UNLOCK(v);
        return 0;
    }

    bool src_isdir = false;
    err = inum_is_dir(v, inum, &src_isdir);
    if (err) { UNLOCK(v); return err; }

    /* A directory must not move into itself or its own subtree — that would
       detach the whole subtree from the namespace. */
    if (src_isdir && src_dir != dst_dir) {
        err = check_not_descendant(v, inum, dst_dir);
        if (err) { UNLOCK(v); return err; }
    }

    if (over_inum) {
        /* POSIX type rules for the existing destination. */
        bool dst_isdir = false;
        err = inum_is_dir(v, over_inum, &dst_isdir);
        if (err) { UNLOCK(v); return err; }
        if (src_isdir && !dst_isdir) { UNLOCK(v); return -ENOTDIR; }
        if (!src_isdir && dst_isdir) { UNLOCK(v); return -EISDIR; }
        if (dst_isdir) {
            /* Only an empty directory may be replaced. Checked before the
               ghost link below — parking first would raise the link count
               past ntfs_delete's own emptiness guard and let a populated
               directory vanish into an invisible ghost. */
            bool cached;
            ntfs_inode *ni = inode_get(v, over_inum, &cached);
            if (!ni) { err = -errno; UNLOCK(v); return err; }
            int r = ntfs_check_empty_dir(ni);
            inode_put(ni, cached);
            if (r) {
                err = -(errno ? errno : ENOTEMPTY);
                UNLOCK(v);
                return err;
            }
        }
    }

    if (!over_inum) {
        /* Destination is free: add the new name, then drop the old one. */
        err = fntfs_link(v, inum, dst_dir, dst_name);
        if (!err) {
            err = fntfs_remove(v, src_dir, src_name, inum);
            if (err)
                fntfs_remove(v, dst_dir, dst_name, inum);   /* roll back */
        }
        UNLOCK(v);
        return err;
    }

    /* Overwrite: never delete the destination up front. Park the existing
       target under a temporary "ghost" name so any failure can restore it
       (mirrors ntfs-3g's ntfs_fuse_safe_rename).

       When the caller asks to KEEP the replaced inode (it is still open
       somewhere — POSIX says its data must survive until the last close) and
       this is its only real name, park it directly as a hidden del-ghost in
       the root directory and hand that name back instead of deleting it. */
    bool keep_over = false;
    if (over_ghost_out) {
        int names = count_real_names(v, over_inum);
        if (names < 0) { UNLOCK(v); return names; }
        keep_over = (names <= 1);   /* other names keep the inode alive */
    }
    char ghost[64];
    uint64_t ghost_dir;
    if (keep_over) {
        ghost_name(ghost, sizeof ghost, GHOST_DEL_PREFIX, over_inum);
        ghost_dir = FILE_root;
    } else {
        ghost_name(ghost, sizeof ghost, GHOST_MV_PREFIX, over_inum);
        ghost_dir = dst_dir;
    }

    err = do_link(v, over_inum, ghost_dir, ghost);          /* 1: park target */
    if (err) { UNLOCK(v); return err; }

    err = fntfs_remove(v, dst_dir, dst_name, over_inum);    /* 2: free the name */
    if (err) {
        fntfs_remove(v, ghost_dir, ghost, over_inum);       /* undo 1 */
        UNLOCK(v);
        return err;
    }

    err = do_link(v, inum, dst_dir, dst_name);              /* 3: move source in */
    if (err)
        goto restore;

    err = fntfs_remove(v, src_dir, src_name, inum);         /* 4: drop old name */
    if (err) {
        fntfs_remove(v, dst_dir, dst_name, inum);           /* undo 3 */
        goto restore;
    }

    if (keep_over) {
        /* Success; the replaced inode lives on under the del-ghost until the
           caller finalizes it (last close / reclaim / mount sweep). Hide it
           from Windows Explorer in case we crash before finalizing. */
        fntfs_attrs ga;
        if (!fntfs_getattr(v, over_inum, &ga))
            fntfs_setwinattrs(v, over_inum, ga.win_attrs |
                              FNTFS_WINATTR_HIDDEN | FNTFS_WINATTR_SYSTEM);
        snprintf(over_ghost_out, 64, "%s", ghost);
    } else if (fntfs_remove(v, ghost_dir, ghost, over_inum)) {
        /* Success: the old target dies with its last (ghost) name. If this
           final unlink fails the rename still succeeded — the leftover ghost
           stays visible in listings and is swept at the next rw mount. */
        ntfs_log_error("MNtfs: rename succeeded but ghost '%s' was left "
                       "behind\n", ghost);
    }
    UNLOCK(v);
    return 0;

restore:
    /* Put the destination back under its real name; if that also fails the
       target survives under the ghost name (data preserved, never lost —
       the mount sweep recovers root ghosts instead of deleting them). */
    if (!do_link(v, over_inum, dst_dir, dst_name))
        fntfs_remove(v, ghost_dir, ghost, over_inum);
    UNLOCK(v);
    return err;
}

int fntfs_rename(fntfs_vol *v, uint64_t inum, uint64_t src_dir,
                 const char *src_name, uint64_t dst_dir, const char *dst_name,
                 uint64_t over_inum)
{
    return fntfs_rename2(v, inum, src_dir, src_name, dst_dir, dst_name,
                         over_inum, NULL);
}

int fntfs_unlink_keep(fntfs_vol *v, uint64_t dir, const char *name,
                      uint64_t inum, char *ghost_out)
{
    LOCK(v);
    if (device_readonly(&v->devctx)) { UNLOCK(v); return -EROFS; }
    ghost_out[0] = '\0';

    /* Decide *inside* the lock (a caller-side link-count check would race
       with concurrent removes): if the inode has other real names, removing
       this one cannot destroy it — no ghost needed. Counting ignores DOS 8.3
       aliases, which ntfs_delete drops together with their WIN32 pair. */
    int names = count_real_names(v, inum);
    if (names < 0) { UNLOCK(v); return names; }
    if (names > 1) {
        int err = fntfs_remove(v, dir, name, inum);
        UNLOCK(v);
        return err;
    }

    ghost_name(ghost_out, 64, GHOST_DEL_PREFIX, inum);
    int err = do_link(v, inum, FILE_root, ghost_out);
    if (!err) {
        err = fntfs_remove(v, dir, name, inum);
        if (err)
            fntfs_remove(v, FILE_root, ghost_out, inum);    /* roll back */
    }
    if (!err) {
        /* Hide the parked ghost from Windows Explorer in case we crash
           before finalizing (Explorer doesn't hide dot-names). */
        fntfs_attrs ga;
        if (!fntfs_getattr(v, inum, &ga))
            fntfs_setwinattrs(v, inum, ga.win_attrs |
                              FNTFS_WINATTR_HIDDEN | FNTFS_WINATTR_SYSTEM);
    } else {
        ghost_out[0] = '\0';
    }
    UNLOCK(v);
    return err;
}

/* --- metadata setters ----------------------------------------------------- */

int fntfs_settimes(fntfs_vol *v, uint64_t inum, const fntfs_attrs *times,
                   uint32_t mask)
{
    LOCK(v);
    if (device_readonly(&v->devctx)) { UNLOCK(v); return -EROFS; }
    bool cached;
    ntfs_inode *ni = inode_get(v, inum, &cached);
    if (!ni) { int e = -errno; UNLOCK(v); return e; }

    /* Upstream ntfs_inode_set_times consumes exactly three timestamps:
       [creation, last data change, last access]. It sets MFT change to now. */
    u64 packed[3];
    packed[0] = (u64)ni->creation_time;
    packed[1] = (u64)ni->last_data_change_time;
    packed[2] = (u64)ni->last_access_time;

    struct timespec ts;
    if (mask & FNTFS_SET_CRTIME) {
        ts.tv_sec = times->crtime_sec; ts.tv_nsec = times->crtime_nsec;
        packed[0] = (u64)timespec2ntfs(ts);
    }
    if (mask & FNTFS_SET_MTIME) {
        ts.tv_sec = times->mtime_sec; ts.tv_nsec = times->mtime_nsec;
        packed[1] = (u64)timespec2ntfs(ts);
    }
    if (mask & FNTFS_SET_ATIME) {
        ts.tv_sec = times->atime_sec; ts.tv_nsec = times->atime_nsec;
        packed[2] = (u64)timespec2ntfs(ts);
    }

    int err = 0;
    if (ntfs_inode_set_times(ni, (const char *)packed, sizeof(packed), 0))
        err = -errno;
    int close_err = inode_put(ni, cached);
    if (!err) err = close_err;
    UNLOCK(v);
    return err;
}

int fntfs_setwinattrs(fntfs_vol *v, uint64_t inum, uint32_t win_attrs)
{
    LOCK(v);
    if (device_readonly(&v->devctx)) { UNLOCK(v); return -EROFS; }
    bool cached;
    ntfs_inode *ni = inode_get(v, inum, &cached);
    if (!ni) { int e = -errno; UNLOCK(v); return e; }

    uint32_t fl = le32_to_cpu(ni->flags);
    fl &= ~(0x0001u | 0x0002u | 0x0004u);
    if (win_attrs & FNTFS_WINATTR_READONLY) fl |= 0x0001u;
    if (win_attrs & FNTFS_WINATTR_HIDDEN)   fl |= 0x0002u;
    if (win_attrs & FNTFS_WINATTR_SYSTEM)   fl |= 0x0004u;
    ni->flags = cpu_to_le32(fl);
    ntfs_inode_mark_dirty(ni);

    int err = 0;
    if (!cached && ntfs_inode_close(ni))
        err = -errno;
    if (cached)
        (void)0; /* stays open in cache; will sync on fsync/unmount */
    UNLOCK(v);
    return err;
}

int fntfs_forget(fntfs_vol *v, uint64_t inum)
{
    LOCK(v);
    int err = fcache_drop(v, inum);
    UNLOCK(v);
    return err;
}

/* --- links and named streams -------------------------------------------- */

static char *literal_utf8(const void *utf16, size_t length)
{
    if (!length || length % 2 || length > 16384) { errno = EILSEQ; return NULL; }
    const unsigned char *bytes = utf16;
    for (size_t i = 0; i < length; i += 2)
        if (!bytes[i] && !bytes[i + 1]) { errno = EILSEQ; return NULL; }
    CFStringRef text = CFStringCreateWithBytes(NULL, bytes, length, kCFStringEncodingUTF16LE, false);
    if (!text) { errno = EILSEQ; return NULL; }
    CFIndex capacity = CFStringGetMaximumSizeForEncoding(CFStringGetLength(text), kCFStringEncodingUTF8) + 1;
    char *result = malloc((size_t)capacity);
    if (result && !CFStringGetCString(text, result, capacity, kCFStringEncodingUTF8)) {
        free(result); result = NULL; errno = EILSEQ;
    }
    CFRelease(text);
    return result;
}

/* Turn an upstream same-volume absolute result into a relative path from
   the link's parent. No guessed /Volumes path or Windows drive-letter mapping
   may accidentally point into the macOS root. Cross-volume links stay opaque. */
static char *symlink_target(ntfs_inode *ni)
{
    char *target = NULL;
    if (ni->flags & FILE_ATTR_REPARSE_POINT) {
        ntfs_attr *na = ntfs_attr_open(ni, AT_REPARSE_POINT, AT_UNNAMED, 0);
        REPARSE_POINT header;
        if (!na) return NULL;
        bool valid = na->data_size >= (s64)sizeof(header) && na->data_size <= 16384 &&
            ntfs_attr_pread(na, 0, sizeof(header), &header) == sizeof(header);
        if (valid && header.reparse_tag == IO_REPARSE_TAG_SYMLINK && na->data_size >= 20) {
            size_t bytes = (size_t)na->data_size;
            char *raw = malloc(bytes);
            if (raw && ntfs_attr_pread(na, 0, bytes, raw) == (s64)bytes) {
                le16 offset, length; le32 flags;
                memcpy(&offset, raw + 8, 2); memcpy(&length, raw + 10, 2); memcpy(&flags, raw + 16, 4);
                size_t start = 20 + le16_to_cpu(offset), count = le16_to_cpu(length);
                if (le32_to_cpu(flags) == 1 && start <= bytes && count <= bytes - start) {
                    char *relative = literal_utf8(raw + start, count);
                    if (relative && *relative != '\\' && *relative != '/' &&
                        !(strlen(relative) > 1 && relative[1] == ':')) {
                        for (char *p = relative; *p; ++p) if (*p == '\\') *p = '/';
                        target = relative;
                    } else free(relative);
                }
            }
            free(raw);
        }
        ntfs_attr_close(na);
        if (!valid) { errno = EIO; return NULL; }
        if (!target) target = ntfs_make_symlink(ni, "/.mntfs-volume-root");
        if (!target) return NULL;
        const char prefix[] = "/.mntfs-volume-root/";
        if (header.reparse_tag != IO_REPARSE_TAG_LX_SYMLINK &&
            !strncmp(target, prefix, sizeof(prefix) - 1)) {
            const char *tail = target + sizeof(prefix) - 1;
            if (!strncmp(tail, ".NTFS-3G/", 9)) {
                free(target); errno = ENOTSUP; return NULL;
            }
            unsigned depth = 0;
            ntfs_inode *parent = ntfs_dir_parent_inode(ni);
            while (parent && parent->mft_no != FILE_root && depth < 256) {
                ntfs_inode *next = ntfs_dir_parent_inode(parent);
                ntfs_inode_close(parent);
                parent = next;
                ++depth;
            }
            bool valid = parent && parent->mft_no == FILE_root;
            if (parent) ntfs_inode_close(parent);
            if (!valid) { free(target); errno = ELOOP; return NULL; }
            size_t len = depth * 3 + (*tail ? strlen(tail) : 1);
            char *relative = malloc(len + 1);
            if (!relative) { free(target); return NULL; }
            for (unsigned i = 0; i < depth; ++i) memcpy(relative + i * 3, "../", 3);
            strcpy(relative + depth * 3, *tail ? tail : ".");
            free(target);
            target = relative;
        }
    } else if ((ni->flags & FILE_ATTR_SYSTEM) && ntfs_interix_types(ni) == NTFS_DT_LNK) {
        ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
        if (na) {
            s64 len = na->data_size;
            if (len > 8 && len <= 8192 && (len - 8) % 2 == 0) {
                INTX_FILE *data = malloc((size_t)len);
                if (data && ntfs_attr_pread(na, 0, len, data) == len)
                    ntfs_ucstombs(data->target, (int)((len - 8) / 2), &target, 0);
                free(data);
            }
            ntfs_attr_close(na);
        }
    }
    if (!target) errno = ENOTSUP;
    if (target && (!*target || strlen(target) >= 4096)) {
        free(target); target = NULL; errno = ENAMETOOLONG;
    }
    return target;
}

int fntfs_symlink(fntfs_vol *v, uint64_t dir, const char *name,
                  const char *target, fntfs_attrs *out)
{
    if (is_reserved_name(name) || !*target) return -EINVAL;
    if (strlen(target) >= 4096) return -ENAMETOOLONG;
    LOCK(v);
    if (device_readonly(&v->devctx)) { UNLOCK(v); return -EROFS; }
    ntfschar *uname = NULL, *utarget = NULL;
    int len = name_to_ucs(name, &uname), err = 0;
    if (len < 0) { UNLOCK(v); return len; }
    int tlen = ntfs_mbstoucs(target, &utarget);
    ntfs_inode *parent = tlen > 0 ? ntfs_inode_open(v->vol, dir) : NULL;
    if (!parent) { err = -(errno ? errno : EINVAL); goto out; }
    ntfs_inode *existing = ntfs_pathname_to_inode(v->vol, parent, name);
    if (existing) {
        ntfs_inode_close(existing); err = -EEXIST;
    } else if (errno != ENOENT) {
        err = -(errno ? errno : EIO);
    } else {
        ntfs_inode *ni = ntfs_create_symlink(parent, 0, uname, (u8)len, utarget, tlen);
        if (!ni) err = -(errno ? errno : EIO);
        else {
            /* ntfs-3g's macOS pathname converter normalizes Unicode. A POSIX
               link target is byte data: preserve its original UTF-8 spelling
               in the WSL reparse payload after creating the inode/WSL EAs. */
            size_t bytes = 12 + strlen(target);
            char *raw = calloc(1, bytes);
            if (!raw) err = -ENOMEM;
            else {
                le32 tag = IO_REPARSE_TAG_LX_SYMLINK, type = cpu_to_le32(2);
                le16 data_len = cpu_to_le16(bytes - 8);
                memcpy(raw, &tag, 4); memcpy(raw + 4, &data_len, 2);
                memcpy(raw + 8, &type, 4); memcpy(raw + 12, target, strlen(target));
                if (ntfs_set_ntfs_reparse_data(ni, raw, bytes, 0)) err = -(errno ? errno : EIO);
                free(raw);
            }
            if (err) {
                /* ntfs_delete consumes both handles. */
                ntfs_delete(v->vol, NULL, ni, parent, uname, (u8)len);
                parent = NULL;
            } else {
            fill_attrs(ni, out);
            if (ntfs_inode_close_in_dir(ni, parent)) err = -(errno ? errno : EIO);
            }
        }
    }
    if (parent && ntfs_inode_close(parent) && !err) err = -(errno ? errno : EIO);
out:
    free(uname); free(utarget); UNLOCK(v); return err;
}

int64_t fntfs_readlink(fntfs_vol *v, uint64_t inum, void *buffer, size_t size)
{
    LOCK(v);
    bool cached;
    ntfs_inode *ni = inode_get(v, inum, &cached);
    if (!ni) { int e = -(errno ? errno : EIO); UNLOCK(v); return e; }
    char *target = symlink_target(ni);
    int64_t result = target ? (int64_t)strlen(target) : -(errno ? errno : EINVAL);
    if (target && buffer) {
        if (size < (size_t)result) result = -ERANGE;
        else memcpy(buffer, target, (size_t)result);
    }
    free(target);
    int err = inode_put(ni, cached);
    UNLOCK(v); return err ? err : result;
}

int64_t fntfs_get_reparse(fntfs_vol *v, uint64_t inum, void *buffer, size_t size)
{
    LOCK(v);
    bool cached;
    ntfs_inode *ni = inode_get(v, inum, &cached);
    if (!ni) { int e = -(errno ? errno : EIO); UNLOCK(v); return e; }
    ntfs_attr *na = ntfs_attr_open(ni, AT_REPARSE_POINT, AT_UNNAMED, 0);
    int64_t result = na ? na->data_size : -(errno == ENOENT ? ENOATTR : (errno ? errno : EIO));
    if (na && (result < 0 || result > 16384)) result = -EIO;
    if (result >= 0 && buffer) {
        if (size < (size_t)result) result = -ERANGE;
        else if (ntfs_attr_pread(na, 0, result, buffer) != result) result = -EIO;
    }
    if (na) ntfs_attr_close(na);
    int err = inode_put(ni, cached);
    UNLOCK(v); return err ? err : result;
}

static int xattr_name(const char *name, ntfschar **unicode)
{
    size_t len = strlen(name);
    if (!len || len > 127 || strchr(name, '/')) return -EINVAL;
    /* Extended-attribute names are byte-sensitive. The filename converter
       normalizes Unicode on macOS and would alias distinct NTFS streams. */
    CFStringRef text = CFStringCreateWithBytes(NULL, (const UInt8 *)name, len,
                                               kCFStringEncodingUTF8, false);
    if (!text) return -EILSEQ;
    CFIndex n = CFStringGetLength(text);
    *unicode = calloc((size_t)n + 1, sizeof(ntfschar));
    if (*unicode) {
        CFStringGetCharacters(text, CFRangeMake(0, n), (UniChar *)*unicode);
        for (CFIndex i = 0; i < n; ++i) (*unicode)[i] = cpu_to_le16((*unicode)[i]);
    }
    CFRelease(text);
    return *unicode ? (int)n : -ENOMEM;
}

int64_t fntfs_getxattr(fntfs_vol *v, uint64_t inum, const char *name,
                       void *buffer, size_t size)
{
    ntfschar *unicode = NULL;
    int n = xattr_name(name, &unicode);
    if (n < 0) return n;
    LOCK(v);
    bool cached;
    ntfs_inode *ni = inode_get(v, inum, &cached);
    ntfs_attr *na = ni ? ntfs_attr_open(ni, AT_DATA, unicode, n) : NULL;
    int64_t result = na ? na->data_size : -(errno == ENOENT ? ENOATTR : (errno ? errno : EIO));
    if (na && result < 0) result = -EIO;
    if (result > FNTFS_MAX_XATTR_SIZE) result = -E2BIG;
    if (result >= 0 && buffer) {
        if (size < (size_t)result) result = -ERANGE;
        else if (ntfs_attr_pread(na, 0, result, buffer) != result) result = -EIO;
    }
    if (na) ntfs_attr_close(na);
    int err = ni ? inode_put(ni, cached) : 0;
    free(unicode); UNLOCK(v); return err ? err : result;
}

int64_t fntfs_listxattr(fntfs_vol *v, uint64_t inum, void *buffer, size_t size)
{
    LOCK(v);
    bool cached;
    ntfs_inode *ni = inode_get(v, inum, &cached);
    if (!ni) { int e = -(errno ? errno : EIO); UNLOCK(v); return e; }
    ntfs_attr_search_ctx *ctx = ntfs_attr_get_search_ctx(ni, NULL);
    int64_t used = 0;
    if (!ctx) used = -(errno ? errno : EIO);
    while (ctx && !ntfs_attr_lookup(AT_DATA, NULL, 0, CASE_SENSITIVE, 0, NULL, 0, ctx)) {
        if (!ctx->attr->name_length) continue;
        char *name = NULL;
        name = literal_utf8((UInt8 *)ctx->attr + le16_to_cpu(ctx->attr->name_offset),
                            ctx->attr->name_length * 2);
        if (!name) {
            if (errno == ENOMEM) { used = -ENOMEM; break; }
            continue; /* Preserve streams whose names macOS cannot represent. */
        }
        int len = (int)strlen(name);
        if (len && len <= 127 && !strchr(name, '/')) {
            if (used + len + 1 > FNTFS_MAX_XATTR_SIZE) { free(name); used = -E2BIG; break; }
            if (buffer && (size_t)(used + len + 1) > size) { free(name); used = -ERANGE; break; }
            if (buffer) memcpy((char *)buffer + used, name, len + 1);
            used += len + 1;
        }
        free(name);
    }
    if (ctx && used >= 0 && errno != ENOENT) used = -(errno ? errno : EIO);
    if (ctx) ntfs_attr_put_search_ctx(ctx);
    int err = inode_put(ni, cached);
    UNLOCK(v); return err ? err : used;
}

static int stream_write(ntfs_attr *na, const void *value, size_t size)
{
    size_t done = 0;
    while (done < size) {
        s64 n = ntfs_attr_pwrite(na, done, size - done, (const char *)value + done);
        if (n <= 0) return -(errno ? errno : EIO);
        done += (size_t)n;
    }
    if (ntfs_attr_truncate(na, (s64)size) || ntfs_attr_pclose(na)) return -(errno ? errno : EIO);
    return 0;
}

int fntfs_setxattr(fntfs_vol *v, uint64_t inum, const char *name,
                    const void *value, size_t size, int policy)
{
    if (size > FNTFS_MAX_XATTR_SIZE) return -E2BIG;
    if (policy < FNTFS_XATTR_SET || policy > FNTFS_XATTR_DELETE || (size && !value)) return -EINVAL;
    ntfschar *unicode = NULL;
    int n = xattr_name(name, &unicode);
    if (n < 0) return n;
    LOCK(v);
    int err = 0;
    if (device_readonly(&v->devctx)) { err = -EROFS; goto unlock; }
    bool cached;
    ntfs_inode *ni = inode_get(v, inum, &cached);
    if (!ni) { err = -(errno ? errno : EIO); goto unlock; }
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, unicode, n);
    bool existed = na != NULL;
    if (!na && errno != ENOENT) { err = -(errno ? errno : EIO); goto close_inode; }
    if (existed && policy == FNTFS_XATTR_CREATE) { err = -EEXIST; goto close_attr; }
    if (!existed && (policy == FNTFS_XATTR_REPLACE || policy == FNTFS_XATTR_DELETE)) {
        err = -ENOATTR; goto close_attr;
    }
    if (policy == FNTFS_XATTR_DELETE) {
        if (ntfs_attr_rm(na)) err = -(errno ? errno : EIO);
    } else {
        size_t previous_size = existed ? (size_t)na->data_size : 0;
        if (previous_size > FNTFS_MAX_XATTR_SIZE) { err = -E2BIG; goto close_attr; }
        void *previous = previous_size ? malloc(previous_size) : NULL;
        if (previous_size && !previous) { err = -ENOMEM; goto close_attr; }
        if (previous_size && ntfs_attr_pread(na, 0, previous_size, previous) != (s64)previous_size) {
            free(previous); err = -EIO; goto close_attr;
        }
        if (!existed) {
            if (ntfs_attr_add(ni, AT_DATA, unicode, n, NULL, 0)) err = -(errno ? errno : EIO);
            else na = ntfs_attr_open(ni, AT_DATA, unicode, n);
            if (!na && !err) err = -(errno ? errno : EIO);
        }
        if (!err) err = stream_write(na, value, size);
        /* A transient failure must not truncate the previous value. A failed
           rollback is reported too; persistent device failure cannot be made
           transactional by this non-journaling bridge. */
        if (err && na) {
            if (existed) { if (stream_write(na, previous, previous_size)) err = -EIO; }
            else if (ntfs_attr_rm(na)) err = -EIO;
        }
        free(previous);
    }
    if (!err) {
        ni->flags |= FILE_ATTR_ARCHIVE;
        ntfs_inode_update_times(ni, NTFS_UPDATE_CTIME);
    }
close_attr:
    if (na) ntfs_attr_close(na);
close_inode: {
    int close_err = inode_put(ni, cached);
    if (!err) err = close_err;
}
unlock:
    free(unicode); UNLOCK(v); return err;
}

/* --- consistency check ---------------------------------------------------- */

bool fntfs_is_readonly(fntfs_vol *v)
{
    LOCK(v);
    bool result = device_readonly(&v->devctx);
    UNLOCK(v);
    return result;
}

int fntfs_io_error(fntfs_vol *v)
{
    LOCK(v);
    int result = v->devctx.terminal_error;
    UNLOCK(v);
    return result;
}
uint32_t fntfs_mount_state(fntfs_vol *v) { return v->mount_state; }

int fntfs_check_state(void *ctx, fntfs_pread_cb pread_cb, uint64_t dev_size,
                      uint32_t sector_size, uint32_t *state_out)
{
    *state_out = FNTFS_VSTATE_UNKNOWN;
    int err = 0;
    fntfs_vol *v = mount_impl(ctx, pread_cb, NULL, NULL, dev_size, sector_size,
                              true, false, 0, NULL, NULL, NULL, &err);
    if (!v) return -(err ? err : EIO);
    uint32_t state = inspect_state(v->vol);
    if (v->devctx.read_failed) state |= FNTFS_VSTATE_UNKNOWN;
    int rc = fntfs_unmount(v);
    *state_out = state;
    return rc;
}
