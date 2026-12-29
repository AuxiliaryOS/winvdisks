/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "writer-private.h"

typedef struct data_slot{
	uint8_t*inode,*addr;
	uint32_t nid;
	uint16_t slot;
	bool directory;
}data_slot;

static int inode_blocks(uint8_t*raw,int delta){
	uint64_t n=optical_le64(raw+24);
	if(!n||(delta>0&&n==UINT64_MAX)||(delta<0&&n==1))return EUCLEAN;
	f2fs_put64(raw+24,n+delta);
	return 0;
}

void f2fs_tx_refresh_inode_checksum(f2fs_tx*tx,uint8_t*raw){
	if(!(tx->v->feature&F2FS_FEATURE_INODE_CHKSUM)||
		!(raw[3]&F2FS_EXTRA_ATTR)||optical_le16(raw+360)<12)return;
	f2fs_put32(raw+368U,0);
	uint32_t crc=f2fs_crc32(UINT32_MAX,tx->v->uuid,16);
	crc=f2fs_crc32(crc,raw+F2FS_NODE_FOOTER_OFFSET+4U,4U);
	crc=f2fs_crc32(crc,raw+68U,4U);
	f2fs_put32(raw+368U,f2fs_crc32(crc,raw,F2FS_BLOCK_SIZE));
}

static int data_path(f2fs_tx*tx,uint32_t ino,uint32_t logical,bool create,data_slot*out){
	const unsigned n=F2FS_ADDRS_PER_BLOCK;
	uint32_t offsets[3],noffsets[3],depth=0;
	uint8_t*raw;
	int r=f2fs_tx_node(tx,ino,&raw);
	if(r)return r;
	if(optical_le32(raw+F2FS_NODE_FOOTER_OFFSET+4)!=ino)return EUCLEAN;
	if(raw[3]&(F2FS_INLINE_DATA|F2FS_INLINE_DENTRY))return EOPNOTSUPP;
	if(optical_le32(raw+80)&F2FS_COMPR_FL)return EOPNOTSUPP;
	unsigned extra=raw[3]&F2FS_EXTRA_ATTR?optical_le16(raw+360):0;
	if(extra>36||extra%4)return EUCLEAN;
	unsigned xattr=tx->v->feature&F2FS_FEATURE_FLEXIBLE_INLINE_XATTR?
		(extra?optical_le16(raw+362):0):(raw[3]&F2FS_INLINE_XATTR?50U:0);
	if(xattr+extra/4>=F2FS_DEF_ADDRS_PER_INODE)return EUCLEAN;
	unsigned direct=F2FS_DEF_ADDRS_PER_INODE-extra/4-xattr;
	*out=(data_slot){.inode=raw,.nid=ino,.directory=S_ISDIR(optical_le16(raw))};
	if(logical<direct){
		out->slot=logical;
		out->addr=raw+F2FS_INODE_ADDR_OFFSET+extra+logical*4;
		return 0;
	}
	uint64_t idx=(uint64_t)logical-direct;
	uint32_t root;
	if(idx<2*n){
		root=idx/n;noffsets[depth++]=1+root;
	}else if((idx-=2*n)<2ULL*n*n){
		root=2+idx/(n*n);idx%=n*n;
		noffsets[depth++]=3+(root-2)*(n+1);
		offsets[1]=idx/n;noffsets[depth++]=noffsets[0]+1+offsets[1];
	}else{
		idx-=2ULL*n*n;
		if(idx>=(uint64_t)n*n*n)return EFBIG;
		root=4;noffsets[depth++]=5+2*n;
		offsets[1]=idx/(n*n);noffsets[depth++]=noffsets[0]+1+offsets[1]*(n+1);
		offsets[2]=(idx/n)%n;noffsets[depth++]=noffsets[1]+1+offsets[2];
	}
	offsets[0]=F2FS_INODE_NID_OFFSET/4+root;
	for(unsigned i=0;i<depth;i++){
		uint8_t*link=raw+4*offsets[i];
		uint32_t nid=optical_le32(link);
		if(nid){
			if((r=f2fs_tx_node(tx,nid,&raw)))return r;
			uint8_t*footer=raw+F2FS_NODE_FOOTER_OFFSET;
			if(optical_le32(footer+4)!=ino||optical_le32(footer+8)>>3!=noffsets[i])return EUCLEAN;
		}else{
			if(!create)return 0;
			if((r=f2fs_tx_new_node(tx,ino,noffsets[i],&nid,&raw)))return r;
			f2fs_put32(link,nid);
			if((r=inode_blocks(out->inode,1)))return r;
		}
		out->nid=nid;
	}
	out->slot=idx%n;
	out->addr=raw+out->slot*4;
	return 0;
}

static int crypto_check(const data_slot*slot,const bio_crypt_ctx*crypto){
	if(S_ISREG(optical_le16(slot->inode))&&(slot->inode[2]&4U)){
		if(!crypto||!crypto->bc_key)return ENOKEY;
		return 0;
	}
	return crypto?EINVAL:0;
}

int f2fs_tx_crypt_io(f2fs_tx*tx,bio_op op,uint32_t block,
	void*page,const bio_crypt_ctx*crypto){
	if(!crypto)return op==BIO_READ?f2fs_tx_read_block(tx,block,page):
		f2fs_tx_submit_block(tx,block,page);
	return f2fs_contents_io(tx->super,op,block,page,crypto);
}

int f2fs_contents_io(optical_super*super,bio_op op,uint32_t block,
	void*page,const bio_crypt_ctx*crypto){
	bio_vec vec={.data=page,.len=F2FS_BLOCK_SIZE};
	return f2fs_contents_submit(super,op,block,&vec,1,crypto);
}

/* Every vector is one block, and the blocks follow each other from the first. */
int f2fs_contents_submit(optical_super*super,bio_op op,uint32_t block,
	bio_vec*vecs,unsigned count,const bio_crypt_ctx*crypto){
	f2fs_volume*v=f2fs_volume_of(super);
	int r=optical_check_media(super);
	if(r)return r;
	if(!count||block<v->main_blkaddr||block>=v->block_count||count>v->block_count-block)return EIO;
	if(op==BIO_WRITE&&(!v->write_claim||v->write_poisoned))return EROFS;
	bio_crypt_ctx ctx=*crypto;
	bio b={.disk=super->disk,.sector=(uint64_t)block*(F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE),
		.vecs=vecs,.vec_count=count,.bytes=(size_t)count*F2FS_BLOCK_SIZE,.op=op,.holder=super,
		.crypt_ctx=&ctx,.crypt_flags=BIO_CRYPT_SKIP_DEFAULT_KEY};
	return submit_bio_wait(&b);
}

int f2fs_tx_check_parent(f2fs_tx*tx,uint32_t ino,uint32_t logical,
	uint32_t nid,uint16_t index,uint32_t physical){
	data_slot slot;
	int r=data_path(tx,ino,logical,false,&slot);
	if(r)return r;
	if(slot.nid!=nid||slot.slot!=index||!slot.addr||
		optical_le32(slot.addr)!=physical)return EUCLEAN;
	return 0;
}

int f2fs_tx_data_block(f2fs_tx*tx,uint32_t ino,uint32_t logical,uint32_t*block){
	data_slot slot;
	int r;
	if(!tx||!block)return EINVAL;
	*block=0;
	if((r=data_path(tx,ino,logical,false,&slot)))return r;
	if(slot.addr)*block=optical_le32(slot.addr);
	return 0;
}

/*
 * A data page of this transaction is found by its address alone, and a damaged pointer of another file may name a block
 * that was free until this transaction gave it out. Is the page the one that was written for this pointer?
 */
static void page_owner(f2fs_write_page*page,uint32_t ino,uint32_t logical,uint32_t nid,uint16_t slot){
	page->ino=ino;
	page->logical=logical;
	page->nid=nid;
	page->slot=slot;
}

static bool page_of(const f2fs_write_page*page,uint32_t ino,uint32_t logical,const data_slot*slot){
	return page->ino==ino&&page->logical==logical&&page->nid==slot->nid&&page->slot==slot->slot;
}

int f2fs_tx_read_data(f2fs_tx*tx,uint32_t ino,uint32_t logical,
	const bio_crypt_ctx*crypto,void*page){
	if(!tx||!page)return EINVAL;
	data_slot slot;
	int r=data_path(tx,ino,logical,false,&slot);
	if(r||(r=crypto_check(&slot,crypto)))return r;
	uint32_t addr=slot.addr?optical_le32(slot.addr):0;
	if(!addr||addr==F2FS_NEW_ADDR){memzero(page,F2FS_BLOCK_SIZE);return 0;}
	if(addr==F2FS_COMPRESS_ADDR)return EOPNOTSUPP;
	f2fs_write_page*p=f2fs_tx_page(tx,F2FS_TX_DATA,addr,false);
	if(p&&!p->removed){
		if(!page_of(p,ino,logical,&slot))return EUCLEAN;
		memcpy(page,p->raw,F2FS_BLOCK_SIZE);
		return 0;
	}
	if((r=f2fs_tx_stable_block(tx,addr)))return r;
	return f2fs_tx_crypt_io(tx,BIO_READ,addr,page,crypto);
}

static int change_data(f2fs_tx*tx,uint32_t ino,uint32_t logical,
	const bio_crypt_ctx*crypto,const void*page,bool raw){
	data_slot slot;
	int r=data_path(tx,ino,logical,page!=NULL,&slot);
	if(r||(!raw&&(r=crypto_check(&slot,crypto))))return r;
	if(!slot.addr)return 0;
	uint32_t old=optical_le32(slot.addr),addr=0;
	bool reserved=old==F2FS_NEW_ADDR;
	f2fs_write_page*p=old?f2fs_tx_page(tx,F2FS_TX_DATA,old,false):NULL;
	if(p&&!p->removed&&!page_of(p,ino,logical,&slot))return EUCLEAN;
	if(p&&!p->removed&&page){
		p->encrypted=!raw&&crypto!=NULL;
		if(!raw&&crypto){
			p->file_key=*crypto->bc_key;
			p->crypto=*crypto;
			p->crypto.bc_key=&p->file_key;
		}
		memcpy(p->raw,page,F2FS_BLOCK_SIZE);
		return 0;
	}
	if(old&&!reserved){
		if(!p){
			f2fs_block_owner owner;
			if((r=f2fs_tx_owner(tx,old,&owner)))return r;
			if(owner.log>=F2FS_HOT_NODE||owner.ino!=ino||owner.nid!=slot.nid||
				owner.slot!=slot.slot||owner.logical!=logical)return EUCLEAN;
			/* Writing over it would put it elsewhere; recovery replays what the file's owner did. */
			if(page&&owner.pinned&&!tx->recovery)return ETXTBSY;
		}
		if((r=f2fs_tx_invalidate(tx,old)))return r;
		if(p)p->removed=true;
	}
	if(reserved){
		uint64_t count=optical_le64(tx->cp+16U);
		if(!count)return EUCLEAN;
		f2fs_put64(tx->cp+16U,count-1U);
	}
	if(page){
		f2fs_nat_entry nat;
		if((r=f2fs_tx_get_nat(tx,slot.nid,&nat)))return r;
		f2fs_block_owner owner={.nid=slot.nid,.slot=slot.slot,.version=nat.version,
			.log=slot.directory?F2FS_HOT_DATA:F2FS_WARM_DATA};
		if((r=f2fs_tx_allocate(tx,&owner,&addr)))return r;
		p=f2fs_tx_page(tx,F2FS_TX_DATA,addr,true);
		if(!p)return ENOMEM;
		p->address=addr;p->removed=false;
		page_owner(p,ino,logical,slot.nid,slot.slot);
		p->encrypted=!raw&&crypto!=NULL;
		if(!raw&&crypto){
			p->file_key=*crypto->bc_key;
			p->crypto=*crypto;
			p->crypto.bc_key=&p->file_key;
		}
		memcpy(p->raw,page,F2FS_BLOCK_SIZE);
	}
	f2fs_put32(slot.addr,addr);
	memzero(slot.inode+348,12); /* cached extent no longer describes the map */
	int changed=0;
	if(!old&&addr)changed=inode_blocks(slot.inode,1);
	else if(old&&!addr)changed=inode_blocks(slot.inode,-1);
	if(!changed)f2fs_tx_refresh_inode_checksum(tx,slot.inode);
	return changed;
}

int f2fs_tx_write_data(f2fs_tx*tx,uint32_t ino,uint32_t logical,
	const bio_crypt_ctx*crypto,const void*page){
	if(!tx||!page)return EINVAL;
	if(f2fs_tx_pinned(tx,ino))return tx->error=ETXTBSY;
	if(!tx->error)tx->error=change_data(tx,ino,logical,crypto,page,false);
	return tx->error;
}

int f2fs_tx_punch_data(f2fs_tx*tx,uint32_t ino,uint32_t logical,
	const bio_crypt_ctx*crypto){
	if(!tx)return EINVAL;
	if(f2fs_tx_pinned(tx,ino))return tx->error=ETXTBSY;
	if(!tx->error)tx->error=change_data(tx,ino,logical,crypto,NULL,false);
	return tx->error;
}

int f2fs_tx_write_raw_data(f2fs_tx*tx,uint32_t ino,uint32_t logical,
	const void*page){
	if(!tx||!page)return EINVAL;
	if(!tx->error)tx->error=change_data(tx,ino,logical,NULL,page,true);
	return tx->error;
}

int f2fs_tx_punch_raw_data(f2fs_tx*tx,uint32_t ino,uint32_t logical){
	if(!tx)return EINVAL;
	if(!tx->error)tx->error=change_data(tx,ino,logical,NULL,NULL,true);
	return tx->error;
}

int f2fs_tx_reserve_raw_data(f2fs_tx*tx,uint32_t ino,uint32_t logical){
	data_slot slot;
	int r;
	if(!tx)return EINVAL;
	if(tx->error)return tx->error;
	if((r=data_path(tx,ino,logical,true,&slot)))return tx->error=r;
	if(!slot.addr)return tx->error=EUCLEAN;
	uint32_t old=optical_le32(slot.addr);
	if(old==F2FS_NEW_ADDR)return 0;
	if(old==F2FS_COMPRESS_ADDR)return tx->error=ENOTSUP;
	if(old){
		f2fs_write_page*page=f2fs_tx_page(tx,F2FS_TX_DATA,old,false);
		if(!page){
			f2fs_block_owner owner;
			if((r=f2fs_tx_owner(tx,old,&owner)))return tx->error=r;
			if(owner.log>=F2FS_HOT_NODE||owner.ino!=ino||owner.nid!=slot.nid||
				owner.slot!=slot.slot||owner.logical!=logical)return tx->error=EUCLEAN;
		}else if(page->removed||!page_of(page,ino,logical,&slot))return tx->error=EUCLEAN;
		if((r=f2fs_tx_invalidate(tx,old)))return tx->error=r;
		if(page)page->removed=true;
	}else{
		if((r=inode_blocks(slot.inode,1)))return tx->error=r;
	}
	uint64_t count=optical_le64(tx->cp+16),usable=optical_le64(tx->cp+8);
	if(tx->v->root_reserved&&task_current()&&task_current()->euid)
		usable-=MIN(usable,tx->v->root_reserved);
	if(count>=usable||count==UINT64_MAX)return tx->error=ENOSPC;
	f2fs_put64(tx->cp+16,count+1U);
	f2fs_put32(slot.addr,F2FS_NEW_ADDR);
	memzero(slot.inode+348,12);
	f2fs_tx_refresh_inode_checksum(tx,slot.inode);
	return 0;
}

/*
 * Roll-forward of contents that cannot be copied. Contents with a key of their own are on the disk as that key left
 * them, while the block-device view passes them through the key of the volume, which depends on the address: a copy
 * of what the view shows is something else at another address. The synced block stays where it is and the file takes
 * it, as Linux does.
 */
int f2fs_tx_adopt_data(f2fs_tx*tx,uint32_t ino,uint32_t logical,uint32_t block){
	data_slot slot;
	f2fs_sit_entry sit,stable;
	f2fs_nat_entry nat;
	int r;
	if(!tx)return EINVAL;
	if(tx->error)return tx->error;
	f2fs_volume*v=tx->v;
	if(block<v->main_blkaddr||block>=v->block_count)return tx->error=EUCLEAN;
	uint32_t index=block-v->main_blkaddr,seg=index/F2FS_BLOCKS_PER_SEG,off=index%F2FS_BLOCKS_PER_SEG;
	if(seg>=v->segment_count_main)return tx->error=EUCLEAN;
	/* Recovery has moved every log out of the segments it takes blocks from. */
	for(unsigned i=0;i<F2FS_LOG_COUNT;i++)if(tx->logs[i].segno==seg)return tx->error=EUCLEAN;
	if((r=data_path(tx,ino,logical,true,&slot)))return tx->error=r;
	if(!slot.addr)return tx->error=EUCLEAN;
	uint32_t old=optical_le32(slot.addr);
	if(old==block)return 0;
	if(old==F2FS_COMPRESS_ADDR)return tx->error=ENOTSUP;
	if(old&&old!=F2FS_NEW_ADDR){
		/* What is given up has to be this file's: a damaged pointer would free the block of another one. */
		f2fs_write_page*page=f2fs_tx_page(tx,F2FS_TX_DATA,old,false);
		if(!page){
			f2fs_block_owner owner;
			if((r=f2fs_tx_owner(tx,old,&owner)))return tx->error=r==ENOENT?EUCLEAN:r;
			if(owner.log>=F2FS_HOT_NODE||owner.ino!=ino||owner.nid!=slot.nid||
				owner.slot!=slot.slot||owner.logical!=logical)return tx->error=EUCLEAN;
		}else if(page->removed||!page_of(page,ino,logical,&slot))return tx->error=EUCLEAN;
		if((r=f2fs_tx_invalidate(tx,old)))return tx->error=r;
		if(page)page->removed=true;
	}
	if((r=f2fs_tx_get_sit(tx,seg,&sit)))return tx->error=r;
	if(f2fs_test_bit(off,sit.valid))return tx->error=EUCLEAN;	/* it belongs to somebody else */
	/*
	 * The summaries are written before the new checkpoint is. Until then the old one holds, and with it every entry of a
	 * block that it has as valid, also of one that this transaction has freed. Linux does not reuse such a block.
	 */
	if((r=f2fs_tx_stable_sit(tx,seg,&stable)))return tx->error=r;
	if(f2fs_test_bit(off,stable.valid))return tx->error=EUCLEAN;
	unsigned live=sit.vblocks&F2FS_SIT_VBLOCKS_MASK,type=sit.vblocks>>10;
	if(type>=F2FS_HOT_NODE){
		if(live)return tx->error=EUCLEAN;
		type=F2FS_WARM_DATA;
	}
	/* Linux's cleaner takes the type of the section's first segment for all of the section, see section_takes(). */
	uint32_t first=seg/v->segs_per_sec*v->segs_per_sec;
	if(first!=seg){
		f2fs_sit_entry head;
		if((r=f2fs_tx_get_sit(tx,first,&head)))return tx->error=r;
		if((head.vblocks>>10)>=F2FS_HOT_NODE){
			if(head.vblocks&F2FS_SIT_VBLOCKS_MASK)return tx->error=EUCLEAN;
			for(unsigned i=0;i<F2FS_LOG_COUNT;i++)if(tx->logs[i].segno==first)return tx->error=EUCLEAN;
			head.vblocks=(uint16_t)(F2FS_WARM_DATA<<10);	/* as the data log of Linux began the section */
			if((r=f2fs_tx_set_sit(tx,first,&head)))return tx->error=r;
		}
	}
	uint32_t at=v->ssa_blkaddr+seg;
	f2fs_write_page*p=f2fs_tx_page(tx,F2FS_TX_SSA,at,false);
	if(!p){
		if(!(p=f2fs_tx_page(tx,F2FS_TX_SSA,at,true)))return tx->error=ENOMEM;
		p->address=at;
		if((r=f2fs_tx_read_block(tx,at,p->raw)))return tx->error=r;
	}
	if(!live){
		uint32_t free_segments=optical_le32(tx->cp+32);
		if(!free_segments)return tx->error=EUCLEAN;
		f2fs_put32(tx->cp+32,free_segments-1U);
		/* emptied by this transaction only: the entries of the others stay, for the old checkpoint */
		if(!(stable.vblocks&F2FS_SIT_VBLOCKS_MASK))memzero(p->raw,F2FS_BLOCK_SIZE);
	}
	if(p->raw[F2FS_SUM_TYPE])return tx->error=EUCLEAN;
	if(old!=F2FS_NEW_ADDR){
		uint64_t count=optical_le64(tx->cp+16);
		if(count>=optical_le64(tx->cp+8))return tx->error=ENOSPC;
		f2fs_put64(tx->cp+16,count+1U);
	}
	if((r=f2fs_tx_get_nat(tx,slot.nid,&nat)))return tx->error=r;
	sit.vblocks=(uint16_t)((type<<10)+live+1U);
	sit.valid[off/8]|=0x80U>>(off%8);
	if((r=f2fs_tx_set_sit(tx,seg,&sit)))return tx->error=r;
	uint8_t*summary=p->raw+off*F2FS_SUMMARY_SIZE;
	f2fs_put32(summary,slot.nid);
	summary[4]=nat.version;
	f2fs_put16(summary+5,slot.slot);
	f2fs_put32(slot.addr,block);
	memzero(slot.inode+348,12); /* cached extent no longer describes the map */
	if(!old&&(r=inode_blocks(slot.inode,1)))return tx->error=r;
	f2fs_tx_refresh_inode_checksum(tx,slot.inode);
	return 0;
}

/* Relocation runs on the decrypted block-device view. File data is already
 * ciphertext there, so copy it without constructing a file crypto context. */
int f2fs_tx_relocate_raw_data(f2fs_tx*tx,uint32_t block,
	const f2fs_block_owner*owner){
	data_slot slot;
	f2fs_write_page*page;
	uint32_t address;
	int r;
	if(!tx||!owner||!owner->encrypted_data)return EINVAL;
	if(f2fs_tx_pinned(tx,owner->ino))return tx->error=ETXTBSY;
	if((r=data_path(tx,owner->ino,owner->logical,false,&slot)))return r;
	if(!slot.addr||optical_le32(slot.addr)!=block||
		f2fs_tx_page(tx,F2FS_TX_DATA,block,false))return ESTALE;
	if((r=f2fs_tx_invalidate(tx,block))||
		(r=f2fs_tx_allocate(tx,owner,&address)))return tx->error=r;
	page=f2fs_tx_page(tx,F2FS_TX_DATA,address,true);
	if(!page)return tx->error=ENOMEM;
	if((r=blk_read_raw(tx->super->disk,
		(uint64_t)block*(F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE),page->raw,
		F2FS_BLOCK_SIZE)))return tx->error=r;
	page->address=address;
	page_owner(page,owner->ino,owner->logical,owner->nid,owner->slot);
	page->raw_view=true;
	f2fs_put32(slot.addr,address);
	memzero(slot.inode+348,12);
	return 0;
}

int f2fs_tx_fill(f2fs_tx*tx,uint32_t ino,uint32_t first,uint32_t count,bool holes,uint32_t*filled){
	uint32_t run=0,length=0;
	uint8_t*inode=NULL;
	int r=0;
	if(!tx)return EINVAL;
	if(tx->error)return tx->error;
	for(uint32_t i=0;!r&&i<count;i++){
		data_slot slot;
		uint32_t old,addr;
		if((r=data_path(tx,ino,first+i,true,&slot))||(r=crypto_check(&slot,NULL)))break;
		inode=slot.inode;
		old=optical_le32(slot.addr);
		if(old&&old!=F2FS_NEW_ADDR){
			if(holes)continue;	/* inside the file: what is written stays */
			r=EUCLEAN;break;	/* behind the end of the file */
		}
		f2fs_nat_entry nat;
		if((r=f2fs_tx_get_nat(tx,slot.nid,&nat)))break;
		f2fs_block_owner owner={.nid=slot.nid,.slot=slot.slot,.version=nat.version,.log=F2FS_WARM_DATA};
		if(old){
			uint64_t reserved=optical_le64(tx->cp+16U);
			if(!reserved){r=EUCLEAN;break;}
			f2fs_put64(tx->cp+16U,reserved-1U);
		}
		if((r=f2fs_tx_allocate(tx,&owner,&addr)))break;
		f2fs_put32(slot.addr,addr);
		if(!old&&(r=inode_blocks(inode,1)))break;
		if(length&&addr!=run+length){
			r=blk_zero(tx->super->disk,(sector_t)run*(F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE),(uint64_t)length*F2FS_BLOCK_SIZE);
			length=0;
		}
		if(!length++)run=addr;
		if(filled)++*filled;
	}
	if(!r&&length)r=blk_zero(tx->super->disk,(sector_t)run*(F2FS_BLOCK_SIZE/BLOCK_SECTOR_SIZE),(uint64_t)length*F2FS_BLOCK_SIZE);
	if(!r&&inode){
		memzero(inode+348,12); /* cached extent no longer describes the map */
		f2fs_tx_refresh_inode_checksum(tx,inode);
	}
	return tx->error=r;
}
