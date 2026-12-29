/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Changing the size of a volume is left out. */
#include "writer-private.h"
#include "resize.h"
#include "shrink-guard.h"

int f2fs_guard_write(optical_super*super,uint32_t block,const void*page){
	return blk_write_owner(super->disk,(sector_t)block*(F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE),page,F2FS_BLOCK_SIZE,super);
}
int f2fs_guard_refresh(optical_super*super,bool publish_super){(void)super,(void)publish_super;return 0;}
bool f2fs_guard_old_live(optical_super*super,uint32_t block){(void)super,(void)block;return false;}
int f2fs_tx_resize_pack(f2fs_tx*tx){(void)tx;return ENOTSUP;}
/* The two superblocks differ: left to fsck.f2fs. */
int f2fs_shrink_replay(optical_super*super,const uint8_t*old,const uint8_t*a,const uint8_t*b,uint8_t*out){(void)super,(void)old,(void)a,(void)b,(void)out;return EUCLEAN;}
int f2fs_compressed_read(optical_node*node,uint64_t offset,void*data,size_t length){(void)node,(void)offset,(void)data,(void)length;return ENOTSUP;}
