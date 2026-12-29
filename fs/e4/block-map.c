/*
 * Copyright (C) 2026 BigfootACA <bigfoot@classfun.cn>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * ext block allocation, classic indirect blocks, extents and regular files.
 */

#include"ext4.h"

static uint64_t ext_group_first(ext_super*sb,uint32_t group){
	return (uint64_t)sb->first_data_block+(uint64_t)group*sb->blocks_per_group;
}

static bool ext_metadata_block(ext_super*sb,uint64_t block){
	uint64_t rel,tables;
	uint32_t first_group,g;
	if(ext_fixed_metadata_block(sb,block))return true;
	if(ext_journal_block(sb,block))return true;
	tables=((uint64_t)sb->inodes_per_group*sb->inode_size+sb->block_size-1)/
		sb->block_size;
	first_group=0;
	if(!(sb->incompat&EXT_INCOMPAT_FLEX_BG)){
		rel=block-sb->first_data_block;
		first_group=(uint32_t)(rel/sb->blocks_per_group);
	}
	for(g=first_group;g<sb->group_count;g++){
		ext_group*x=&sb->groups[g];
		if(block==x->block_bitmap||block==x->inode_bitmap)return true;
		if(block>=x->inode_table&&block-x->inode_table<tables)return true;
		if(!(sb->incompat&EXT_INCOMPAT_FLEX_BG))break;
	}
	return false;
}

bool ext_data_block(ext_super*sb,uint64_t block){
	return block>=sb->first_data_block&&block<sb->blocks_count&&
		!ext_metadata_block(sb,block);
}

static bool ext_node_data_block(ext_node*node,uint64_t block){
	if(!node||!node->sb)return false;
	if(ext_data_block(node->sb,block))return true;
	return node==node->sb->journal&&ext_journal_block(node->sb,block);
}

static int ext_bitmap_change(ext_super*sb,uint64_t bitmap,uint32_t bit,bool set){
	uint8_t*raw;
	int r;
	if(unlikely(!(raw=malloc(sb->block_size))))RET(ENOMEM);
	r=ext_block_read(sb,bitmap,raw);
	if(!r){
		if(set)raw[bit>>3]|=(uint8_t)(1U<<(bit&7));
		else raw[bit>>3]&=(uint8_t)~(1U<<(bit&7));
		r=ext_block_write(sb,bitmap,raw);
	}
	free(raw);
	return r;
}

struct block_data{
	size_t offset,len;
	const void*data;
	bool stored;
};

/* One block, with data or zeros in it */
static int block_alloc(ext_super*sb,uint64_t*block,ext_node*node,uint32_t logical,fscrypt_inode_info*key,struct block_data*init){
	uint8_t*raw;
	uint32_t got;
	int r;
	(void)logical;
	if(key)RET(ENOKEY);
	if(!(raw=zalloc(sb->block_size)))RET(ENOMEM);
	if(init)memcpy(raw+init->offset,init->data,init->len);
	r=ext_alloc_run(sb,node?(uint64_t)sb->first_data_block+(uint64_t)((node->ino-1)/sb->inodes_per_group)*sb->blocks_per_group:0,1,block,&got);
	if(!r)r=ext_raw_write(sb,*block*sb->block_size,raw,sb->block_size);
	if(!r)r=ext_order(sb);	/* what it holds, before anything points at it */
	if(!r&&init)init->stored=true;
	free(raw);
	return r;
}

int ext_block_alloc(ext_super*sb,uint64_t*block){
	return block_alloc(sb,block,NULL,0,NULL,NULL);
}

int ext_block_free(ext_super*sb,uint64_t block){return ext_free_run(sb,block,1);}

static void node_add_sector(ext_node*node){
	node->sectors+=node->sb->block_size/512U;
}

void ext_node_del_sector(ext_node*node){
	uint64_t n=node->sb->block_size/512U;
	if(node->sectors>=n)node->sectors-=n;
	else node->sectors=0;
}

static int classic_indices(ext_super*sb,uint32_t logical,unsigned*root,uint32_t idx[3],unsigned*depth){
	uint64_t per=sb->block_size/4U,n=logical;
	if(n<EXT_NDIR_BLOCKS){
		*root=(unsigned)n,*depth=0;
		return 0;
	}
	n-=EXT_NDIR_BLOCKS;
	if(n<per){
		*root=EXT_IND_BLOCK,*depth=1,idx[0]=(uint32_t)n;
		return 0;
	}
	n-=per;
	if(n<per*per){
		*root=EXT_DIND_BLOCK,*depth=2;
		idx[0]=(uint32_t)(n/per),idx[1]=(uint32_t)(n%per);
		return 0;
	}
	n-=per*per;
	if(per&&n<per*per*per){
		*root=EXT_TIND_BLOCK,*depth=3;
		idx[0]=(uint32_t)(n/(per*per));
		idx[1]=(uint32_t)((n/per)%per),idx[2]=(uint32_t)(n%per);
		return 0;
	}
	RET(EFBIG);
}

static int classic_map(ext_node*node,uint32_t logical,bool create,fscrypt_inode_info*key,
	uint64_t*out,struct block_data*init){
	ext_super*sb=node->sb;
	uint32_t idx[3],next;
	uint64_t cur,new_block;
	uint8_t*raw=NULL;
	unsigned root=0,depth=0,level;
	int r;
	if(unlikely((r=classic_indices(sb,logical,&root,idx,&depth))!=0))RET(r);
	if(!depth){
		cur=node->block[root];
		if(unlikely(cur&&!ext_node_data_block(node,cur)))RET(EIO);
		if(!cur&&create){
			if((r=block_alloc(sb,&cur,node,logical,key,init)))return r;
			if(unlikely(cur>UINT32_MAX)){
				ext_block_free(sb,cur);
				RET(EFBIG);
			}
			node->block[root]=(uint32_t)cur,node_add_sector(node);
			if(!S_ISDIR(node->mode)&&unlikely((r=ext_inode_sync(node))!=0))RET(r);
		}
		*out=cur;
		return 0;
	}
	if(unlikely(!(raw=malloc(sb->block_size))))RET(ENOMEM);
	cur=node->block[root];
	if(unlikely(cur&&!ext_data_block(sb,cur))){
		r=EIO;
		goto out;
	}
	if(!cur&&create){
		if(unlikely((r=block_alloc(sb,&cur,node,logical,key,NULL))!=0))goto out;
		if(unlikely(cur>UINT32_MAX)){
			ext_block_free(sb,cur);
			r=EFBIG;
			goto out;
		}
		node->block[root]=(uint32_t)cur,node_add_sector(node);
		if(unlikely((r=ext_inode_sync(node))!=0))goto out;
	}
	if(!cur){
		*out=0;
		r=0;
		goto out;
	}
	for(level=0;level<depth;level++){
		if(unlikely(!ext_data_block(sb,cur)||(r=ext_block_read(sb,cur,raw))!=0)){
			if(!ext_data_block(sb,cur))r=EIO;
			goto out;
		}
		next=ext_get_le32(raw+idx[level]*4U);
		if(unlikely(next&&!((level+1==depth)?
			ext_node_data_block(node,next):ext_data_block(sb,next)))){
			r=EIO;
			goto out;
		}
		if(level+1==depth){
			if(!next&&create){
				if((r=block_alloc(sb,&new_block,node,logical,key,init)))goto out;
				if(unlikely(new_block>UINT32_MAX)){
					ext_block_free(sb,new_block);r=EFBIG;goto out;
				}
				ext_put_le32(raw+idx[level]*4U,(uint32_t)new_block);
				if(unlikely((r=ext_block_write(sb,cur,raw))!=0)){
					ext_block_free(sb,new_block);goto out;
				}
				next=(uint32_t)new_block,node_add_sector(node);
				if(unlikely((r=ext_inode_sync(node))!=0))goto out;
			}
			*out=next,r=0;
			goto out;
		}
		if(!next&&create){
			if(unlikely((r=block_alloc(sb,&new_block,node,logical,key,NULL))!=0))goto out;
			if(unlikely(new_block>UINT32_MAX)){
				ext_block_free(sb,new_block);r=EFBIG;goto out;
			}
			ext_put_le32(raw+idx[level]*4U,(uint32_t)new_block);
			if(unlikely((r=ext_block_write(sb,cur,raw))!=0)){
				ext_block_free(sb,new_block);goto out;
			}
			next=(uint32_t)new_block,node_add_sector(node);
			if(unlikely((r=ext_inode_sync(node))!=0))goto out;
		}
		if(!next){
			*out=0,r=0;
			goto out;
		}
		cur=next;
	}
	r=EIO;
out:
	free(raw);
	return r;
}

int ext_extent_header(const uint8_t*raw,size_t bytes,unsigned expected,uint16_t*entries,uint16_t*depth){
	uint16_t max;
	if(unlikely(bytes<12||ext_get_le16(raw)!=EXT_EXT_MAGIC))RET(EIO);
	*entries=ext_get_le16(raw+2),max=ext_get_le16(raw+4),*depth=ext_get_le16(raw+6);
	if(unlikely(*depth>EXT_MAX_EXTENT_DEPTH||*depth!=expected||!max||max>(bytes-12)/12||*entries>max||(*depth&&!*entries)))RET(EIO);
	return 0;
}

void ext_extent_root_load(ext_node*node,uint8_t raw[60]){
	unsigned i;
	for(i=0;i<EXT_N_BLOCKS;i++)ext_put_le32(raw+i*4,node->block[i]);
}

void ext_extent_root_store(ext_node*node,const uint8_t raw[60]){
	unsigned i;
	for(i=0;i<EXT_N_BLOCKS;i++)node->block[i]=ext_get_le32(raw+i*4);
}

static int extent_map(ext_node*node,uint32_t logical,bool create,fscrypt_inode_info*key,
	uint64_t*out,bool*unwritten,struct block_data*init){
	uint8_t*raw;
	uint32_t run;
	int r=ext_extent_find(node,logical,out,unwritten,&run);
	if(r||*out||!create)return r;
	if(key)RET(ENOKEY);
	if(!(raw=zalloc(node->sb->block_size)))RET(ENOMEM);
	if(init)memcpy(raw+init->offset,init->data,init->len);
	r=ext_extent_new(node,logical,1,false,out,&run);
	if(!r)r=ext_raw_write(node->sb,*out*node->sb->block_size,raw,node->sb->block_size);
	if(!r&&S_ISDIR(node->mode))r=ext_order(node->sb);
	if(!r&&init)init->stored=true;
	free(raw);
	/* A directory's inode is written by the caller, once the block has its entries and counts in the size. */
	return r||S_ISDIR(node->mode)?r:ext_inode_sync(node);
}

static int map_block(ext_node*node,uint32_t logical,bool create,fscrypt_inode_info*key,
	uint64_t*physical,bool*unwritten,struct block_data*init){
	int r;
	if(unlikely(!node||!physical||!unwritten))RET(EINVAL);
	if(node->flags&EXT_EXTENTS_FL)
		r=extent_map(node,logical,create,key,physical,unwritten,init);
	else *unwritten=false,r=classic_map(node,logical,create,key,physical,init);
	if(!r&&create&&*physical&&node->map_blocks<(uint64_t)logical+1)
		node->map_blocks=(uint64_t)logical+1;
	return r;
}

int ext_map_block(ext_node*node,uint32_t logical,bool create,uint64_t*physical,bool*unwritten){
	return map_block(node,logical,create,NULL,physical,unwritten,NULL);
}

int ext_map_file_block(ext_node*node,uint32_t logical,fscrypt_inode_info*key,
	uint64_t*physical,bool*unwritten){
	if((node->flags&EXT_ENCRYPT_FL)&&!key)return ENOKEY;
	return map_block(node,logical,true,key,physical,unwritten,NULL);
}

int ext_publish_file_block(ext_node*node,uint32_t logical,uint64_t physical){return ext_extent_written(node,logical,physical,1);}

int ext_write_mapped(ext_node*node,uint32_t logical,size_t offset,const void*data,size_t len){
	struct block_data init={offset,len,data,false};
	uint64_t physical;
	bool unwritten;
	if(offset>node->sb->block_size||len>node->sb->block_size-offset)return EINVAL;
	int r=map_block(node,logical,true,NULL,&physical,&unwritten,&init);
	if(r||init.stored)return r;
	if(unwritten)return ENOTSUP;
	return ext_raw_write(node->sb,physical*node->sb->block_size+offset,data,len);
}

typedef struct map_preflight_alloc{
	ext_super*sb;
	uint32_t group,bit,remaining;
	uint8_t*bitmap;
	bool loaded;
}map_preflight_alloc;

typedef struct map_preflight_extent{
	uint32_t first;
	uint16_t raw_len;
	uint64_t physical;
}map_preflight_extent;

static int map_preflight_load(map_preflight_alloc*alloc){
	ext_super*sb=alloc->sb;
	ext_group*g=&sb->groups[alloc->group];
	uint64_t first=ext_group_first(sb,alloc->group);
	uint32_t valid=(uint32_t)MIN((uint64_t)sb->blocks_per_group,
		sb->blocks_count-first);
	uint32_t i;
	int r;
	memzero(alloc->bitmap,sb->block_size);
	if(g->flags&EXT_BG_BLOCK_UNINIT){
		if(ext_group_has_super(sb,alloc->group)){
			uint32_t count=1U+sb->gdt_blocks+sb->reserved_gdt_blocks;
			for(i=0;i<count&&i<valid;i++)
				alloc->bitmap[i>>3]|=(uint8_t)(1U<<(i&7));
		}
		if(g->block_bitmap>=first&&g->block_bitmap<first+valid){
			i=(uint32_t)(g->block_bitmap-first);
			alloc->bitmap[i>>3]|=(uint8_t)(1U<<(i&7));
		}
		if(g->inode_bitmap>=first&&g->inode_bitmap<first+valid){
			i=(uint32_t)(g->inode_bitmap-first);
			alloc->bitmap[i>>3]|=(uint8_t)(1U<<(i&7));
		}
		uint64_t tables=((uint64_t)sb->inodes_per_group*sb->inode_size+
			sb->block_size-1)/sb->block_size;
		for(uint64_t block=g->inode_table;block<g->inode_table+tables;block++)
			if(block>=first&&block<first+valid){
				i=(uint32_t)(block-first);
				alloc->bitmap[i>>3]|=(uint8_t)(1U<<(i&7));
			}
		for(i=valid;i<sb->block_size*8U;i++)
			alloc->bitmap[i>>3]|=(uint8_t)(1U<<(i&7));
	}else{
		if(unlikely((r=ext_block_read(sb,g->block_bitmap,alloc->bitmap))!=0))
			return r;
		if(unlikely((r=ext_group_verify_bitmap(sb,alloc->group,true,
			alloc->bitmap))!=0))return r;
	}
	alloc->bit=0;
	alloc->remaining=g->free_blocks;
	alloc->loaded=true;
	return 0;
}

static int map_preflight_next(map_preflight_alloc*alloc,uint64_t*block,
uint32_t*group){
	ext_super*sb=alloc->sb;
	while(alloc->group<sb->group_count){
		ext_group*g=&sb->groups[alloc->group];
		uint32_t valid;
		if(!g->free_blocks){
			alloc->group++,alloc->loaded=false;
			continue;
		}
		if(!alloc->loaded){
			int r=map_preflight_load(alloc);
			if(r)return r;
		}
		if(!alloc->remaining){
			alloc->group++,alloc->loaded=false;
			continue;
		}
		valid=(uint32_t)MIN((uint64_t)sb->blocks_per_group,
			sb->blocks_count-ext_group_first(sb,alloc->group));
		while(alloc->bit<valid){
			uint64_t candidate;
			uint32_t bit=alloc->bit++;
			if(alloc->bitmap[bit>>3]&(uint8_t)(1U<<(bit&7)))continue;
			candidate=ext_group_first(sb,alloc->group)+bit;
			if(unlikely(!candidate||ext_metadata_block(sb,candidate)))RET(EIO);
			alloc->remaining--;
			*block=candidate;
			if(group)*group=alloc->group;
			return 0;
		}
		if(alloc->remaining)RET(EIO);
		alloc->group++,alloc->loaded=false;
	}
	RET(ENOSPC);
}

static int classic_map_preflight(ext_node*node,uint64_t first,uint64_t count,
uint64_t*allocated,uint64_t*metadata){
	ext_super*sb=node->sb;
	uint8_t*raw=NULL;
	uint32_t last_root[3]={0},last_i0[3]={0},last_i1[3]={0};
	bool have[3]={false,false,false};
	uint64_t data_blocks=0,indirect_blocks=0;
	int r=0;
	if(unlikely(!count||first>UINT32_MAX||count-1U>UINT32_MAX-first))RET(EFBIG);
	if(unlikely(!(raw=malloc(sb->block_size))))RET(ENOMEM);
	for(uint64_t logical=first;logical<first+count;logical++){
		uint32_t idx[3]={0},root=0;
		uint64_t out=0,cur;
		unsigned depth=0;
		bool missing=false;
		if((r=classic_indices(sb,(uint32_t)logical,&root,idx,&depth))!=0)
			goto done;
		if((r=classic_map(node,(uint32_t)logical,false,NULL,&out,NULL))!=0)
			goto done;
		if(out)continue;
		data_blocks++;
		if(!depth)continue;
		cur=node->block[root];
		for(unsigned level=0;level<depth;level++){
			bool exists=!missing&&cur!=0;
			if(!exists){
				bool same=have[level]&&last_root[level]==root&&
					(level<1||last_i0[level]==idx[0])&&
					(level<2||last_i1[level]==idx[1]);
				if(!same){
					have[level]=true;
					last_root[level]=root;
					if(level>0)last_i0[level]=idx[0];
					if(level>1)last_i1[level]=idx[1];
					indirect_blocks++;
				}
				missing=true;
				continue;
			}
			if(level+1<depth){
				uint64_t next;
				if(unlikely(!ext_data_block(sb,cur))){r=EIO;goto done;}
				if((r=ext_block_read(sb,cur,raw))!=0)goto done;
				next=ext_get_le32(raw+idx[level]*4U);
				if(next&&unlikely(!ext_data_block(sb,next))){r=EIO;goto done;}
				cur=next;
			}
		}
	}
	*allocated=data_blocks+indirect_blocks;
	*metadata=1U;
	if(data_blocks+indirect_blocks){
		uint64_t groups=MIN(data_blocks+indirect_blocks,
			(uint64_t)sb->group_count);
		*metadata+=1U+indirect_blocks+groups+
			MIN(groups,(uint64_t)sb->gdt_blocks);
	}
done:
	free(raw);
	return r;
}

int ext_map_preflight(ext_node*node,uint64_t first,uint64_t count,
uint64_t*allocated,uint64_t*metadata){
	if(unlikely(!node||!allocated||!metadata))RET(EINVAL);
	if(!count){
		*allocated=0,*metadata=0;
		return 0;
	}
	if(node->flags&EXT_EXTENTS_FL)
		return ext_extent_preflight(node,first,count,allocated,metadata);
	return classic_map_preflight(node,first,count,allocated,metadata);
}

int ext_classic_clear_one(ext_node*node,uint32_t logical){
	ext_super*sb=node->sb;
	uint32_t idx[3],next;
	uint64_t cur,target;
	uint8_t*raw=NULL;
	unsigned root=0,depth=0,level;
	int r;
	if(unlikely((r=classic_indices(sb,logical,&root,idx,&depth))!=0))RET(r);
	if(!depth){
		target=node->block[root];
		if(!target)return 0;
		if(unlikely(!ext_data_block(sb,target)))RET(EIO);
		node->block[root]=0;
		if(unlikely((r=ext_inode_sync(node))!=0)){
			node->block[root]=(uint32_t)target;
			RET(r);
		}
		if(unlikely((r=ext_block_free(sb,target))!=0))RET(r);
		ext_node_del_sector(node);
		return 0;
	}
	cur=node->block[root];
	if(!cur)return 0;
	if(unlikely(!ext_data_block(sb,cur)))RET(EIO);
	if(unlikely(!(raw=malloc(sb->block_size))))RET(ENOMEM);
	for(level=0;level<depth;level++){
		if(unlikely(!ext_data_block(sb,cur))){
			r=EIO;
			goto out;
		}
		if(unlikely((r=ext_block_read(sb,cur,raw))!=0))goto out;
		next=ext_get_le32(raw+idx[level]*4U);
		if(!next){
			r=0;
			goto out;
		}
		if(unlikely(!ext_data_block(sb,next))){
			r=EIO;
			goto out;
		}
		if(level+1<depth){
			cur=next;
			continue;
		}
		target=next;
		ext_put_le32(raw+idx[level]*4U,0);
		if(unlikely((r=ext_block_write(sb,cur,raw))!=0))goto out;
		if(unlikely((r=ext_block_free(sb,target))!=0))goto out;
		ext_node_del_sector(node),r=0;
	}
out:
	free(raw);
	return r;
}
