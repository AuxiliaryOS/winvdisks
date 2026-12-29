/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The calls of shim.h on a wvd_source. The locks do nothing: a volume is used by one thread at a time. */
#include "shim.h"
#ifndef WVD_KERNEL
#include <stdio.h>
#include <stdarg.h>
#endif
#include <kernel/fs/fscrypt.h>
#include "f2/optical.h"

int wvd_mutex_init(mutex *m) { m->held = 0; return 0; }
int mutex_lock(mutex *m) { if (m->held) abort(); m->held = 1; return 0; }
int mutex_lock_uninterruptible(mutex *m) { return mutex_lock(m); }
void mutex_unlock(mutex *m) { if (!m->held) abort(); m->held = 0; }

static int error(int r) { return r == WVD_OK ? 0 : r == WVD_ENOMEM ? ENOMEM : r == WVD_EROFS ? EROFS : r == WVD_ENOSPC ? ENOSPC : EIO; }

int blk_read(gendisk *d, sector_t at, void *p, size_t len)
{
    d->reads += len / 4096;
    if (at > d->src->size / 512 || len > d->src->size - at * 512)
        return EIO;
    return error(d->src->read(d->src, at * 512, p, len));
}

int blk_read_raw(gendisk *d, sector_t at, void *p, size_t len) { return blk_read(d, at, p, len); }

int blk_write_raw(gendisk *d, sector_t at, const void *p, size_t len, void *owner)
{
    (void)owner;
    d->writes += len / 4096;
    if (d->read_only || !d->src->write)
        return EROFS;
    if (at > d->src->size / 512 || len > d->src->size - at * 512)
        return EIO;
    return error(d->src->write(d->src, at * 512, p, len));
}

int blk_write_owner(gendisk *d, sector_t at, const void *p, size_t len, void *owner) { return blk_write_raw(d, at, p, len, owner); }
int blk_flush(gendisk *d) { d->flushes++; return d->src->flush ? error(d->src->flush(d->src)) : 0; }
int submit_bio_wait(bio *b) { (void)b; return ENOKEY; }         /* only for contents with a key */
void blk_crypto_dun_increment(uint64_t dun[BLK_CRYPTO_DUN_ARRAY_SIZE], unsigned inc) { dun[0] += inc; }
bool gendisk_ino_is_extent_pinned(gendisk *d, uint32_t ino) { return d->pinned && ino != d->own && d->pinned(d->pinned_ctx, ino); }

#define ZEROS (1u << 20)
int blk_zero(gendisk *d, sector_t at, uint64_t len)
{
    int r = 0;

    if (!d->zeros && !(d->zeros = zalloc(ZEROS)))
        return ENOMEM;
    while (!r && len) {
        size_t n = (size_t)MIN(len, (uint64_t)ZEROS);

        r = blk_write_raw(d, at, d->zeros, n, NULL);
        at += n / 512;
        len -= n;
    }
    return r;
}

void crypto_memzero(void *p, size_t len) { memset(p, 0, len); }
bool crypto_memneq(const void *a, const void *b, size_t len) { return memcmp(a, b, len); }
#ifndef WVD_KERNEL                     /* else see km/km.c */
int kernel_clock_gettime(int clock, struct timespec *t) { return clock_gettime(clock, t); }
#endif

uint32_t crc32_update(uint32_t crc, const void *data, size_t len)
{
    /* For four bits at a time. A constant: volumes are used by several threads. */
    static const uint32_t t[16] = {
        0x00000000, 0x1DB71064, 0x3B6E20C8, 0x26D930AC, 0x76DC4190, 0x6B6B51F4, 0x4DB26158, 0x5005713C,
        0xEDB88320, 0xF00F9344, 0xD6D6A3E8, 0xCB61B38C, 0x9B64C2B0, 0x86D3D2D4, 0xA00AE278, 0xBDBDF21C
    };
    const uint8_t *p = data;

    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        crc = crc >> 4 ^ t[crc & 15];
        crc = crc >> 4 ^ t[crc & 15];
    }
    return ~crc;
}

#ifndef WVD_KERNEL
void wvd_shim_log(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
#endif

int vfs_fiemap_emit(fiemap_ctx *c, uint64_t l, uint64_t p, uint64_t n, uint32_t f) { (void)c, (void)l, (void)p, (void)n, (void)f; return ENOTSUP; }
/* Access control lists are kept as they are, and not used. */
int fs_disk_acl_parse(const void *data, size_t size, perm_acl **out) { (void)data, (void)size; *out = NULL; return 0; }
int perm_acl_parse(const void *data, size_t size, perm_acl **out) { (void)data, (void)size, (void)out; return ENOTSUP; }
mode_t perm_acl_mode(const perm_acl *acl) { (void)acl; return 0; }
void perm_acl_put(perm_acl *acl) { (void)acl; }

/* No keys */
void fscrypt_keyring_destroy(fscrypt_keyring *r) { r->keys = NULL; }
bool fscrypt_keyring_contains(const fscrypt_keyring *r, const uint8_t id[16]) { (void)r, (void)id; return false; }
void fscrypt_keyring_move(fscrypt_keyring *to, fscrypt_keyring *from) { (void)to, (void)from; }
int fscrypt_keyring_add(fscrypt_keyring *r, const void *raw, size_t n, const uint8_t e[16], uint8_t id[16]) { (void)r, (void)raw, (void)n, (void)e, (void)id; return ENOTSUP; }
int fscrypt_keyring_add_hw_wrapped(fscrypt_keyring *r, const void *raw, size_t n, const blk_crypto_key *k, const uint8_t e[16], uint8_t id[16]) { (void)k; return fscrypt_keyring_add(r, raw, n, e, id); }
int fscrypt_keyring_remove(fscrypt_keyring *r, const uint8_t id[16]) { (void)r, (void)id; return ENOKEY; }
int fscrypt_context_decode(const void *d, size_t n, fscrypt_context_info *c) { (void)d, (void)n, (void)c; return ENOTSUP; }
int fscrypt_context_encode(const fscrypt_context_info *c, void *o, size_t n) { (void)c, (void)o, (void)n; return ENOTSUP; }
int fscrypt_policy_supported(const fscrypt_policy_info *p, const fscrypt_policy_geometry *g) { (void)p, (void)g; return ENOTSUP; }
int fscrypt_software_policy_supported(const fscrypt_policy_info *p, const fscrypt_policy_geometry *g) { return fscrypt_policy_supported(p, g); }
bool fscrypt_policies_equal(const fscrypt_policy_info *a, const fscrypt_policy_info *b) { return !memcmp(a, b, sizeof(*a)); }
int fscrypt_inode_setup(const fscrypt_keyring *r, const fscrypt_context_info *c, uint64_t ino, const uint8_t u[16], const fscrypt_policy_geometry *g, bool contents, fscrypt_inode_info **o) { (void)r, (void)c, (void)ino, (void)u, (void)g, (void)contents; *o = NULL; return ENOKEY; }
void fscrypt_inode_destroy(fscrypt_inode_info *i) { (void)i; }
const blk_crypto_key *fscrypt_inode_hw_key(const fscrypt_inode_info *i) { (void)i; return NULL; }
int fscrypt_prepare_new_inode(const fscrypt_keyring *r, const fscrypt_policy_info *p, const uint8_t n[16], fscrypt_context_info *c) { (void)r, (void)p, (void)n, (void)c; return ENOKEY; }
int fscrypt_generate_iv(const fscrypt_inode_info *i, uint64_t x, uint8_t iv[16]) { (void)i, (void)x, (void)iv; return ENOKEY; }
int fscrypt_get_dun(const fscrypt_inode_info *i, uint64_t x, uint64_t *d) { (void)i, (void)x, (void)d; return ENOKEY; }
int fscrypt_crypt_data_unit(const fscrypt_inode_info *i, uint64_t x, void *d, size_t n, bool e) { (void)i, (void)x, (void)d, (void)n, (void)e; return ENOKEY; }
int fscrypt_prepare_blk_key(const fscrypt_inode_info *i, blk_crypto_key *k) { (void)i, (void)k; return ENOKEY; }
int fscrypt_fname_encrypted_size(const fscrypt_policy_info *p, size_t n, size_t m, size_t *e) { (void)p, (void)n, (void)m, (void)e; return ENOKEY; }
int fscrypt_fname_encrypt(const fscrypt_inode_info *i, const void *p, size_t n, void *c, size_t cap, size_t *e) { (void)i, (void)p, (void)n, (void)c, (void)cap, (void)e; return ENOKEY; }
int fscrypt_fname_decrypt(const fscrypt_inode_info *i, const void *c, size_t n, void *p, size_t cap, size_t *e) { (void)i, (void)p, (void)n, (void)c, (void)cap, (void)e; return ENOKEY; }
int fscrypt_fname_siphash(const fscrypt_inode_info *i, const void *n, size_t l, uint64_t *h) { (void)i, (void)n, (void)l, (void)h; return ENOKEY; }
int fscrypt_fname_to_nokey(const void *c, size_t n, uint32_t h, uint32_t m, char *o, size_t cap) { (void)c, (void)n, (void)h, (void)m, (void)o, (void)cap; return ENOKEY; }
int fscrypt_fname_from_nokey(const char *n, size_t l, fscrypt_nokey_name *o) { (void)n, (void)l, (void)o; return ENOKEY; }
int fscrypt_fname_match_nokey(const fscrypt_nokey_name *n, const void *c, size_t l, bool *m) { (void)n, (void)c, (void)l, (void)m; return ENOKEY; }

/* From kernel/fs/optical, without its page cache */
int optical_check_media(optical_super *s) { return s && s->disk ? 0 : EINVAL; }

int optical_read(optical_super *s, uint64_t offset, void *data, size_t len)
{
    if (!s || (!data && len))
        return EINVAL;
    if (offset > s->bytes || len > s->bytes - offset)
        return EIO;
    return error(s->disk->src->read(s->disk->src, offset, data, len));
}
