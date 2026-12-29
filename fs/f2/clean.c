/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "writer-private.h"
#ifdef WVD_SMALL_STEPS
#include <stdio.h>
#include <kernel/time/timer.h>
#endif

/*
 * A log goes on only in a segment without a live block, and every commit
 * leaves stale blocks behind. The segments with the fewest live blocks are
 * emptied while there are still free ones to copy into.
 */
#define CLEAN_PASSES 16U
#define CLEAN_VICTIMS 32U
#define CLEAN_MAX_LIVE (F2FS_BLOCKS_PER_SEG/8U*7U)

typedef struct clean_victim{
	uint32_t seg;
	unsigned live;
}clean_victim;

int f2fs_tx_evacuate(f2fs_tx*tx,uint32_t seg){
	f2fs_sit_entry entry;
	int r=f2fs_tx_stable_sit(tx,seg,&entry);
	if(r||!(entry.vblocks&F2FS_SIT_VBLOCKS_MASK))return r;
	uint32_t base=tx->v->main_blkaddr+seg*F2FS_BLOCKS_PER_SEG;
	/* First look at all of them, then move. */
	for(unsigned move=0;move<2U;move++)for(unsigned off=0;off<F2FS_BLOCKS_PER_SEG;off++){
		f2fs_block_owner owner;
		if(!f2fs_test_bit(off,entry.valid))continue;
		r=f2fs_tx_owner(tx,base+off,&owner);
		/* Moving data can already have moved a node in this segment. */
		if(r==ENOENT)continue;
		if(r)return r;
		if((unsigned)owner.log>=F2FS_LOG_COUNT)return EUCLEAN;
		/* Preserve ciphertext without requiring the file key. */
		r=owner.pinned||owner.encrypted_data?ETXTBSY:move?f2fs_tx_relocate_raw(tx,base+off,&owner):0;
		/* Pinned since the first look: some of them were moved, and none of that may be committed. */
		if(r)return move&&r==ETXTBSY?EBUSY:r;
	}
	return 0;
}

static bool in_log(const f2fs_tx*tx,uint32_t seg){
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++)if(tx->logs[i].segno==seg)return true;
	return false;
}

/* The segments with the fewest live blocks, in that order. */
static int choose(f2fs_tx*tx,const uint8_t*skip,clean_victim*victims,unsigned*found){
	unsigned count=0;
	for(uint32_t seg=0;seg<tx->v->segment_count_main;seg++){
		f2fs_sit_entry entry;
		if(in_log(tx,seg)||f2fs_test_bit(seg,skip))continue;
		int r=f2fs_tx_stable_sit(tx,seg,&entry);
		if(r)return r;
		unsigned live=entry.vblocks&F2FS_SIT_VBLOCKS_MASK,at=count;
		if(!live||live>CLEAN_MAX_LIVE)continue;
		while(at&&victims[at-1].live>live)at--;
		if(at==CLEAN_VICTIMS)continue;
		if(count<CLEAN_VICTIMS)count++;
		for(unsigned i=count-1;i>at;i--)victims[i]=victims[i-1];
		victims[at]=(clean_victim){.seg=seg,.live=live};
	}
	*found=count;
	return 0;
}

/* Empty segments with together at most one segment of live blocks. */
static int clean_pass(optical_super*super,uint8_t*skip){
	clean_victim victims[CLEAN_VICTIMS];
	unsigned count=0,live=0;
	f2fs_tx*tx;
	f2fs_volume*v=f2fs_volume_of(super);
	/* It gives segments up: it may copy into a free one as long as no fewer are free afterwards. */
	bool freeing=v->freeing;
	v->freeing=true;
	int r=f2fs_tx_begin(super,0,&tx);
	v->freeing=freeing;
	if(r)return r;
	if(!(r=choose(tx,skip,victims,&count))&&!count)r=ENOSPC;
	for(unsigned i=0;!r&&i<count;i++){
		if(live&&live+victims[i].live>F2FS_BLOCKS_PER_SEG)break;
		if(in_log(tx,victims[i].seg))continue;
		/* Nothing is moved into the gaps of what is being emptied. */
		if((r=f2fs_tx_reserve_block(tx,v->main_blkaddr+victims[i].seg*F2FS_BLOCKS_PER_SEG)))break;
		r=f2fs_tx_evacuate(tx,victims[i].seg);
		if(r==ETXTBSY){
			/* A pinned file keeps its blocks: go on without this segment. */
			skip[victims[i].seg/8U]|=0x80U>>(victims[i].seg%8U);
			r=0;
		}else if(r==ENOSPC){
			/* No room for what is in this one, nodes perhaps: others may be fine. What was begun is dropped. */
			skip[victims[i].seg/8U]|=0x80U>>(victims[i].seg%8U);
			f2fs_tx_abort(tx);
			return 0;
		}else live+=victims[i].live;
	}
	if(!r&&live)return f2fs_tx_commit(tx);
	f2fs_tx_abort(tx);
	return r;
}

/* With large sections, free segments that are scattered are of no use: whole free sections are what counts. */
static uint32_t free_now(optical_super*super){
	f2fs_volume*v=f2fs_volume_of(super);
	uint32_t room=v->free_segment_count;
	f2fs_tx*tx;
	if(v->segs_per_sec==1U||f2fs_tx_begin(super,0,&tx))return room;
	if(f2fs_tx_free_room(tx,&room))room=0;
	f2fs_tx_abort(tx);
	return room;
}

void f2fs_make_room(optical_super*super,size_t bytes){
	f2fs_volume*v=f2fs_volume_of(super);
	/* A guarded shrink plans its own moves. */
	if(!v||!v->write_claim||super->write_context)return;
	uint64_t wanted=MAX(MIN(v->segment_count_main/16U,(uint32_t)F2FS_LOG_COUNT),2U)+
		bytes/((uint64_t)F2FS_BLOCKS_PER_SEG*F2FS_BLOCK_SIZE);
	/* Where Linux's free segments are not all there, they are what is made first. */
	/* Above what growth stops at (f2fs_tx_check_room), so that it is tried before there is "no space". */
	wanted=MAX(wanted,(uint64_t)f2fs_reserve(v,v->cp)+3U*v->segs_per_sec+
		bytes/((uint64_t)F2FS_BLOCKS_PER_SEG*F2FS_BLOCK_SIZE));
	/*
	 * A run that gained nothing is not repeated until something has changed: a segment taken or freed, a segment's worth of
	 * blocks given up, or more asked for. Else every operation on a full volume would look at all of it.
	 */
	if(v->cleaned.set&&v->free_segment_count==v->cleaned.free&&bytes<=v->cleaned.bytes&&
		v->valid_block_count+F2FS_BLOCKS_PER_SEG>v->cleaned.valid)return;
	/* A hint only: each pass looks again under write_lock. */
	uint32_t start=free_now(super);
	if(start>wanted)return;
	uint8_t*skip=zalloc((v->segment_count_main+7U)/8U);
	if(!skip)return;
	unsigned passes=0;
	int r=0;
#ifdef WVD_SMALL_STEPS
	/* For the host test only: what a call did, how long it took, and why it ended. */
	struct timespec from,to;
	kernel_clock_gettime(CLOCK_MONOTONIC,&from);
#endif
	while(passes<CLEAN_PASSES&&free_now(super)<=wanted){
		passes++;
		if((r=clean_pass(super,skip)))break;
	}
#ifdef WVD_SMALL_STEPS
	if(getenv("WVD_TEST_TRACE")){
		kernel_clock_gettime(CLOCK_MONOTONIC,&to);
		fprintf(stderr,"clean: %u passes, %u -> %u free of %u wanted, %ld us, ended: %s\n",passes,start,free_now(super),
			(unsigned)wanted,(long)((to.tv_sec-from.tv_sec)*1000000+(to.tv_nsec-from.tv_nsec)/1000),
			r==ENOSPC?"no victim":r?strerror(r):passes==CLEAN_PASSES?"the limit of passes":"enough");
	}
#endif
	free(skip);
	v->cleaned.set=free_now(super)<=start;
	v->cleaned.free=v->free_segment_count;
	v->cleaned.valid=v->valid_block_count;
	v->cleaned.bytes=bytes;
}
