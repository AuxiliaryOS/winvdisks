/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef F2FS_WRITER_PRIVATE_H
#define F2FS_WRITER_PRIVATE_H
#include "write.h"

#define F2FS_SUM_JOURNAL (F2FS_ENTRIES_IN_SUM*F2FS_SUMMARY_SIZE)
#define F2FS_SUM_TYPE (F2FS_BLOCK_SIZE-F2FS_SUM_FOOTER_SIZE)
#define F2FS_ORPHANS_PER_PAGE 1020U

typedef enum f2fs_page_kind {
	F2FS_TX_DATA, F2FS_TX_NODE, F2FS_TX_TABLE, F2FS_TX_SSA,
} f2fs_page_kind;

typedef struct f2fs_write_page {
	struct f2fs_write_page*next;
	f2fs_page_kind kind;
	uint32_t key;       /* nid for nodes, physical address otherwise */
	uint32_t address;   /* destination, zero until a dirty node is placed */
	uint32_t ino;
	uint32_t nid,logical;   /* of a data page: whose pointer it was written for, with ino and slot */
	uint16_t slot;
	bool removed,new_node;
	bool encrypted,raw_view;
	struct f2fs_write_page*chain;	/* the next one of its bucket in f2fs_tx.index */
	bio_crypt_ctx crypto;
	blk_crypto_key file_key;
	uint8_t raw[F2FS_BLOCK_SIZE];
} f2fs_write_page;

typedef struct f2fs_log {
	uint32_t segno;
	uint16_t next;
	uint8_t summary[F2FS_BLOCK_SIZE];
} f2fs_log;

#define F2FS_TX_CACHE_BUCKETS 64U
#define F2FS_TX_INDEX_BUCKETS 1024U
#define F2FS_TX_CACHE_MAX 1024U

typedef struct f2fs_cached_block {
	struct f2fs_cached_block*next;
	uint32_t block;
	uint8_t raw[F2FS_BLOCK_SIZE];
} f2fs_cached_block;

struct f2fs_tx {
	optical_super*super;
	f2fs_volume*v;
	uint32_t limit;
	f2fs_write_page*pages;
	/* The pages by kind and key: a transaction that frees a large file has one for each of its nodes. */
	f2fs_write_page*index[F2FS_TX_INDEX_BUCKETS];
	uint8_t*cp;
	f2fs_log logs[F2FS_LOG_COUNT];
	uint32_t*orphans;
	size_t orphan_count;
	uint8_t*reserved_segments;
	f2fs_resize_geometry geometry;
	bool recovery;
	bool freeing;		/* it gives blocks up, see f2fs_tx_check_room() */
	uint32_t room_before;	/* whole free sections, in segments, when it began */
	int error;
	/* The key of queued encrypted pages, held until commit or abort. */
	f2fs_inode_crypt_ref*crypt;
	/* SIT, NAT and SSA blocks as they are on disk: nothing changes those before the commit. */
	f2fs_cached_block*cache[F2FS_TX_CACHE_BUCKETS];
	unsigned cached;
};

header_func uint32_t f2fs_orphan_page_count(size_t count){
	uint64_t pages=((uint64_t)count+F2FS_ORPHANS_PER_PAGE-1U)/F2FS_ORPHANS_PER_PAGE;
	return pages>UINT32_MAX?UINT32_MAX:(uint32_t)pages;
}

extern int f2fs_checkpoint_pack_size(uint32_t cp_payload,uint32_t orphan_pages,
	bool redo,uint32_t*summaries,uint32_t*total,uint32_t*required);

header_func void f2fs_put16(uint8_t*p,uint16_t x){
	p[0]=x;p[1]=x>>8;
}
header_func void f2fs_put32(uint8_t*p,uint32_t x){
	f2fs_put16(p,x);f2fs_put16(p+2,x>>16);
}
header_func void f2fs_put64(uint8_t*p,uint64_t x){
	f2fs_put32(p,x);f2fs_put32(p+4,x>>32);
}
extern f2fs_write_page*f2fs_tx_page(f2fs_tx*tx,f2fs_page_kind kind,uint32_t key,bool create);
extern int f2fs_tx_read_block(f2fs_tx*tx,uint32_t block,void*data);
extern void f2fs_tx_drop_cache(f2fs_tx*tx);
/* What the last checkpoint says, as f2fs_sit_lookup and f2fs_valid_block. */
extern int f2fs_tx_stable_sit(f2fs_tx*tx,uint32_t segno,f2fs_sit_entry*entry);
extern int f2fs_tx_stable_block(f2fs_tx*tx,uint32_t block);
extern int f2fs_tx_submit_block(f2fs_tx*tx,uint32_t block,const void*data);
extern int f2fs_tx_crypt_io(f2fs_tx*tx,bio_op op,uint32_t block,
	void*page,const bio_crypt_ctx*crypto);
extern int f2fs_tx_load_logs(f2fs_tx*tx);
extern int f2fs_tx_begin_recovery(optical_super*super,f2fs_tx**out);
extern int f2fs_tx_begin_reclaim(optical_super*super,f2fs_tx**out);
/* Drop an inode no name refers to, with its data, node tree and xattr node. */
extern int f2fs_tx_remove_inode(f2fs_tx*tx,uint32_t ino);
extern int f2fs_tx_trim_inode(f2fs_tx*tx,uint32_t ino,unsigned nodes,bool*more);
extern int f2fs_tx_import_journals(f2fs_tx*tx);
extern int f2fs_tx_get_nat(f2fs_tx*tx,uint32_t nid,f2fs_nat_entry*entry);
extern int f2fs_tx_set_nat(f2fs_tx*tx,uint32_t nid,const f2fs_nat_entry*entry);
extern int f2fs_tx_get_sit(f2fs_tx*tx,uint32_t segno,f2fs_sit_entry*entry);
extern int f2fs_tx_set_sit(f2fs_tx*tx,uint32_t segno,const f2fs_sit_entry*entry);
extern int f2fs_tx_allocate(f2fs_tx*tx,const f2fs_block_owner*owner,uint32_t*address);
extern int f2fs_tx_invalidate(f2fs_tx*tx,uint32_t address);
extern int f2fs_tx_reserve_block(f2fs_tx*tx,uint32_t block);
extern int f2fs_tx_rotate_recovery(f2fs_tx*tx);
extern uint32_t f2fs_reserve(const f2fs_volume*v,const uint8_t*cp);
extern int f2fs_tx_free_room(f2fs_tx*tx,uint32_t*room);
extern int f2fs_tx_check_room(f2fs_tx*tx);
#ifdef WVD_SMALL_STEPS
extern int f2fs_tx_check_types(f2fs_tx*tx);
#endif
extern int f2fs_tx_new_inode_at(f2fs_tx*tx,uint32_t ino,uint8_t**raw);
extern int f2fs_tx_data_block(f2fs_tx*tx,uint32_t ino,uint32_t logical,uint32_t*block);
extern void f2fs_tx_refresh_inode_checksum(f2fs_tx*tx,uint8_t*raw);
extern int f2fs_tx_write_raw_data(f2fs_tx*tx,uint32_t ino,uint32_t logical,const void*page);
extern int f2fs_tx_punch_raw_data(f2fs_tx*tx,uint32_t ino,uint32_t logical);
extern int f2fs_tx_reserve_raw_data(f2fs_tx*tx,uint32_t ino,uint32_t logical);
extern int f2fs_tx_adopt_data(f2fs_tx*tx,uint32_t ino,uint32_t logical,uint32_t block);
extern int f2fs_tx_pack(f2fs_tx*tx);
extern int f2fs_tx_pack_shrink(f2fs_tx*tx,const uint8_t*sb,uint32_t old_crc);
extern int f2fs_tx_resize_pack(f2fs_tx*tx);
extern int f2fs_tx_place_nodes(f2fs_tx*tx);
extern int f2fs_tx_check_parent(f2fs_tx*tx,uint32_t ino,uint32_t logical,
	uint32_t nid,uint16_t index,uint32_t physical);
/* Whether the inode's blocks are pinned in place; a mount may number inodes from nid+2. */
extern bool f2fs_tx_pinned(const f2fs_tx*tx,uint32_t ino);
extern int f2fs_tx_relocate_raw_data(f2fs_tx*tx,uint32_t block,
	const f2fs_block_owner*owner);
extern int f2fs_tx_relocate_raw(f2fs_tx*tx,uint32_t block,
	const f2fs_block_owner*owner);
/* Move every live block of the segment into the logs. ETXTBSY when a pinned file has data in it: then none was moved.
 * After any other error the transaction may only be aborted. */
extern int f2fs_tx_evacuate(f2fs_tx*tx,uint32_t seg);
/* Empty segments when few are free for a write of so many bytes. Takes write_lock. */
extern void f2fs_make_room(optical_super*super,size_t bytes);
#endif
