/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * What the file systems of AuxOS need from its kernel, on top of a wvd_source. No keys here: files with contents or names
 * encrypted by fscrypt answer ENOKEY.
 */
#ifndef WVD_SHIM_H
#define WVD_SHIM_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include "wvd.h"
#define HAVE_list
#define HAVE_size_t
#define HAVE_uint64_t
#define HAVE_bool
#include <list.h>
#include <hashmap.h>
#include <avltree.h>

#ifndef ENOKEY
#define ENOKEY 126
#endif
#ifndef EUCLEAN
#define EUCLEAN 117
#endif
#define header_func static inline
#define FILE_NAME_MAX 256
#define BLOCK_SECTOR_SIZE 512U
#define zalloc(n) calloc(1, n)
#define memzero(p, n) memset(p, 0, n)
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif
#define FMT_U64 "llu"
#define FMT_U32 "%u"
#define MS_RDONLY 1u
#ifdef WVD_TRACE
#include <stdio.h>
#define RET(r) do { int trace_ = (r); if (trace_ == EIO || trace_ == EUCLEAN || trace_ == ENOTSUP) fprintf(stderr, "%s:%d %s: %d\n", __FILE__, __LINE__, __func__, trace_); return trace_; } while (0)
#else
#define RET(r) return (r)
#endif
#define ERET(r) do { errno = (r); return -1; } while (0)
#define EPRET(r) do { errno = (r); return NULL; } while (0)
#define weak_func
#define force_inline inline __attribute__((always_inline))
#define hot_func
#ifndef likely
#define likely(x) (x)
#define unlikely(x) (x)
#endif
#define has_bit(v, b) (((v) & (b)) == (b))
#define FMT_S64 "%lld"
#define FMT_X64 "%#llx"
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define PAGE_SIZE_BITS 12
typedef struct timespec timespec;
int kernel_clock_gettime(int clock, struct timespec *t);
uint32_t crc32_update(uint32_t crc, const void *p, size_t len);
struct wvd_task { unsigned euid, egid; };
static inline struct wvd_task *task_current(void) { return NULL; }
enum { FILE_DT_UNKNOWN = 0, FILE_DT_FIFO = 1, FILE_DT_CHR = 2, FILE_DT_DIR = 4, FILE_DT_BLK = 6, FILE_DT_REG = 8, FILE_DT_LNK = 10,
       FILE_DT_SOCK = 12 };
#define PERM_MODE_BITS 07777
#define FIEMAP_EXTENT_UNKNOWN 2u
#define FIEMAP_EXTENT_ENCODED 8u
#define FIEMAP_EXTENT_UNWRITTEN 0x800u
#define FIEMAP_EXTENT_DATA_ENCRYPTED 0x80u
#define FIEMAP_EXTENT_NOT_ALIGNED 0x100u
#define FIEMAP_EXTENT_DATA_INLINE 0x200u
static inline bool cmdline_none(void) { return false; }
#define __maybe_unused __attribute__((unused))

typedef uint64_t sector_t;
typedef struct gendisk gendisk;
struct block_ops { int (*flush)(gendisk *d); };
typedef struct queue_limits { unsigned max_segments, max_segment_size, max_sectors, max_hw_sectors, logical_block_size; } queue_limits;
typedef struct request_queue { queue_limits limits; } request_queue;
struct gendisk {
    wvd_source *src;
    request_queue *queue;
    bool read_only, write_caching;
    uint64_t capacity;                  /* in sectors of 512 bytes */
    unsigned logical_block_size, dev;
    char name[32];
    const struct block_ops *ops;
    uint64_t reads, writes, flushes;    /* for tests */
    bool (*pinned)(void *ctx, uint64_t ino);    /* this file stays where it is */
    void *pinned_ctx;
    uint64_t own;                       /* but this one may change now */
    uint8_t *zeros;                     /* for blk_zero */
};
#define blk_disk_read_only(d) ((d)->read_only)
#define blk_disk_media_generation(d) 1u
#define blk_disk_media_present(d) true
#define blk_disk_sequence(d) 1u
#define blk_flush_supported(d) true
#define blk_claim_range_shared(d, holder, start, count) 0
#define blk_convert_range(...) 0
#define blk_release_shared(...) ((void)0)
#define blk_release_holder(...) ((void)0)
#define blk_release(...) ((void)0)
/* No buffer cache: without one ext4 reads and writes the disk itself. */
struct buffer_writeback {
    gendisk *disk;
    uint64_t diskseq;
    bool synchronous, closing, shutdown;
    const bool *read_only;
    void (*release_event)(void *context);
    void *release_context;
};
#define bdev_has_buffers(d) false
#define sync_mapping_buffers(wb) 0
#define buffer_discard_dirty(wb) 0
#define buffer_writeback_destroy(wb) ((void)0)
#define buffer_writeback_init_limit(wb, d, lock, holder, gen, limit) ((void)(limit), 0)
static inline int buffer_parse_mount_options(const char *o, char *out, size_t cap, unsigned *limit)
{
    strncpy(out, o, cap - 1);
    out[cap - 1] = 0;
    *limit = 0;
    return 0;
}
static inline int buffer_shutdown_result(struct buffer_writeback *wb, int error, bool *finished) { (void)wb; *finished = true; return error; }
#define mbuf_read(...) EIO
#define mbuf_write(...) EIO
typedef struct wvd_mutex { int held; } mutex;
int wvd_mutex_init(mutex *m);
#define mutex_init(m, name) wvd_mutex_init(m)
int mutex_lock(mutex *m);
int mutex_lock_uninterruptible(mutex *m);
void mutex_unlock(mutex *m);

typedef enum bio_op { BIO_READ, BIO_WRITE } bio_op;
typedef struct bio_vec { void *data; unsigned len, offset; } bio_vec;
struct blk_crypto_key { unsigned mode, data_unit_size_bits, data_unit_size; };
typedef struct blk_crypto_key blk_crypto_key;
#define BLK_CRYPTO_DUN_ARRAY_SIZE 4
typedef struct bio_crypt_ctx {
    const blk_crypto_key *bc_key;
    uint64_t bc_dun[BLK_CRYPTO_DUN_ARRAY_SIZE];
    bool software;
    const void *fscrypt_inode;
} bio_crypt_ctx;
#define BIO_CRYPT_SKIP_DEFAULT_KEY 1u
typedef struct bio {
    gendisk *disk;
    sector_t sector;
    bio_vec *vecs;
    unsigned vec_count;
    size_t bytes;
    bio_op op;
    void *holder;
    bio_crypt_ctx *crypt_ctx;
    unsigned crypt_flags;
} bio;
int submit_bio_wait(bio *b);
void blk_crypto_dun_increment(uint64_t dun[BLK_CRYPTO_DUN_ARRAY_SIZE], unsigned inc);
bool gendisk_ino_is_extent_pinned(gendisk *d, uint32_t ino);

int blk_read(gendisk *d, sector_t at, void *p, size_t len);
int blk_read_raw(gendisk *d, sector_t at, void *p, size_t len);
int blk_write_raw(gendisk *d, sector_t at, const void *p, size_t len, void *owner);
int blk_write_owner(gendisk *d, sector_t at, const void *p, size_t len, void *owner);
int blk_flush(gendisk *d);
int blk_zero(gendisk *d, sector_t at, uint64_t len);
void crypto_memzero(void *p, size_t len);
bool crypto_memneq(const void *a, const void *b, size_t len);

typedef struct file file;
typedef struct filesystem filesystem;
typedef enum file_type { FILE_NORMAL, FILE_FOLDER, FILE_SYMLINK, FILE_CHAR, FILE_BLOCK, FILE_PIPE, FILE_SOCKET } file_type;
typedef unsigned file_flag;
typedef struct file_times {
    int64_t access;
    uint64_t access_nsec;
    int64_t modify;
    uint64_t modify_nsec;
    int64_t change;
    uint64_t change_nsec;
} file_times;
typedef struct file_dirent_info { uint64_t ino; file_type type; } file_dirent_info;
struct perm_acl;
typedef struct file_perm { uid_t uid; gid_t gid; mode_t mode; struct perm_acl *acl; bool owned; } file_perm;
#define FILE_PERM_OWNER 1u
#define FILE_PERM_GROUP 2u
#define FILE_PERM_MODE 4u
#define FILE_PERM_ACL 8u
typedef struct perm_cred { uint32_t uid; } perm_cred;
#define perm_cred_current(c) ((c)->uid = 0)
#define file_rename_target_check_cred(...) 0
typedef struct fs_volume_metadata fs_volume_metadata;
typedef struct file_metadata file_metadata;
#define filesystem_release_retry(...) ((void)0)
#define filesystem_write_gate_check(fs) 0
#define filesystem_write_required(fs) false
#define filesystem_writeback_failed(...) ((void)0)
#define filesystem_mount(...) ENOTSUP
#define FILE_RENAME_NOREPLACE 1u
#define FILE_RENAME_EXCHANGE 2u
#define PAGE_SIZE 4096u
#define ARRAYLEN ARRAY_SIZE
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
typedef struct fs_driver { const char *name; } fs_driver;
struct file {
    void *userdata;
    file_type type;
    filesystem *fs;
    file *parent;
    char name[FILE_NAME_MAX];
    mode_t mode;
    uint64_t ino, size;
    file_flag flags;
    int refcnt;
    void *f_mapping;
    file *alias_of;
    bool mapping_truncate_done;
};
#define file_io_offset(fo, pos) (*(pos))
#define file_io_advance(fo, pos, n) (*(pos) += (off_t)(n))
#define filemap_truncate_lock(m) 0
#define filemap_truncate_unlock(m) ((void)0)
#define filemap_truncate_locked(...) 0
#define filemap_write_end_range(...) ((void)0)
#define filemap_write_end_locked(...) ((void)0)
struct filesystem {
    void *userdata;
    gendisk *source;
    char mount_options[256], source_name[32], name[32];
    unsigned mount_flags, request_flags, fixed_flags, dev;
    bool probe_only, write_gate_required, anonymous, poisoned;
    fs_driver *drv;
    int f_writeback;
};
struct address_space { void *private; };
struct address_space_operations { int none; };
enum { FILE_READ = 1, FILE_WRITE = 2, FILE_CREATE = 4, FILE_DIR = 8, FILE_ACCESS = 3, FILE_EXCL = 16, FILE_TRUNC = 32 };
#define filemap_init(...) ((void)0)
#define filemap_destroy(...) ((void)0)
#define filemap_invalidate(...) 0
#define writeback_global_clean(wb) 0
file *file_new_child(file *parent, const char *name, file_type type);
file *file_ref(file *fo);
void file_unref(file *fo);
typedef struct perm_acl perm_acl;
typedef struct fiemap_ctx { uint64_t start; bool stop; int error; } fiemap_ctx;
int vfs_fiemap_emit(fiemap_ctx *c, uint64_t logical, uint64_t physical, uint64_t len, uint32_t flags);
int fs_disk_acl_parse(const void *data, size_t size, perm_acl **out);
int perm_acl_parse(const void *data, size_t size, perm_acl **out);
mode_t perm_acl_mode(const perm_acl *acl);
void perm_acl_put(perm_acl *acl);
struct statfs;
struct inode;
typedef struct fs_resize_info { uint64_t blocks, mapped_blocks, generation, granularity; uint8_t identity[16]; } fs_resize_info;
#define log_error(...) wvd_shim_log(__VA_ARGS__)
#define log_warn(...) wvd_shim_log(__VA_ARGS__)
#define log_info(...) ((void)0)
#define log_debug(...) ((void)0)
void wvd_shim_log(const char *fmt, ...);
#endif
