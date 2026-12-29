/* SPDX-License-Identifier: GPL-2.0-or-later */
/* From metadata.c */
#include"ext4.h"
#include <kernel/time/timer.h>



typedef enum ext_timestamp_offset{
	EXT_INODE_ATIME=8,
	EXT_INODE_CTIME=12,
	EXT_INODE_MTIME=16,
	EXT_INODE_EXTRA_SIZE=128,
	EXT_INODE_CTIME_EXTRA=132,
	EXT_INODE_MTIME_EXTRA=136,
	EXT_INODE_ATIME_EXTRA=140,
	EXT_INODE_BTIME=144,
	EXT_INODE_BTIME_EXTRA=148,
}ext_timestamp_offset;

static bool field_fits(ext_super*sb,const uint8_t*raw,unsigned offset){
	unsigned extra;
	if(offset<EXT_GOOD_OLD_INODE_SIZE)return offset+4<=sb->inode_size;
	if(sb->inode_size<EXT_INODE_EXTRA_SIZE+2)return false;
	extra=ext_get_le16(raw+EXT_INODE_EXTRA_SIZE);
	return offset+4<=sb->inode_size&&offset+4<=EXT_GOOD_OLD_INODE_SIZE+extra;
}

static int decode_time(ext_super*sb,const uint8_t*raw,unsigned base,unsigned extra,int64_t*seconds,uint64_t*nanoseconds){
	uint32_t bits=0;
	*seconds=(int32_t)ext_get_le32(raw+base);
	if(field_fits(sb,raw,extra))bits=ext_get_le32(raw+extra);
	*seconds+=(int64_t)(bits&3)<<32;
	*nanoseconds=bits>>2;
	if(*nanoseconds>=1000000000)RET(EIO);
	return 0;
}

static int check_time(ext_super*sb,const uint8_t*raw,unsigned base,unsigned extra,int64_t seconds){
	int64_t maximum=INT32_MAX;
	if(!field_fits(sb,raw,base))RET(ENOTSUP);
	if(field_fits(sb,raw,extra))maximum+=(int64_t)3<<32;
	if(seconds<INT32_MIN||seconds>maximum)RET(EOVERFLOW);
	return 0;
}

static void encode_time(ext_super*sb,uint8_t*raw,unsigned base,unsigned extra,int64_t seconds,uint64_t nanoseconds){
	uint32_t epoch=(uint32_t)((seconds-(int32_t)seconds)>>32)&3;
	ext_put_le32(raw+base,(uint32_t)seconds);
	if(field_fits(sb,raw,extra))ext_put_le32(raw+extra,epoch|((uint32_t)nanoseconds<<2));
}

int ext_inode_times_load(ext_node*node,const uint8_t*raw){
	ext_super*sb=node?node->sb:NULL;
	uint64_t nanoseconds;
	int r;
	if(unlikely(!sb||!raw))RET(EINVAL);
	if((r=decode_time(sb,raw,EXT_INODE_ATIME,EXT_INODE_ATIME_EXTRA,
		&node->atime,&nanoseconds))!=0)RET(r);
	node->atime_nsec=(uint32_t)nanoseconds;
	if((r=decode_time(sb,raw,EXT_INODE_MTIME,EXT_INODE_MTIME_EXTRA,
		&node->mtime,&nanoseconds))!=0)RET(r);
	node->mtime_nsec=(uint32_t)nanoseconds;
	if((r=decode_time(sb,raw,EXT_INODE_CTIME,EXT_INODE_CTIME_EXTRA,
		&node->ctime,&nanoseconds))!=0)RET(r);
	node->ctime_nsec=(uint32_t)nanoseconds;
	node->has_btime=field_fits(sb,raw,EXT_INODE_BTIME);
	if(!node->has_btime)return 0;
	if((r=decode_time(sb,raw,EXT_INODE_BTIME,EXT_INODE_BTIME_EXTRA,
		&node->btime,&nanoseconds))!=0)RET(r);
	node->btime_nsec=(uint32_t)nanoseconds;
	return 0;
}

void ext_inode_times_store(const ext_node*node,uint8_t*raw){
	ext_super*sb=node?node->sb:NULL;
	if(!sb||!raw)return;
	encode_time(sb,raw,EXT_INODE_ATIME,EXT_INODE_ATIME_EXTRA,
		node->atime,node->atime_nsec);
	encode_time(sb,raw,EXT_INODE_MTIME,EXT_INODE_MTIME_EXTRA,
		node->mtime,node->mtime_nsec);
	encode_time(sb,raw,EXT_INODE_CTIME,EXT_INODE_CTIME_EXTRA,
		node->ctime,node->ctime_nsec);
	if(node->has_btime&&field_fits(sb,raw,EXT_INODE_BTIME))
		encode_time(sb,raw,EXT_INODE_BTIME,EXT_INODE_BTIME_EXTRA,
			node->btime,node->btime_nsec);
}

void ext_inode_times_touch(ext_node*node,bool modify,bool change){
	timespec now;
	if(!node||kernel_clock_gettime(CLOCK_REALTIME,&now)!=0)return;
	if(modify)node->mtime=now.tv_sec,node->mtime_nsec=(uint32_t)now.tv_nsec;
	if(change)node->ctime=now.tv_sec,node->ctime_nsec=(uint32_t)now.tv_nsec;
}

void ext_inode_initialize_times(ext_super*sb,uint8_t*raw){
	timespec now;
	if(sb->inode_size>=160)ext_put_le16(raw+EXT_INODE_EXTRA_SIZE,32);
	if(kernel_clock_gettime(CLOCK_REALTIME,&now)!=0)return;
	if(check_time(sb,raw,EXT_INODE_ATIME,EXT_INODE_ATIME_EXTRA,now.tv_sec)!=0)return;
	encode_time(sb,raw,EXT_INODE_ATIME,EXT_INODE_ATIME_EXTRA,now.tv_sec,(uint64_t)now.tv_nsec);
	encode_time(sb,raw,EXT_INODE_MTIME,EXT_INODE_MTIME_EXTRA,now.tv_sec,(uint64_t)now.tv_nsec);
	encode_time(sb,raw,EXT_INODE_CTIME,EXT_INODE_CTIME_EXTRA,now.tv_sec,(uint64_t)now.tv_nsec);
	if(field_fits(sb,raw,EXT_INODE_BTIME))
		encode_time(sb,raw,EXT_INODE_BTIME,EXT_INODE_BTIME_EXTRA,now.tv_sec,(uint64_t)now.tv_nsec);
}

