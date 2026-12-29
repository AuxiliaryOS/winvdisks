/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "writer-private.h"
#include "shrink-guard.h"
#ifdef WVD_SMALL_STEPS
#include <stdio.h>
#endif

static bool current(f2fs_tx*tx,uint32_t seg){
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++)if(tx->logs[i].segno==seg)return true;
	return false;
}

static bool reserved(const f2fs_tx*tx,uint32_t seg){
	return tx->reserved_segments&&seg<tx->v->segment_count_main&&
		(tx->reserved_segments[seg/8U]&(1U<<(seg%8U)))!=0;
}

int f2fs_tx_reserve_block(f2fs_tx*tx,uint32_t block){
	f2fs_volume*v;
	uint32_t seg;
	if(!tx||!(v=tx->v))return EINVAL;
	if(block<v->main_blkaddr||block>=v->block_count)return EINVAL;
	seg=(block-v->main_blkaddr)/F2FS_BLOCKS_PER_SEG;
	if(seg>=v->segment_count_main)return EINVAL;
	if(!tx->reserved_segments){
		size_t bytes=(v->segment_count_main+7U)/8U;
		if(!(tx->reserved_segments=zalloc(bytes)))return ENOMEM;
	}
	tx->reserved_segments[seg/8U]|=1U<<(seg%8U);
	return 0;
}

static int load_summary(f2fs_tx*tx,uint32_t block,f2fs_log*log,bool node){
	int r=f2fs_tx_read_block(tx,block,log->summary);
	if(r)return r;
	return log->summary[F2FS_SUM_TYPE]==(node?1U:0U)?0:EUCLEAN;
}

static int load_node_summary(f2fs_tx*tx,f2fs_log*log,unsigned type){
	f2fs_volume*v=tx->v;
	f2fs_sit_entry sit;
	uint8_t*raw;
	unsigned valid;
	int r;
	if((r=f2fs_sit_lookup(tx->super,log->segno,&sit)))return r;
	valid=sit.vblocks&F2FS_SIT_VBLOCKS_MASK;
	if(valid&&(sit.vblocks>>10)<F2FS_HOT_NODE)return EUCLEAN;
	memzero(log->summary,F2FS_BLOCK_SIZE);
	log->summary[F2FS_SUM_TYPE]=1;
	if(!valid)return 0;
	if(!(raw=malloc(F2FS_BLOCK_SIZE)))return ENOMEM;
	for(unsigned off=0;off<F2FS_BLOCKS_PER_SEG&&!r;off++){
		uint32_t nid;
		if(!f2fs_test_bit(off,sit.valid))continue;
		r=f2fs_tx_read_block(tx,v->main_blkaddr+log->segno*F2FS_BLOCKS_PER_SEG+off,raw);
		if(r)break;
		nid=optical_le32(raw+F2FS_NODE_FOOTER_OFFSET);
		if(!nid||nid>=v->max_nid){r=EUCLEAN;break;}
		uint8_t*sum=log->summary+off*F2FS_SUMMARY_SIZE;
		f2fs_put32(sum,nid);sum[4]=0;f2fs_put16(sum+5,0);
	}
	f2fs_free(raw,F2FS_BLOCK_SIZE);
	return r;
}

int f2fs_tx_load_logs(f2fs_tx*tx){
	f2fs_volume*v=tx->v;
	uint32_t start=v->cp_start+v->cp_pack_start;
	uint32_t footer=v->cp_start+v->cp_pack_total-1;
	bool compact=v->cp_flags&F2FS_CP_COMPACT_SUM;
	bool nodes=v->cp_flags&(F2FS_CP_UMOUNT|F2FS_CP_FASTBOOT);
	uint32_t data_end;
	int r;
	if(!tx->recovery&&!(v->cp_flags&F2FS_CP_UMOUNT))return EUCLEAN;
	if(v->cp_pack_total<=2U||v->cp_pack_total>F2FS_BLOCKS_PER_SEG||
		v->cp_pack_start>=v->cp_pack_total-1U)return EUCLEAN;
	data_end=footer-(nodes?3U:0U);
	if(data_end<=start)return EUCLEAN;
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++){
		bool node=i>=F2FS_HOT_NODE;
		unsigned idx=i%3;
		f2fs_log*log=&tx->logs[i];
		log->segno=optical_le32(tx->cp+(node?36:84)+4*idx);
		log->next=optical_le16(tx->cp+(node?68:116)+2*idx);
		if(tx->cp[176+i]>1)return ENOTSUP;
		if(log->segno>=v->segment_count_main||log->next>F2FS_BLOCKS_PER_SEG)return EUCLEAN;
		for(unsigned j=0;j<i;j++)if(log->segno==tx->logs[j].segno)return EUCLEAN;
		log->summary[F2FS_SUM_TYPE]=node;
	}
	if(!compact){
		if(data_end-start!=3U)return EUCLEAN;
		for(unsigned i=0;i<3;i++)
			if((r=load_summary(tx,start+i,&tx->logs[i],false)))return r;
	}else{
		uint8_t*buf=malloc(F2FS_BLOCK_SIZE);
		uint32_t page=start;
		unsigned at=2U*F2FS_SUM_JOURNAL_SIZE;
		if(!buf)return ENOMEM;
		r=f2fs_tx_read_block(tx,page,buf);
		for(unsigned i=0;!r&&i<3;i++){
			f2fs_log*log=&tx->logs[i];
			unsigned entries=tx->cp[176+i]?F2FS_BLOCKS_PER_SEG:log->next;
			for(unsigned j=0;j<entries;j++){
				if(at+F2FS_SUMMARY_SIZE>F2FS_SUM_TYPE){
					at=0;
					if(++page>=data_end){r=EUCLEAN;break;}
					if((r=f2fs_tx_read_block(tx,page,buf)))break;
				}
				memcpy(log->summary+j*F2FS_SUMMARY_SIZE,buf+at,F2FS_SUMMARY_SIZE);
				at+=F2FS_SUMMARY_SIZE;
			}
		}
		f2fs_free(buf,F2FS_BLOCK_SIZE);
		if(r)return r;
	}
	if(nodes){
		for(unsigned i=3;i<F2FS_LOG_COUNT;i++)
			if((r=load_summary(tx,footer-6+i,&tx->logs[i],true)))return r;
	}else{
		for(unsigned i=3;i<F2FS_LOG_COUNT;i++)
			if((r=load_node_summary(tx,&tx->logs[i],i)))return r;
	}
	return 0;
}

/* A partly used segment with this many free blocks is good enough: no need to look for a better one. */
#define SSR_ENOUGH (F2FS_BLOCKS_PER_SEG/8U)
/* With such a one of another type found, how much further one of the right type is looked for. */
#define SSR_LOOK 4096U

/*
 * May a log of this type go on in this free segment? Linux's cleaner takes the type of the section's first segment for all
 * of the section (do_garbage_collect()), so a section holds data or nodes, never both, and a section that is free is begun
 * at its first segment. Of a free section only where those may be taken.
 */
static int section_takes(f2fs_tx*tx,unsigned type,uint32_t seg,bool sections,bool*takes){
	uint32_t per=tx->v->segs_per_sec,first=seg/per*per;
	bool node=type>=F2FS_HOT_NODE,whole=true,first_node=node;
	*takes=false;
	for(uint32_t i=first;i<first+per;i++){
		f2fs_sit_entry entry;
		int r=f2fs_tx_get_sit(tx,i,&entry);
		if(r)return r;
		bool other=(entry.vblocks>>10)>=F2FS_HOT_NODE;
		if(i==first)first_node=other;
		if(!(entry.vblocks&F2FS_SIT_VBLOCKS_MASK)&&!current(tx,i))continue;
		whole=false;
		for(unsigned log=0;log<F2FS_LOG_COUNT;log++)if(tx->logs[log].segno==i)other=log>=F2FS_HOT_NODE;
		if(other!=node)return 0;
	}
	*takes=whole?sections&&seg==first:seg==first||first_node==node;
	return 0;
}

/* A segment without a block, now and in the checkpoint; of a free section only where those may be taken. */
static int free_segment(f2fs_tx*tx,unsigned type,uint32_t*found,bool sections){
	f2fs_log*log=&tx->logs[type];
	f2fs_volume*v=tx->v;
	uint32_t max=(tx->limit-v->main_blkaddr)/F2FS_BLOCKS_PER_SEG;
	uint32_t from=v->seek&&v->seek<max?v->seek:log->segno<max?log->segno:0;
	for(uint32_t i=0;i<max;i++){
		uint32_t seg=(uint32_t)(((uint64_t)from+i)%max);
		if(current(tx,seg)||reserved(tx,seg))continue;
		f2fs_sit_entry live,stable;
		int r=f2fs_tx_get_sit(tx,seg,&live);
		if(r)return r;
		if(live.vblocks&F2FS_SIT_VBLOCKS_MASK)continue;
		if((r=f2fs_tx_stable_sit(tx,seg,&stable)))return r;
		if(stable.vblocks&F2FS_SIT_VBLOCKS_MASK)continue;
		if(v->segs_per_sec>1U){
			bool takes;
			if((r=section_takes(tx,type,seg,sections,&takes)))return r;
			if(!takes)continue;
		}
		uint32_t base=v->main_blkaddr+seg*F2FS_BLOCKS_PER_SEG;
		if(tx->super->write_context){
			unsigned off=0;
			while(off<F2FS_BLOCKS_PER_SEG&&!f2fs_guard_old_live(tx->super,base+off))off++;
			if(off!=F2FS_BLOCKS_PER_SEG)continue;
		}
		*found=seg;
		return 0;
	}
	return ENOSPC;
}

/*
 * A segment in use with blocks that are free now and in the checkpoint, as Linux takes one when it has no free segment
 * (SSR): of the same type if there is one, else of the same kind, data or node. first: the first such block.
 */
static int partial_segment(f2fs_tx*tx,unsigned type,uint32_t*found,unsigned*first){
	f2fs_volume*v=tx->v;
	uint32_t max=(tx->limit-v->main_blkaddr)/F2FS_BLOCKS_PER_SEG;
	uint32_t from=v->ssr_seek<max?v->ssr_seek:0;
	unsigned best=0,best_count=0;
	for(uint32_t i=0;i<max;i++){
		uint32_t seg=(uint32_t)(((uint64_t)from+i)%max);
		if(best_count>=SSR_ENOUGH&&i>=SSR_LOOK)break;
		if(current(tx,seg)||reserved(tx,seg))continue;
		f2fs_sit_entry live,stable;
		int r=f2fs_tx_get_sit(tx,seg,&live);
		if(r)return r;
		unsigned valid=live.vblocks&F2FS_SIT_VBLOCKS_MASK,other=live.vblocks>>10;
		if(!valid||valid>=F2FS_BLOCKS_PER_SEG||(other>=F2FS_HOT_NODE)!=(type>=F2FS_HOT_NODE))continue;
		unsigned bonus=other==type?F2FS_BLOCKS_PER_SEG:0;
		if(F2FS_BLOCKS_PER_SEG-valid+bonus<=best)continue;
		if((r=f2fs_tx_stable_sit(tx,seg,&stable)))return r;
		unsigned count=0,at=F2FS_BLOCKS_PER_SEG;
		for(unsigned off=0;off<F2FS_BLOCKS_PER_SEG;off++){
			if(f2fs_test_bit(off,live.valid)||f2fs_test_bit(off,stable.valid)||
				f2fs_guard_old_live(tx->super,v->main_blkaddr+seg*F2FS_BLOCKS_PER_SEG+off))continue;
			if(!count++)at=off;
		}
		if(!count||count+bonus<=best)continue;
		best=count+bonus;
		best_count=count;
		*found=seg;
		*first=at;
		if(bonus&&count>=SSR_ENOUGH)break;
	}
	return best?0:ENOSPC;
}

/*
 * The gaps of the segment that the log is in: blocks of it that earlier commits have given up. The only place left on the
 * smallest volumes, and going on there takes nothing that is free. first: the first of them.
 */
static int own_gaps(f2fs_tx*tx,unsigned type,unsigned*first){
	f2fs_volume*v=tx->v;
	uint32_t seg=tx->logs[type].segno;
	f2fs_sit_entry live,stable;
	if(reserved(tx,seg)||seg>=(tx->limit-v->main_blkaddr)/F2FS_BLOCKS_PER_SEG)return ENOSPC;
	int r=f2fs_tx_get_sit(tx,seg,&live);
	if(r||(r=f2fs_tx_stable_sit(tx,seg,&stable)))return r;
	for(unsigned off=0;off<F2FS_BLOCKS_PER_SEG;off++){
		if(f2fs_test_bit(off,live.valid)||f2fs_test_bit(off,stable.valid)||
			f2fs_guard_old_live(tx->super,v->main_blkaddr+seg*F2FS_BLOCKS_PER_SEG+off))continue;
		*first=off;
		return 0;
	}
	return ENOSPC;
}

/*
 * The log goes on in seg: a free segment from its start (LFS), or a partly used one in its gaps (SSR), with the summaries
 * of the blocks that are there. The summaries of the segment that it leaves go to the summary area.
 */
static int move_log(f2fs_tx*tx,unsigned type,uint32_t seg,bool ssr,unsigned first){
	f2fs_log*log=&tx->logs[type];
	f2fs_volume*v=tx->v;
	uint32_t addr=v->ssa_blkaddr+log->segno;
	f2fs_write_page*p=f2fs_tx_page(tx,F2FS_TX_SSA,addr,true);
	if(!p)return ENOMEM;
	p->address=addr;
	memcpy(p->raw,log->summary,F2FS_BLOCK_SIZE);
	f2fs_sit_entry entry;
	int r=f2fs_tx_get_sit(tx,log->segno,&entry);
	if(r)return r;
	/* The segment that is left is free if it has no block; the new one was, unless it is partly used. */
	uint32_t free_segs=optical_le32(tx->cp+32)+(seg!=log->segno&&!(entry.vblocks&F2FS_SIT_VBLOCKS_MASK));
	if(!ssr){
		if(!free_segs)return EUCLEAN;
		free_segs--;
	}
	f2fs_put32(tx->cp+32,free_segs);
	log->segno=seg;
	log->next=first;
	tx->cp[176+type]=ssr;
	memzero(log->summary,F2FS_BLOCK_SIZE);
	if(ssr){
		/* This transaction may have left the segment itself. Only the entries: the journals are the log's own. */
		addr=v->ssa_blkaddr+seg;
		p=f2fs_tx_page(tx,F2FS_TX_SSA,addr,false);
		uint8_t*old=malloc(F2FS_BLOCK_SIZE);
		if(!old)return ENOMEM;
		if(p)memcpy(old,p->raw,F2FS_BLOCK_SIZE);
		else r=f2fs_tx_read_block(tx,addr,old);
		if(!r&&old[F2FS_SUM_TYPE]!=(type>=F2FS_HOT_NODE))r=EUCLEAN;
		if(!r)memcpy(log->summary,old,F2FS_SUM_JOURNAL);
		f2fs_free(old,F2FS_BLOCK_SIZE);
		if(r)return r;
		v->ssr_seek=seg;
		if((r=f2fs_tx_get_sit(tx,seg,&entry)))return r;
		entry.vblocks=(uint16_t)((type<<10)+(entry.vblocks&F2FS_SIT_VBLOCKS_MASK));
	}else{
		v->seek=seg;
		entry=(f2fs_sit_entry){.vblocks=(uint16_t)(type<<10)};
	}
	log->summary[F2FS_SUM_TYPE]=type>=F2FS_HOT_NODE;
	return f2fs_tx_set_sit(tx,seg,&entry);
}

/*
 * The free segments that are Linux's: the writer never takes one of them, so that whatever it leaves behind, at any write,
 * Linux can mount, write its first checkpoint and clean. As Linux counts it (fs/f2fs):
 * - reserved_segments() is rsvd_segment_count of the checkpoint (build_sm_info()), reserved_sections() that in sections;
 *   mkfs.f2fs has the room for the cleaner and one segment for each of the six logs in it.
 * - has_not_enough_free_secs() has f2fs_gc() run while free_sections() <= reserved_sections() + what the dirty node and
 *   dentry pages need (__get_secs_required()): a section each, begun. That is more than rsvd_segment_count, so it counts.
 * - get_new_segment() without a free section: f2fs_bug_on(), and the checkpoint stops.
 * What Linux (6.6) can take between a mount and the first section that its cleaner has freed, with no gap of the kind to
 * write into (get_ssr_segment() looks for gaps of the same kind, data or node, only, and need_new_seg() takes a free one):
 *   3  f2fs_recover_fsync_data() ends in f2fs_allocate_new_segments(): a new one for each data log, before any cleaning
 *   3  the three node logs, each when it is full
 *   2  what f2fs_gc() moves out of the first victim: a data and a node log
 *   1  the dirty nodes and dentries that pile up before f2fs_balance_fs() cleans (has_enough_free_secs())
 * that is 9 sections; 8 are the least that rsvd_segment_count counts for and 2 come on top, so 10 or more are kept. A
 * section for pinned files is not part of it: f2fs_allocate_pinning_section() is asked for by a program, and may fail.
 * Below this, writes go into the gaps of used segments (SSR), and where there is none, there is no space. What adds to the
 * volume stops FREEING_KEEPS above it: those are for removing and cutting files, which write nodes, too.
 */
#define FREEING_KEEPS 2U
uint32_t f2fs_reserve(const f2fs_volume*v,const uint8_t*cp){
#ifdef WVD_SMALL_STEPS
	/* For the host test only: how close to none Linux can be left, and a volume as older versions of this writer left it. */
	const char*test=getenv("WVD_TEST_RESERVE");
	if(test)return (uint32_t)atoi(test);
#endif
	return MAX(optical_le32(cp+24),8U*v->segs_per_sec)+2U*v->segs_per_sec;
}

/* Free segments as Linux can use them: those of sections that are free as a whole. */
int f2fs_tx_free_room(f2fs_tx*tx,uint32_t*room){
	f2fs_volume*v=tx->v;
	*room=optical_le32(tx->cp+32);
	if(v->segs_per_sec==1U)return 0;
	*room=0;
	for(uint32_t first=0;first+v->segs_per_sec<=v->segment_count_main;first+=v->segs_per_sec){
		uint32_t i=0;
		for(;i<v->segs_per_sec;i++){
			f2fs_sit_entry entry;
			int r=f2fs_tx_get_sit(tx,first+i,&entry);
			if(r)return r;
			if((entry.vblocks&F2FS_SIT_VBLOCKS_MASK)||current(tx,first+i))break;
		}
		if(i==v->segs_per_sec)*room+=v->segs_per_sec;
	}
	return 0;
}

/* What has to stay free where something is added; none only in the host test. */
static uint32_t growth_keeps(const f2fs_tx*tx){
	uint32_t keep=f2fs_reserve(tx->v,tx->cp);
	return keep?keep+FREEING_KEEPS*tx->v->segs_per_sec:0;
}

/* Free segments while there are more than Linux's, then the gaps of used ones. */
static int rotate(f2fs_tx*tx,unsigned type){
	uint32_t seg=0,room=0;
	unsigned first=0;
	int r=f2fs_tx_free_room(tx,&room);
	if(r)return r;
	/* A segment of a free section takes the whole of it out of what is free; a scattered one costs nothing. */
	r=room>=growth_keeps(tx)+tx->v->segs_per_sec?free_segment(tx,type,&seg,true):
		tx->v->segs_per_sec>1U?free_segment(tx,type,&seg,false):ENOSPC;
	if(!r)return move_log(tx,type,seg,false,0);
	if(r!=ENOSPC)return r;
	r=partial_segment(tx,type,&seg,&first);
	if(!r)return move_log(tx,type,seg,true,first);
	if(r!=ENOSPC)return r;
	r=own_gaps(tx,type,&first);
	if(!r)return move_log(tx,type,tx->logs[type].segno,true,first);
	if(r!=ENOSPC||!tx->freeing)return r;
	/* One that the old checkpoint has as free; what has to be left is looked at when this commits. */
	r=free_segment(tx,type,&seg,true);
	return r?r:move_log(tx,type,seg,false,0);
}

/*
 * Linux sees only what a checkpoint has made valid, so what counts is what is free after the commit (a segment without a
 * valid block is free at the next mount). A transaction that gives blocks up leaves no fewer free sections than the
 * reserve, or than there were before. One that adds below the reserve leaves the logs that a removal writes with room:
 * what was made has to be removable.
 */
#define REMOVAL_NODES 64U
#define REMOVAL_DATA 8U

/* The blocks that can be written without taking from what is free: in the gaps, as they will be after the commit. */
static int gaps(f2fs_tx*tx,uint32_t*data,uint32_t*node){
	f2fs_volume*v=tx->v;
	*data=*node=0;
	for(uint32_t seg=0;seg<v->segment_count_main&&(*data<REMOVAL_DATA||*node<REMOVAL_NODES);seg++){
		f2fs_sit_entry entry;
		if(current(tx,seg))continue;
		int r=f2fs_tx_get_sit(tx,seg,&entry);
		if(r)return r;
		unsigned valid=entry.vblocks&F2FS_SIT_VBLOCKS_MASK;
		if(!valid){
			bool for_data=false,for_node=false;	/* a free segment of a section in use */
			if(v->segs_per_sec>1U&&((r=section_takes(tx,F2FS_HOT_DATA,seg,false,&for_data))||
				(r=section_takes(tx,F2FS_HOT_NODE,seg,false,&for_node))))return r;
			if(for_data)*data+=F2FS_BLOCKS_PER_SEG;
			if(for_node)*node+=F2FS_BLOCKS_PER_SEG;
		}else if((entry.vblocks>>10)<F2FS_HOT_NODE)*data+=F2FS_BLOCKS_PER_SEG-valid;
		else *node+=F2FS_BLOCKS_PER_SEG-valid;
	}
	return 0;
}

/*
 * What the six logs can still take where they are, as it will be after the commit. A new volume of the smallest size has
 * no used segment but those, and no free one above the reserve.
 */
static int logs_have_room(f2fs_tx*tx,bool*data,bool*node){
	*data=*node=true;
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++){
		f2fs_log*log=&tx->logs[i];
		f2fs_sit_entry entry;
		int r=f2fs_tx_get_sit(tx,log->segno,&entry);
		if(r)return r;
		/* What it gave up behind it, too: see own_gaps(). */
		unsigned count=F2FS_BLOCKS_PER_SEG-(entry.vblocks&F2FS_SIT_VBLOCKS_MASK);
		if(i>=F2FS_HOT_NODE&&count<REMOVAL_NODES)*node=false;
		if(i<F2FS_HOT_NODE&&count<REMOVAL_DATA)*data=false;
	}
	return 0;
}

int f2fs_tx_check_room(f2fs_tx*tx){
	uint32_t room=0;
	bool data_logs,node_logs;
	bool adds=optical_le64(tx->cp+16U)>tx->v->valid_block_count;
	if(!tx->freeing&&!adds)return 0;
	int r=f2fs_tx_free_room(tx,&room);
	if(r)return r;
	if(tx->freeing)return room>=MIN(tx->room_before,f2fs_reserve(tx->v,tx->cp))?0:ENOSPC;
	/* Above the reserve a removal may take a free segment; at it and below, it needs room in the logs or gaps. */
	if(!growth_keeps(tx)||room>f2fs_reserve(tx->v,tx->cp))return 0;
	if((r=logs_have_room(tx,&data_logs,&node_logs)))return r;
	if(data_logs&&node_logs)return 0;
	uint32_t data,node;
	if((r=gaps(tx,&data,&node)))return r;
	return (data_logs||data>=REMOVAL_DATA)&&(node_logs||node>=REMOVAL_NODES)?0:ENOSPC;
}

#ifdef WVD_SMALL_STEPS
/*
 * For the host test only: every segment with a valid block has a summary of its section's type, as Linux compares it.
 * It runs before a commit and looks at the current logs, too, whose summaries are in memory; "types" of f2fs_help.py
 * looks at an image and leaves those out, as their summaries are in the checkpoint.
 */
int f2fs_tx_check_types(f2fs_tx*tx){
	f2fs_volume*v=tx->v;
	uint8_t*page=malloc(F2FS_BLOCK_SIZE);
	int r=0;
	if(!page)return ENOMEM;
	for(uint32_t seg=0;!r&&seg<v->segment_count_main;seg++){
		f2fs_sit_entry entry;
		if((r=f2fs_tx_get_sit(tx,seg,&entry)))break;
		if(!(entry.vblocks&F2FS_SIT_VBLOCKS_MASK))continue;
		f2fs_sit_entry first;	/* do_garbage_collect() takes the type of this one for the whole section */
		if((r=f2fs_tx_get_sit(tx,seg/v->segs_per_sec*v->segs_per_sec,&first)))break;
		unsigned node=(first.vblocks>>10)>=F2FS_HOT_NODE,log=F2FS_LOG_COUNT,footer;
		for(unsigned i=0;i<F2FS_LOG_COUNT;i++)if(tx->logs[i].segno==seg)log=i;
		const char*from="a log";
		if(log<F2FS_LOG_COUNT)footer=tx->logs[log].summary[F2FS_SUM_TYPE];
		else{
			f2fs_write_page*p=f2fs_tx_page(tx,F2FS_TX_SSA,v->ssa_blkaddr+seg,false);
			from=p?"written now":"on the disk";
			if(p)footer=p->raw[F2FS_SUM_TYPE];
			else if(!(r=f2fs_tx_read_block(tx,v->ssa_blkaddr+seg,page)))footer=page[F2FS_SUM_TYPE];
			else break;
		}
		if(footer!=node){
			fprintf(stderr,"types: before a commit (freeing %d): section %u, first segment %u of type %u; segment %u of type %u "
				"with %u blocks, summary %u (%s)\n",tx->freeing,seg/v->segs_per_sec,seg/v->segs_per_sec*v->segs_per_sec,
				first.vblocks>>10,seg,entry.vblocks>>10,entry.vblocks&F2FS_SIT_VBLOCKS_MASK,footer,from);
			r=EUCLEAN;
		}
	}
	free(page);
	return r;
}
#endif

int f2fs_tx_rotate_logs(f2fs_tx*tx){
	if(!tx)return EINVAL;
	uint32_t limit=(tx->limit-tx->v->main_blkaddr)/F2FS_BLOCKS_PER_SEG;
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++)if(tx->logs[i].segno>=limit){
		int r=rotate(tx,i);
		if(r)return tx->error=r;
	}
	return 0;
}

int f2fs_tx_rotate_recovery(f2fs_tx*tx){
	if(!tx)return EINVAL;
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++){
		f2fs_log*log=&tx->logs[i];
		if(reserved(tx,log->segno)||log->next==F2FS_BLOCKS_PER_SEG){
			int r=rotate(tx,i);
			if(r)return r;
		}
	}
	return 0;
}

int f2fs_tx_allocate(f2fs_tx*tx,const f2fs_block_owner*owner,uint32_t*address){
	f2fs_volume*v=tx->v;
	unsigned type=owner->log;
	if(type>=F2FS_LOG_COUNT)return EINVAL;
	f2fs_log*log=&tx->logs[type];
	uint32_t max=(tx->limit-tx->v->main_blkaddr)/F2FS_BLOCKS_PER_SEG;
	uint64_t count=optical_le64(tx->cp+16);
	uint64_t usable=optical_le64(tx->cp+8);
	if(tx->v->root_reserved&&task_current()&&task_current()->euid)
		usable-=MIN(usable,tx->v->root_reserved);
	if(count>=usable)return ENOSPC;
	int r;
	while(log->next<F2FS_BLOCKS_PER_SEG&&f2fs_guard_old_live(tx->super,v->main_blkaddr+log->segno*F2FS_BLOCKS_PER_SEG+log->next))
		log->next++;
	if(log->segno>=max||log->next==F2FS_BLOCKS_PER_SEG||reserved(tx,log->segno))
		if((r=rotate(tx,type)))return r;
	f2fs_sit_entry entry;
	if((r=f2fs_tx_get_sit(tx,log->segno,&entry)))return r;
	f2fs_sit_entry stable;
	if((r=f2fs_tx_stable_sit(tx,log->segno,&stable)))return r;
	if(f2fs_test_bit(log->next,stable.valid))return EUCLEAN;
	if(f2fs_test_bit(log->next,entry.valid))return EUCLEAN;
	/*
	 * The type of a segment that a log fills in its gaps is the log's from the first block on, as in Linux, which may
	 * checkpoint in between. Data and nodes are never mixed.
	 */
	if((entry.vblocks&F2FS_SIT_VBLOCKS_MASK)&&(entry.vblocks>>10>=F2FS_HOT_NODE)!=(type>=F2FS_HOT_NODE))return EUCLEAN;
	entry.vblocks=(type<<10)+1+(entry.vblocks&F2FS_SIT_VBLOCKS_MASK);
	entry.valid[log->next/8]|=0x80U>>(log->next%8);
	if((r=f2fs_tx_set_sit(tx,log->segno,&entry)))return r;
	uint8_t*s=log->summary+log->next*F2FS_SUMMARY_SIZE;
	f2fs_put32(s,owner->nid);s[4]=owner->version;f2fs_put16(s+5,owner->slot);
	*address=tx->v->main_blkaddr+log->segno*F2FS_BLOCKS_PER_SEG+log->next++;
	while(log->next<F2FS_BLOCKS_PER_SEG&&(f2fs_test_bit(log->next,entry.valid)||
		f2fs_test_bit(log->next,stable.valid)||
		f2fs_guard_old_live(tx->super,v->main_blkaddr+log->segno*F2FS_BLOCKS_PER_SEG+log->next)))log->next++;
	f2fs_put64(tx->cp+16,count+1);
	return log->next==F2FS_BLOCKS_PER_SEG?rotate(tx,type):0;
}

int f2fs_tx_invalidate(f2fs_tx*tx,uint32_t address){
	f2fs_volume*v=tx->v;
	if(address<v->main_blkaddr||address>=v->block_count)return EUCLEAN;
	uint32_t index=address-v->main_blkaddr,seg=index/F2FS_BLOCKS_PER_SEG;
	unsigned off=index%F2FS_BLOCKS_PER_SEG;
	f2fs_sit_entry entry;
	int r=f2fs_tx_get_sit(tx,seg,&entry);
	if(r)return r;
	if(!f2fs_test_bit(off,entry.valid)||!optical_le64(tx->cp+16))return EUCLEAN;
	entry.valid[off/8]&=~(0x80U>>(off%8));
	entry.vblocks--;
	if((r=f2fs_tx_set_sit(tx,seg,&entry)))return r;
	f2fs_put64(tx->cp+16,optical_le64(tx->cp+16)-1);
	if(!(entry.vblocks&F2FS_SIT_VBLOCKS_MASK)&&!current(tx,seg))
		f2fs_put32(tx->cp+32,optical_le32(tx->cp+32)+1);
	return 0;
}
