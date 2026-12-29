/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "writer-private.h"
#include <kernel/fs/f2fs-namespace.h>
#include <kernel/time/timer.h>

int f2fs_ino_write(optical_super*super,uint32_t ino,uint64_t start,const void*data,size_t len){
	if(!len)return 0;
	f2fs_make_room(super,len);
	f2fs_tx*tx;
	int r=f2fs_tx_begin(super,0,&tx);
	if(r)return r;
	uint8_t*raw,*page=NULL;
	f2fs_inode_crypt_ref*ref=NULL;
	blk_crypto_key key={0};
	if((r=f2fs_tx_node(tx,ino,&raw)))goto abort;
	if(!S_ISREG(optical_le16(raw))){r=EINVAL;goto abort;}
	if((r=f2fs_prepare_contents(tx->super,tx,raw,ino,&ref,&key)))goto abort;
	tx->crypt=ref;
	if(optical_le32(raw+80)&F2FS_COMPR_FL){r=EOPNOTSUPP;goto abort;}
	uint64_t size=optical_le64(raw+16),end=(uint64_t)start+len;
	if((end-1)/F2FS_BLOCK_SIZE>UINT32_MAX){r=EFBIG;goto abort;}
	if(!(page=malloc(F2FS_BLOCK_SIZE))){r=ENOMEM;goto abort;}
	if(raw[3]&F2FS_INLINE_DATA){
		unsigned extra=(raw[3]&F2FS_EXTRA_ATTR)?optical_le16(raw+360):0;
		unsigned xattr=tx->v->feature&F2FS_FEATURE_FLEXIBLE_INLINE_XATTR?
			(extra?optical_le16(raw+362):0):(raw[3]&F2FS_INLINE_XATTR?50U:0);
		if(extra>36||extra%4||extra/4+xattr+1>=F2FS_DEF_ADDRS_PER_INODE){r=EUCLEAN;goto abort;}
		uint8_t*inline_data=raw+F2FS_INODE_ADDR_OFFSET+extra+4;
		size_t capacity=(F2FS_DEF_ADDRS_PER_INODE-extra/4-xattr-1)*4;
		if(size>capacity){r=EUCLEAN;goto abort;}
		if(end<=capacity){
			if((uint64_t)start>size)memzero(inline_data+size,start-size);
			memcpy(inline_data+start,data,len);
			raw[3]|=8; /* DATA_EXIST */
			goto update;
		}
		memzero(page,F2FS_BLOCK_SIZE);memcpy(page,inline_data,size);
		memzero(inline_data,capacity);raw[3]&=~(F2FS_INLINE_DATA|8U);
		if(size&&(r=f2fs_tx_write_data(tx,ino,0,NULL,page)))goto abort;
	}
	/* What the last block holds past the end must read as zeros once skipped. */
	if((uint64_t)start>size&&size%F2FS_BLOCK_SIZE){
		unsigned logical=size/F2FS_BLOCK_SIZE,end=size%F2FS_BLOCK_SIZE;
		bio_crypt_ctx ctx;
		if(ref&&(r=f2fs_contents_ctx(ref->info,&key,logical,&ctx)))goto abort;
		if((r=f2fs_tx_read_data(tx,ino,logical,ref?&ctx:NULL,page)))goto abort;
		for(unsigned i=end;i<F2FS_BLOCK_SIZE;i++)if(page[i]){
			memzero(page+end,F2FS_BLOCK_SIZE-end);
			if((r=f2fs_tx_write_data(tx,ino,logical,ref?&ctx:NULL,page)))goto abort;
			break;
		}
	}
	for(size_t written=0;written<len;){
		uint64_t at=start+written;
		unsigned logical=at/F2FS_BLOCK_SIZE,inside=at%F2FS_BLOCK_SIZE;
		size_t count=MIN(len-written,F2FS_BLOCK_SIZE-inside);
		bio_crypt_ctx ctx;
		if(ref&&(r=f2fs_contents_ctx(ref->info,&key,logical,&ctx)))goto abort;
		if(count<F2FS_BLOCK_SIZE&&(r=f2fs_tx_read_data(tx,ino,logical,ref?&ctx:NULL,page)))goto abort;
		memcpy(page+inside,(const uint8_t*)data+written,count);
		if((r=f2fs_tx_write_data(tx,ino,logical,ref?&ctx:NULL,page)))goto abort;
		written+=count;
	}
update:
	f2fs_put64(raw+16,MAX(size,end));
	struct timespec now;
	if(!kernel_clock_gettime(CLOCK_REALTIME,&now)){
		f2fs_put64(raw+40,now.tv_sec);f2fs_put64(raw+48,now.tv_sec);
		f2fs_put32(raw+60,now.tv_nsec);f2fs_put32(raw+64,now.tv_nsec);
	}
	f2fs_free(page,F2FS_BLOCK_SIZE);
	f2fs_wipe(&key,sizeof(key));
	r=f2fs_tx_commit(tx);
	return r;
abort:
	f2fs_wipe(&key,sizeof(key));
	f2fs_free(page,F2FS_BLOCK_SIZE);
	f2fs_tx_abort(tx);
	return r;
}

int f2fs_ino_reclaim(optical_super*super,uint32_t ino){
	f2fs_tx*tx;
	int r=f2fs_tx_begin_reclaim(super,&tx);
	if(r)return r;
	bool orphan=false;
	for(size_t i=0;i<tx->v->orphan_count;i++)if(tx->v->orphans[i]==ino)orphan=true;
	if(!orphan){
		f2fs_tx_abort(tx);
		return 0;
	}
	if((r=f2fs_tx_remove_inode(tx,ino))||(r=f2fs_tx_orphan(tx,ino,false))){
		f2fs_tx_abort(tx);
		log_warn("cannot free unlinked inode %u: %s",ino,strerror(r));
		return r;
	}
	return f2fs_tx_commit(tx);
}

/*
 * One transaction of freeing an orphan: up to so many direct nodes of a large file from its end, and with the last of them
 * the inode and the orphan entry. *more: some of it is left, and it is still an orphan.
 */
int f2fs_ino_reclaim_step(optical_super*super,uint32_t ino,unsigned nodes,bool*more){
	f2fs_tx*tx;
	uint8_t*raw;
	*more=false;
	int r=f2fs_tx_begin_reclaim(super,&tx);
	if(r)return r;
	bool orphan=false;
	for(size_t i=0;i<tx->v->orphan_count;i++)if(tx->v->orphans[i]==ino)orphan=true;
	if(!orphan){
		f2fs_tx_abort(tx);
		return 0;
	}
	r=f2fs_tx_node(tx,ino,&raw);
	if(!r&&S_ISREG(optical_le16(raw)))r=f2fs_tx_trim_inode(tx,ino,nodes,more);
	if(!r&&!*more&&!(r=f2fs_tx_remove_inode(tx,ino)))r=f2fs_tx_orphan(tx,ino,false);
	if(r){
		f2fs_tx_abort(tx);
		return r;
	}
	return f2fs_tx_commit(tx);
}

/* The size of a file whose blocks can be freed from the end, a step at a time; 0 for everything else. */
int f2fs_ino_trimmable(optical_super*super,uint32_t ino,uint64_t*size){
	f2fs_tx*tx;
	uint8_t*raw;
	int r=f2fs_tx_begin(super,0,&tx);
	if(r)return r;
	*size=0;
	if(!(r=f2fs_tx_node(tx,ino,&raw))&&S_ISREG(optical_le16(raw))&&!(raw[3]&F2FS_INLINE_DATA)&&
		!(optical_le32(raw+80)&F2FS_COMPR_FL))*size=optical_le64(raw+16);
	f2fs_tx_abort(tx);
	return r;
}

int f2fs_tx_fill(f2fs_tx*tx,uint32_t ino,uint32_t first,uint32_t count,bool holes,uint32_t*filled);

/* To the end of the block that the file ends in, there may be anything. */
static int zero_tail(f2fs_tx*tx,uint32_t ino,uint64_t size){
	unsigned inside=size%F2FS_BLOCK_SIZE;
	uint32_t block;
	uint8_t*page;
	int r;
	if(!inside||(r=f2fs_tx_data_block(tx,ino,size/F2FS_BLOCK_SIZE,&block)))return inside?r:0;
	if(!block||block==F2FS_NEW_ADDR)return 0;
	if(!(page=malloc(F2FS_BLOCK_SIZE)))return ENOMEM;
	if(!(r=f2fs_tx_stable_block(tx,block))&&!(r=f2fs_tx_read_block(tx,block,page))){
		memzero(page+inside,F2FS_BLOCK_SIZE-inside);
		r=f2fs_tx_submit_block(tx,block,page);
	}
	f2fs_free(page,F2FS_BLOCK_SIZE);
	return r;
}

/* One step of growing: size is not far from the present one. */
static int grow_to(optical_super*super,uint32_t ino,uint64_t size){
	f2fs_tx*tx;
	uint8_t*raw;
	uint64_t old;
	int r=f2fs_tx_begin(super,0,&tx);
	if(r)return r;
	if((r=f2fs_tx_node(tx,ino,&raw)))goto abort;
	if(!S_ISREG(optical_le16(raw))){r=EINVAL;goto abort;}
	if(raw[2]&4U){r=ENOKEY;goto abort;}
	if(optical_le32(raw+80)&F2FS_COMPR_FL){r=EOPNOTSUPP;goto abort;}
	old=optical_le64(raw+16);
	if(raw[3]&F2FS_INLINE_DATA){
		unsigned extra=(raw[3]&F2FS_EXTRA_ATTR)?optical_le16(raw+360):0;
		unsigned xattr=tx->v->feature&F2FS_FEATURE_FLEXIBLE_INLINE_XATTR?
			(extra?optical_le16(raw+362):0):(raw[3]&F2FS_INLINE_XATTR?50U:0);
		if(extra>36||extra%4||extra/4+xattr+1>=F2FS_DEF_ADDRS_PER_INODE){r=EUCLEAN;goto abort;}
		uint8_t*inline_data=raw+F2FS_INODE_ADDR_OFFSET+extra+4;
		size_t capacity=(F2FS_DEF_ADDRS_PER_INODE-extra/4-xattr-1)*4;
		uint8_t*first;
		if(old>capacity){r=EUCLEAN;goto abort;}
		if(!(first=zalloc(F2FS_BLOCK_SIZE))){r=ENOMEM;goto abort;}
		memcpy(first,inline_data,old);
		memzero(inline_data,capacity);raw[3]&=~(F2FS_INLINE_DATA|8U);
		if(old)r=f2fs_tx_write_data(tx,ino,0,NULL,first);
		f2fs_free(first,F2FS_BLOCK_SIZE);
		if(r)goto abort;
	}else if((r=zero_tail(tx,ino,old)))goto abort;
	uint32_t have=(uint32_t)((old+F2FS_BLOCK_SIZE-1)/F2FS_BLOCK_SIZE),want=(uint32_t)((size+F2FS_BLOCK_SIZE-1)/F2FS_BLOCK_SIZE);
	if(want>have&&(r=f2fs_tx_fill(tx,ino,have,want-have,false,NULL)))goto abort;
	f2fs_put64(raw+16,size);
	struct timespec now;
	if(!kernel_clock_gettime(CLOCK_REALTIME,&now)){
		f2fs_put64(raw+40,now.tv_sec);f2fs_put64(raw+48,now.tv_sec);
		f2fs_put32(raw+60,now.tv_nsec);f2fs_put32(raw+64,now.tv_nsec);
	}
	f2fs_tx_refresh_inode_checksum(tx,raw);
	return f2fs_tx_commit(tx);
abort:
	f2fs_tx_abort(tx);
	return r;
}

/*
 * Blocks with zeros for the holes and the reserved places of a file in [offset, offset+length), which is inside it; what is
 * written there stays as it is. A step is a transaction of its own: the zeros are on the disk before anything points to them.
 */
int f2fs_ino_fill(optical_super*super,uint32_t ino,uint64_t offset,uint64_t length){
	const uint32_t step=(128U<<20)/F2FS_BLOCK_SIZE;
	if(!length)return 0;
	if((offset+length-1)/F2FS_BLOCK_SIZE>=UINT32_MAX-1U)return EFBIG;
	uint32_t at=offset/F2FS_BLOCK_SIZE,end=(offset+length-1)/F2FS_BLOCK_SIZE+1;
	while(at<end){
		uint32_t count=MIN(step,end-at),filled=0;
		f2fs_tx*tx;
		uint8_t*raw;
		f2fs_make_room(super,(size_t)count*F2FS_BLOCK_SIZE);
		int r=f2fs_tx_begin(super,0,&tx);
		if(r)return r;
		if(!(r=f2fs_tx_node(tx,ino,&raw))){
			if(!S_ISREG(optical_le16(raw)))r=EINVAL;
			else if((raw[2]&4U)||(raw[3]&F2FS_INLINE_DATA)||(optical_le32(raw+80)&F2FS_COMPR_FL))r=ENOTSUP;
		}
		if(!r)r=f2fs_tx_fill(tx,ino,at,count,true,&filled);
		if(r||!filled){
			f2fs_tx_abort(tx);
		}else r=f2fs_tx_commit(tx);
		if(r)return r;
		at+=count;
	}
	return 0;
}

int f2fs_ino_size(optical_super*super,uint32_t ino,uint64_t*size){
	f2fs_tx*tx;
	uint8_t*raw;
	int r=f2fs_tx_begin(super,0,&tx);
	if(r)return r;
	if(!(r=f2fs_tx_node(tx,ino,&raw)))*size=optical_le64(raw+16);
	f2fs_tx_abort(tx);
	return r;
}

int f2fs_ino_grow(optical_super*super,uint32_t ino,uint64_t size){
	const uint64_t step=128U<<20;
	for(;;){
		uint64_t old=0;
		int r=f2fs_ino_size(super,ino,&old);
		if(r)return r;
		if(size<=old)return size<old?EINVAL:0;
		if((size-1)/F2FS_BLOCK_SIZE>=UINT32_MAX)return EFBIG;
		uint64_t next=MIN(size,(old/step+1)*step);
		f2fs_make_room(super,next-old);
		if((r=grow_to(super,ino,next)))return r;
	}
}
