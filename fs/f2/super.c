/* SPDX-License-Identifier: GPL-2.0-or-later */

#define TAG "f2fs"
#include"f2fs.h"
#include "resize.h"
#include<kernel/core/cmdline.h>
#include<kernel/core/initdata.h>
#include<kernel/core/log.h>
#include<kernel/fs/f2fs.h>
#include<kernel/crypt/crypto.h>
#include<kernel/storage/block.h>

#define F2FS_RECOVERY_FALLBACK_FLAG 0x40000000U

static void f2fs_hex(const uint8_t*data,size_t size,char*out,size_t capacity){
	static const char digits[]="0123456789abcdef";
	size_t at=0;
	if(!out||!capacity)return;
	for(size_t i=0;i<size&&at+2U<capacity;i++){
		out[at++]=digits[data[i]>>4];
		out[at++]=digits[data[i]&15U];
	}
	out[at]=0;
}

static const bool f2fs_allow_mounted_checkpoint=true;

static int f2fs_super_valid(const uint8_t*raw){
	uint32_t feature,checksum;
	if(optical_le32(raw)!=F2FS_MAGIC)return EINVAL;
	if(optical_le32(raw+16)!=12U||optical_le32(raw+20)!=9U)return EINVAL;
	feature=optical_le32(raw+2180);
	if(feature&F2FS_FEATURE_SB_CHKSUM){
		checksum=optical_le32(raw+32);
		if(checksum!=F2FS_SUPER_CRC_OFFSET||
			optical_le32(raw+checksum)!=f2fs_crc32(F2FS_MAGIC,raw,checksum))return EINVAL;
	}
	return 0;
}

static int f2fs_read_super(optical_super*super,uint64_t offset,uint8_t*raw){
	int r;
	if((r=optical_read(super,offset,raw,F2FS_SUPER_SIZE)))return r;
	return f2fs_super_valid(raw);
}

static int f2fs_parse_super(optical_super*super,const uint8_t*raw,f2fs_volume*volume){
	uint64_t main_end,seg_end,disk_blocks;
	uint32_t segment_count,segment_count_ckpt,segment_count_ssa;
	uint32_t log_blocks_per_seg=optical_le32(raw+20);
	uint64_t block_count=optical_le64(raw+36);
	uint32_t segment0=optical_le32(raw+72),cp=optical_le32(raw+76);
	uint32_t sit=optical_le32(raw+80),nat=optical_le32(raw+84);
	uint32_t ssa=optical_le32(raw+88),main=optical_le32(raw+92);
	int r;
	volume->feature=optical_le32(raw+2180);
	volume->encoding=optical_le16(raw+F2FS_SUPER_ENCODING_OFFSET);
	volume->encoding_flags=optical_le16(raw+F2FS_SUPER_ENCODING_OFFSET+2);
	if(volume->feature&F2FS_FEATURE_CASEFOLD){
		if(volume->encoding!=F2FS_ENCODING_UTF8_12_1)return ENOTSUP;
		if((r=fs_unicode_map_init(&volume->encoding_map,FS_UNICODE_VERSION_12_1)))
			return r;
	}
	volume->encryption_level=raw[2184];
	if(volume->feature&~F2FS_FEATURE_KNOWN){
		log_error("metadata f2fs reject field=feature value=%#x",volume->feature);
		return ENOTSUP;
	}
	if(optical_option(super->mount_options,"clean_checkpoint")&&
		(volume->feature&~F2FS_FEATURE_PROBE_SUPPORTED)){
		log_error("metadata f2fs reject field=feature value=%#x",volume->feature);
		return ENOTSUP;
	}
	volume->root_ino=optical_le32(raw+96);
	volume->segment_count=optical_le32(raw+48);
	volume->segment_count_ckpt=optical_le32(raw+52);
	volume->segment_count_sit=optical_le32(raw+56);
	volume->segment_count_nat=optical_le32(raw+60);
	volume->segment_count_ssa=optical_le32(raw+64);
	volume->segment_count_main=optical_le32(raw+68);
	volume->segs_per_sec=optical_le32(raw+24);
	volume->section_count=optical_le32(raw+44);
	volume->segment0_blkaddr=segment0;
	volume->cp_blkaddr=cp;
	volume->sit_blkaddr=sit;
	volume->nat_blkaddr=nat;
	volume->ssa_blkaddr=ssa;
	volume->main_blkaddr=main;
	volume->cp_payload=optical_le32(raw+1664);
	volume->block_count=block_count;
	memcpy(volume->uuid,raw+108,sizeof(volume->uuid));
	segment_count=volume->segment_count;
	segment_count_ckpt=volume->segment_count_ckpt;
	segment_count_ssa=volume->segment_count_ssa;
	for(unsigned i=0;i<F2FS_MAX_QUOTAS;i++)volume->qf_ino[i]=optical_le32(raw+2745+i*4U);
	memcpy(volume->s_stop_reason,raw+2762,sizeof(volume->s_stop_reason));
	memcpy(volume->s_errors,raw+2794,sizeof(volume->s_errors));
	if(!volume->root_ino||!volume->segment_count_sit||!volume->segment_count_nat||
		!volume->segment_count_ssa||!volume->segment_count_main||!volume->segs_per_sec||
		!volume->section_count||segment_count_ckpt!=2U||log_blocks_per_seg!=9U||
		volume->segment_count_main!=(uint64_t)volume->section_count*volume->segs_per_sec){
		log_error("metadata f2fs reject field=geometry value=%u,%u,%u,%u,%u,%u",
			volume->segment_count_sit,volume->segment_count_nat,volume->segment_count_ssa,
			volume->segment_count_main,volume->segs_per_sec,volume->section_count);
		return EUCLEAN;
	}
	if(segment0!=cp||cp+(uint64_t)segment_count_ckpt*F2FS_BLOCKS_PER_SEG!=sit||
		sit+(uint64_t)volume->segment_count_sit*F2FS_BLOCKS_PER_SEG!=nat||
		nat+(uint64_t)volume->segment_count_nat*F2FS_BLOCKS_PER_SEG!=ssa||
		ssa+(uint64_t)segment_count_ssa*F2FS_BLOCKS_PER_SEG!=main){
		log_error("metadata f2fs reject field=blkaddr value=%u,%u,%u,%u,%u,%u",
			segment0,cp,sit,nat,ssa,main);
		return EUCLEAN;
	}
	main_end=(uint64_t)main+(uint64_t)volume->segment_count_main*F2FS_BLOCKS_PER_SEG;
	seg_end=(uint64_t)segment0+(uint64_t)segment_count*F2FS_BLOCKS_PER_SEG;
	disk_blocks=super->bytes/F2FS_BLOCK_SIZE;
	if(main_end>seg_end||seg_end>block_count||block_count>disk_blocks){
		log_error("metadata f2fs reject field=segment_count value=%"FMT_U64",%"FMT_U64",%"FMT_U64,
			main_end,seg_end,block_count);
		return EUCLEAN;
	}
	volume->sit_blocks=volume->segment_count_sit/2U*F2FS_BLOCKS_PER_SEG;
	volume->nat_blocks=volume->segment_count_nat/2U*F2FS_BLOCKS_PER_SEG;
	volume->max_nid=(uint64_t)volume->nat_blocks*F2FS_NAT_ENTRY_PER_BLOCK>UINT32_MAX?
		UINT32_MAX:(uint32_t)(volume->nat_blocks*F2FS_NAT_ENTRY_PER_BLOCK);
	if(!volume->sit_blocks||!volume->nat_blocks||(volume->segment_count_sit&1U)||
		(volume->segment_count_nat&1U)||volume->root_ino>=volume->max_nid){
		log_error("metadata f2fs reject field=segment_count value=%u,%u,%u,%u",
			volume->segment_count_sit,volume->segment_count_nat,volume->sit_blocks,volume->nat_blocks);
		return EUCLEAN;
	}
	for(unsigned i=0;i<F2FS_MAX_QUOTAS;i++)if(volume->qf_ino[i]>=volume->max_nid){
		log_error("metadata f2fs reject field=qf_ino value=%u,%u,%u",volume->qf_ino[0],volume->qf_ino[1],volume->qf_ino[2]);
		return EUCLEAN;
	}
	/* A live (mounted) userdata volume routinely records s_errors/s_stop_reason;
	 * for a read-only forensic mount these are advisory, not a reason to refuse. */
	const bool tolerate=true;
	if(memcmp(volume->s_errors,"\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0",sizeof(volume->s_errors))){
		if(!tolerate){log_error("metadata f2fs reject field=s_errors value=nonzero");return EUCLEAN;}
		log_debug("f2fs s_errors nonzero; tolerated");
	}
	if(memcmp(volume->s_stop_reason,"\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0",
		sizeof(volume->s_stop_reason))){
		if(!tolerate){log_error("metadata f2fs reject field=s_stop_reason value=nonzero");return EUCLEAN;}
		log_debug("f2fs s_stop_reason nonzero; tolerated");
	}
	return 0;
}

static int writer_options(const char*options,uint32_t*reserve){
	if(!options||!*options)return 0;
	char*copy=strdup(options),*save=NULL;
	if(!copy)return ENOMEM;
	int r=0;
	for(const char*p=strtok_r(copy,",",&save);p;p=strtok_r(NULL,",",&save)){
		if(!strcmp(p,"rw")||!strcmp(p,"clean_checkpoint")||!strcmp(p,"checkpoint=fs")||
			!strcmp(p,"checkpoint_merge")||!strcmp(p,"inline_data")||
			!strcmp(p,"inline_xattr")||!strcmp(p,"inline_dentry")||!strcmp(p,"acl")||
			!strcmp(p,"force")||!strcmp(p,"volatile"))continue;
		if(strncmp(p,"reserve_root=",13)){r=EOPNOTSUPP;break;}
		const char*d=p+13;
		uint32_t value=0;
		if(!*d){r=EINVAL;break;}
		for(;*d;d++){
			if(*d<'0'||*d>'9'||value>(UINT32_MAX-(unsigned)(*d-'0'))/10){r=EINVAL;break;}
			value=value*10+(*d-'0');
		}
		if(r)break;
		*reserve=value;
	}
	free(copy);
	return r;
}

#define F2FS_WRITABLE_FEATURES (F2FS_FEATURE_ENCRYPT|F2FS_FEATURE_EXTRA_ATTR|\
	F2FS_FEATURE_INODE_CHKSUM|F2FS_FEATURE_FLEXIBLE_INLINE_XATTR|\
	F2FS_FEATURE_INODE_CRTIME|F2FS_FEATURE_CASEFOLD|F2FS_FEATURE_SB_CHKSUM|\
	F2FS_FEATURE_LOST_FOUND|F2FS_FEATURE_PRJQUOTA|F2FS_FEATURE_QUOTA_INO|F2FS_FEATURE_VERITY)
/*
 * f2fs-tools clean images use TRIMMED and NOCRC_RECOVERY. A mounted clean
 * UMOUNT checkpoint may also carry CRC_RECOVERY after a committed write.
 */
#define F2FS_WRITABLE_CP_FLAGS (F2FS_CP_UMOUNT|F2FS_CP_COMPACT_SUM|\
	F2FS_CP_NAT_BITS|F2FS_CP_LARGE_NAT_BITMAP|\
	F2FS_CP_CRC_RECOVERY|F2FS_CP_TRIMMED|F2FS_CP_NOCRC_RECOVERY)

static void f2fs_keyring_destroy(f2fs_volume*volume){
	if(!volume)return;
	mutex_lock_uninterruptible(&volume->fscrypt_lock);
	fscrypt_keyring_destroy(&volume->fscrypt_keys);
	mutex_unlock(&volume->fscrypt_lock);
}

static int f2fs_probe_mode(optical_super*super,bool recovery){
	uint8_t*raw=NULL,*second=NULL;
	f2fs_volume*volume;
	uint32_t units;
	size_t used=0;
	int r,primary,secondary=EINVAL;
	bool different=false;
	if(!(raw=malloc(F2FS_SUPER_SIZE)))return ENOMEM;
	primary=r=f2fs_read_super(super,F2FS_SUPER_OFFSET,raw);
	if(super->exclusive||optical_option(super->mount_options,"clean_checkpoint")){
		if(r&&(!recovery||r!=EINVAL))goto out;
		if(!(second=malloc(F2FS_SUPER_SIZE))){r=ENOMEM;goto out;}
		secondary=r=f2fs_read_super(super,F2FS_BLOCK_SIZE+F2FS_SUPER_OFFSET,second);
		if(r&&(!recovery||r!=EINVAL||primary))goto out;
		different=primary||secondary||memcmp(raw,second,F2FS_SUPER_SIZE);
		if(different&&!recovery){r=EBADMSG;goto out;}
		if(primary)memcpy(raw,second,F2FS_SUPER_SIZE);
		r=0;
		/* The strict probe supports a single device only. */
		for(size_t i=F2FS_SUPER_DEVS_OFFSET;i<F2FS_SUPER_QUOTA_OFFSET&&!r;i++)
			if(raw[i])r=ENOTSUP;
		uint32_t feature=optical_le32(raw+2180);
		uint16_t encoding=optical_le16(raw+F2FS_SUPER_ENCODING_OFFSET);
		uint16_t encoding_flags=optical_le16(raw+F2FS_SUPER_ENCODING_OFFSET+2);
		if(!r&&(feature&F2FS_FEATURE_CASEFOLD)){
			if(encoding!=1U||(encoding_flags&~(F2FS_SB_ENCODING_STRICT_MODE|2U)))r=ENOTSUP;
		}else if(!r&&(encoding||encoding_flags))r=ENOTSUP;
		if(r)goto out;
	}else if(r&&(r=f2fs_read_super(super,F2FS_BLOCK_SIZE+F2FS_SUPER_OFFSET,raw)))goto out;
	if(!(volume=zalloc(sizeof(*volume)))){
		r=ENOMEM;
		goto out;
	}
	mutex_init(&volume->fscrypt_lock,"f2fs-fscrypt");
	super->private=volume;
	volume->shrink_recovery=recovery;
	if((r=f2fs_parse_super(super,raw,volume)))goto fail;
	mutex_init(&volume->write_lock,"f2fs-writer");
	if(super->exclusive){
		if((r=writer_options(super->mount_options,&volume->root_reserved)))goto fail;
		/* Software fscrypt is linked unconditionally by kernel/fs/Makefile. */
		uint32_t allowed=F2FS_WRITABLE_FEATURES;
		if((volume->feature&~allowed)||blk_disk_read_only(super->disk)){
			r=EROFS;goto fail;
		}
		if(volume->block_count>=F2FS_COMPRESS_ADDR||
			volume->main_blkaddr-volume->ssa_blkaddr<volume->segment_count_main||
			!optical_le32(raw+24)||optical_le32(raw+28)!=1||
			(uint64_t)optical_le32(raw+44)*optical_le32(raw+24)!=volume->segment_count_main||
			(super->disk->write_caching&&!super->disk->ops->flush)){r=EROFS;goto fail;}
	}
	for(units=0;units<512U&&optical_le16(raw+124U+units*2U);units++);
	units=MIN(units,(uint32_t)F2FS_NAME_MAX-1U);
	if(!optical_utf16_to_utf8((const uint16_t*)(raw+124),units,super->label,sizeof(super->label),&used))super->label[used]=0;
	if(!super->label[0])strlcpy(super->label,"f2fs",sizeof(super->label));
	if((r=f2fs_load_checkpoint(super)))goto fail;
	if(super->exclusive){
		uint64_t blocks=volume->user_block_count+
			(uint64_t)optical_le32(volume->cp+28)*F2FS_BLOCKS_PER_SEG;
		if(different||blocks!=(uint64_t)volume->segment_count_main*F2FS_BLOCKS_PER_SEG){
			if(!recovery){r=EUCLEAN;goto fail;}
			r=f2fs_shrink_replay(super,raw,primary?NULL:raw,secondary?NULL:second,raw);
			if(r||(r=f2fs_parse_super(super,raw,volume)))goto fail;
		}
		if(!volume->shrink_recovery){
			/*
			 * A volume whose root folder cannot be read is not written to at all: look at its inode before
			 * recovery commits anything, as it is in the checkpoint that recovery starts from.
			 */
			uint8_t*root=malloc(F2FS_BLOCK_SIZE);
			if(!root){r=ENOMEM;goto fail;}
			r=f2fs_node_read(super,volume->root_ino,root);
			if(!r)r=f2fs_inode_verify_checksum(super,root);
			if(!r&&!S_ISDIR(optical_le16(root)))r=EUCLEAN;
			free(root);
			if(r)goto fail;
			/* And all of it, as it is parsed below: what would be refused there must not come after a commit. */
			if((r=f2fs_load_root(super)))goto fail;
			optical_node_put(super->root);
			super->root=NULL;
			uint64_t checkpoint_version=volume->cp_version;
			if((r=f2fs_recover_mount(super))){
				if(!volume->write_poisoned&&volume->cp_version==checkpoint_version&&
					(r==ENOSPC||r==ENOTSUP||r==EUCLEAN))
					r=(int)(F2FS_RECOVERY_FALLBACK_FLAG|(uint32_t)r);
				goto fail;
			}
		}
		uint32_t known=F2FS_CP_UMOUNT|F2FS_CP_COMPACT_SUM|F2FS_CP_NAT_BITS|
			F2FS_CP_LARGE_NAT_BITMAP|F2FS_CP_QUOTA_NEED_FSCK|0x340U; /* recovery CRC, trimmed, no-CRC */
		known|=F2FS_CP_ORPHAN_PRESENT;	/* large ones that recovery leaves to the writer, see recovery_large() */
		if(!(volume->cp_flags&F2FS_CP_UMOUNT)||(volume->cp_flags&~known)||
			/* the summaries come after the orphan pages, 1020 numbers each */
			volume->cp_pack_start!=volume->cp_payload+1+(volume->orphan_count+1019U)/1020U){r=EUCLEAN;goto fail;}
		volume->write_claim=true;
		volume->root_reserved=MIN(volume->root_reserved,volume->user_block_count>>3);
		f2fs_tx*tx;
		if((r=f2fs_tx_begin(super,0,&tx)))goto fail;
		f2fs_tx_abort(tx);
	}
	if(optical_option(super->mount_options,"clean_checkpoint")){
		char errors[F2FS_MAX_ERRORS*2U+1U],stop[F2FS_MAX_STOP_REASON*2U+1U];
		f2fs_hex(volume->s_errors,sizeof(volume->s_errors),errors,sizeof(errors));
		f2fs_hex(volume->s_stop_reason,sizeof(volume->s_stop_reason),stop,sizeof(stop));
		log_info("metadata f2fs super feature=%#x encryption=%s level=%u qf_ino=%u,%u,%u",
			volume->feature,volume->feature&F2FS_FEATURE_ENCRYPT?"fscrypt":"none",
			volume->encryption_level,volume->qf_ino[0],volume->qf_ino[1],volume->qf_ino[2]);
		log_info("metadata f2fs geometry block_count=%"FMT_U64" segment_count=%u ckpt=%u sit=%u nat=%u ssa=%u main=%u segs_per_sec=%u section_count=%u",
			volume->block_count,volume->segment_count,volume->segment_count_ckpt,
			volume->segment_count_sit,volume->segment_count_nat,volume->segment_count_ssa,
			volume->segment_count_main,volume->segs_per_sec,volume->section_count);
		log_info("metadata f2fs layout main_blkaddr=%u ssa_blkaddr=%u nat_blkaddr=%u sit_blkaddr=%u cp_blkaddr=%u segment0_blkaddr=%u",
			volume->main_blkaddr,volume->ssa_blkaddr,volume->nat_blkaddr,volume->sit_blkaddr,
			volume->cp_blkaddr,volume->segment0_blkaddr);
		log_info(
			"metadata f2fs checkpoint version=%"FMT_U64" ckpt_flags=%#x "
			"user_block_count=%"FMT_U64" valid_block_count=%"FMT_U64" "
			"valid_node_count=%u free_segment_count=%u",
			volume->cp_version,volume->cp_flags,volume->user_block_count,volume->valid_block_count,
			volume->valid_node_count,volume->free_segment_count);
		log_info("metadata f2fs counters s_errors=%s",errors);
		log_info("metadata f2fs counters s_stop_reason=%s",stop);
	}
	if((r=f2fs_load_root(super)))goto fail;
	super->block_size=F2FS_BLOCK_SIZE;
	super->blocks=volume->block_count>volume->segment0_blkaddr?volume->block_count-volume->segment0_blkaddr:0;
	super->free_blocks=volume->user_block_count>volume->valid_block_count?volume->user_block_count-volume->valid_block_count:0;
	super->free_files=volume->max_nid>volume->valid_node_count?volume->max_nid-volume->valid_node_count:0;
out:
	if(second){crypto_memzero(second,F2FS_SUPER_SIZE);free(second);}
	crypto_memzero(raw,F2FS_SUPER_SIZE);
	free(raw);
	return r;
fail:
	optical_node_put(super->root);
	super->root=NULL;
	f2fs_keyring_destroy(volume);
	free(volume->orphans);
	free(volume->opens);
	f2fs_free(volume->cp,volume->cp_size);
	f2fs_free(volume->nat_journal,volume->nat_journal_count*sizeof(*volume->nat_journal));
	f2fs_free(volume->sit_journal,volume->sit_journal_count*sizeof(*volume->sit_journal));
	f2fs_free(volume,sizeof(*volume));
	super->private=NULL;
	goto out;
}

int f2fs_probe(optical_super*super){return f2fs_probe_mode(super,false);}

int f2fs_recover_probe(optical_super*super){return f2fs_probe_mode(super,true);}

void f2fs_destroy(optical_super*super){
	f2fs_volume*volume=f2fs_volume_of(super);
	if(!volume)return;
	free(volume->orphans);
	free(volume->opens);
	f2fs_keyring_destroy(volume);
	f2fs_free(volume->cp,volume->cp_size);
	f2fs_free(volume->nat_journal,volume->nat_journal_count*sizeof(*volume->nat_journal));
	f2fs_free(volume->sit_journal,volume->sit_journal_count*sizeof(*volume->sit_journal));
	f2fs_free(volume,sizeof(*volume));
	super->private=NULL;
}

