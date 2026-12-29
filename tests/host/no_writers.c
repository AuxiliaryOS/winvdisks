/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The host test on Windows is without the writers of fs/, whose C the compiler of Visual Studio does not know: no volume can be
 * changed there. The tests of the writers run on Linux, with build.sh.
 */
#include "../../core/wvd_int.h"
#include "../../core/wvd_volume.h"
#include "../../core/wvd_fs.h"

int wvd_f2fs_fold(const uint8_t *name, size_t len, bool strict, uint8_t out[255], size_t *used)
{
    (void)name, (void)len, (void)strict, (void)out, (void)used;
    return WVD_EUNSUPP;                 /* names that ignore case are then compared as far as ASCII goes */
}

int wvd_volume_open(wvd_source *dev, const char *fs, const wvd_volume_options *opts, wvd_volume **out)
{
    (void)dev, (void)fs, (void)opts;
    *out = NULL;
    return WVD_EROFS;
}

int wvd_volume_close(wvd_volume *v) { (void)v; return WVD_EROFS; }
int wvd_volume_create(wvd_volume *v, const char *path, bool folder) { (void)v, (void)path, (void)folder; return WVD_EROFS; }
int wvd_volume_grow(wvd_volume *v, const char *path, uint64_t size) { (void)v, (void)path, (void)size; return WVD_EROFS; }
int wvd_volume_fill(wvd_volume *v, const char *path, uint64_t offset, uint64_t length) { (void)v, (void)path, (void)offset, (void)length; return WVD_EROFS; }
int wvd_volume_shrink(wvd_volume *v, const char *path, uint64_t size) { (void)v, (void)path, (void)size; return WVD_EROFS; }
int wvd_volume_remove(wvd_volume *v, const char *path) { (void)v, (void)path; return WVD_EROFS; }
int wvd_volume_rename(wvd_volume *v, const char *from, const char *to) { (void)v, (void)from, (void)to; return WVD_EROFS; }
