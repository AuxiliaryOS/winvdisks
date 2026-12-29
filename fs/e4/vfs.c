/* SPDX-License-Identifier: GPL-2.0-or-later */
#include"ext4.h"
#include<kernel/fs/fiemap.h>
#include<kernel/core/sections.h>
#include<kernel/core/initdata.h>
#include<kernel/task/signal.h>

static int ext_quota_check_node(ext_node*node){
	if(!node||!node->sb)return 0;
	return ext_quota_check_ids(node->sb,node->uid,node->gid,node->projid);
}

int ext_close_cb(file*fo){
	ext_super*sb=ext_file_super(fo);
	ext_node*node=ext_file_node(fo);
	bool tx=false;
	int r=0,ur;
	if(unlikely(!fo))RET(EINVAL);
	fo->userdata=NULL;
	if(!node)return 0;
	if(sb)mutex_lock_uninterruptible(&sb->lock);
	if(sb&&!sb->read_only){
		r=ext_txn_begin(sb);
		tx=!r;
	}
	ur=ext_node_unref_locked(node);
	if(!r&&ur)r=ur;
	if(tx){
		if(!r)r=ext_txn_commit(sb);
		else ext_txn_abort(sb,r);
	}
	if(sb)mutex_unlock(&sb->lock);
	return r;
}

int ext_readdir_cb(file*fo,size_t index,char*name,size_t len,file_dirent_info*info){
	ext_super*sb=ext_file_super(fo);
	ext_node*dir=ext_file_node(fo);
	ext_dirloc loc;
	int r;
	if(unlikely(!fo||!name||!len||!sb||!dir))RET(EINVAL);
	mutex_lock_uninterruptible(&sb->lock);
	r=ext_dir_nth(dir,index,&loc);
	if(!r){
		if(strlcpy(name,loc.name,len)>=len){r=ENAMETOOLONG;goto done;}
		info->ino=loc.ino;
		switch(loc.file_type){
			case EXT_FT_REG_FILE:info->type=FILE_DT_REG;break;
			case EXT_FT_DIR:info->type=FILE_DT_DIR;break;
			case EXT_FT_CHRDEV:info->type=FILE_DT_CHR;break;
			case EXT_FT_BLKDEV:info->type=FILE_DT_BLK;break;
			case EXT_FT_FIFO:info->type=FILE_DT_FIFO;break;
			case EXT_FT_SOCK:info->type=FILE_DT_SOCK;break;
			case EXT_FT_SYMLINK:info->type=FILE_DT_LNK;break;
			default:break;
		}
	}
done:
	mutex_unlock(&sb->lock);
	return r;
}

int ext_remove_cb(file*fo){
	ext_super*sb=ext_file_super(fo);
	ext_node*node=ext_file_node(fo),*dir;
	ext_dirloc loc;
	bool tx=false;
	int r;
	if(unlikely(!fo||!sb||!node||node->ino==EXT_ROOT_INO))RET(EINVAL);
	mutex_lock_uninterruptible(&sb->lock);
	if(unlikely(sb->read_only)){
		r=EROFS;
		goto out;
	}
	if(unlikely(ext_node_deep_extent(node))){
		r=ENOTSUP;
		goto out;
	}
	if(unlikely(node->unlinked)){
		r=ENOENT;
		goto out;
	}
	if(unlikely((r=ext_txn_begin(sb))!=0))goto out;
	tx=true;
	dir=fo->parent?ext_node_ref(ext_file_node(fo->parent)):NULL;
	if(unlikely(!dir||dir->sb!=sb)){
		r=EIO;
		goto put_dir;
	}
	if(unlikely((r=ext_dir_check_mutable(dir))!=0))goto put_dir;
	if(unlikely((r=ext_quota_check_ids(sb,node->uid,node->gid,
		node->projid))!=0))goto put_dir;
	if(unlikely((r=ext_quota_check_ids(sb,dir->uid,dir->gid,
		dir->projid))!=0))goto put_dir;
	r=ext_dir_find(dir,fo->name,&loc);
	if(!r&&loc.ino!=node->ino)r=ENOENT;
	if(!r&&ext_node_is_dir(node))r=ext_dir_empty(node);
	if(!r&&!sb->journal_active&&ext_node_is_dir(node)&&node->links==1)r=ENOTSUP;
	if(!r&&ext_node_is_dir(node)&&unlikely(!dir->links))r=EIO;
	if(!r)r=ext_dir_delete(dir,&loc);
	if(!r)r=ext_order(sb);
	if(!r){
		if(ext_node_is_dir(node)&&(sb->journal_active||node->links<=2))node->links=0;
		else if(node->links)node->links--;
		node->unlinked=!node->links;
		if(node->unlinked)r=ext_orphan_add(node);
		else{
			ext_inode_times_touch(node,false,true);
			r=ext_inode_sync(node);
		}
	}
	if(!r&&ext_node_is_dir(node))r=ext_order(sb);
	if(!r){
		if(ext_node_is_dir(node)&&!node->links)ext_dir_link_dec(dir);
		ext_inode_times_touch(dir,true,true);
		r=ext_inode_sync(dir);
	}
	put_dir:
	if(dir){
		int ur=ext_node_unref_locked(dir);
		if(!r&&ur)r=ur;
	}
out:
	if(tx){
		if(!r)r=ext_txn_commit(sb);
		else ext_txn_abort(sb,r);
	}
	mutex_unlock(&sb->lock);
	return r;
}

static int ext_directory_cycle(ext_node*node,ext_node*target){
	ext_super*sb=node->sb;
	ext_node*cur;
	ext_dirloc dotdot;
	uint32_t ino=target->ino;
	unsigned walked=0;
	int r=0;
	if(!ext_node_is_dir(node))return 0;
	while(ino!=EXT_ROOT_INO){
		if(ino==node->ino)RET(EINVAL);
		if(unlikely(++walked>sb->inode_count))RET(ELOOP);
		if((r=ext_node_get(sb,ino,0,NULL,&cur)))return r;
		r=ext_dir_find(cur,"..",&dotdot);
		ext_node_unref_locked(cur);
		if(r)return r;
		if(unlikely(!dotdot.ino||dotdot.ino==ino))RET(EIO);
		ino=dotdot.ino;
	}
	return ino==node->ino?EINVAL:0;
}

static int ext_exchange(ext_node*node,ext_node*victim,ext_node*old_dir,ext_node*new_dir,
	const ext_dirloc*src,const ext_dirloc*dst,const char*old_name,const char*name){
	bool cross=old_dir!=new_dir;
	bool src_dir=ext_node_is_dir(node),dst_dir=ext_node_is_dir(victim);
	int delta=dst_dir-src_dir;
	int r;
	if((r=ext_directory_cycle(victim,old_dir)))return r;
	if(cross&&delta){
		ext_node*gain=delta>0?old_dir:new_dir;
		ext_node*lose=delta>0?new_dir:old_dir;
		if(unlikely(!lose->links))return EIO;
		if(unlikely(!ext_dir_link_inc_allowed(gain)))return EMLINK;
	}
	r=ext_dir_replace(old_dir,src,victim->ino,ext_node_file_type(victim));
	if(r)return r;
	if((r=ext_dir_replace(new_dir,dst,node->ino,ext_node_file_type(node))))goto failed;
	if(cross&&src_dir&&(r=ext_dir_set_parent(node,new_dir->ino)))goto failed;
	if(cross&&dst_dir&&(r=ext_dir_set_parent(victim,old_dir->ino)))goto failed;
	if(cross&&delta){
		if(delta>0){
			ext_dir_link_inc(old_dir);
			ext_dir_link_dec(new_dir);
		}else{
			ext_dir_link_dec(old_dir);
			ext_dir_link_inc(new_dir);
		}
	}
	node->parent_ino=new_dir->ino,victim->parent_ino=old_dir->ino;
	strlcpy(node->name,name,sizeof(node->name));
	strlcpy(victim->name,old_name,sizeof(victim->name));
	ext_inode_times_touch(node,false,true);
	if((r=ext_inode_sync(node)))goto failed;
	ext_inode_times_touch(victim,false,true);
	if((r=ext_inode_sync(victim)))goto failed;
	ext_inode_times_touch(old_dir,true,true);
	if((r=ext_inode_sync(old_dir)))goto failed;
	if(new_dir!=old_dir){
		ext_inode_times_touch(new_dir,true,true);
		if((r=ext_inode_sync(new_dir)))goto failed;
	}
	return 0;
failed:
	return r;
}

int ext_rename_cb(file*fo,file*folder,const char*name,file*target,unsigned flags){
	ext_super*sb=ext_file_super(fo);
	ext_node*node=ext_file_node(fo),*new_dir=ext_file_node(folder);
	ext_node*old_dir=NULL,*victim=NULL;
	file*old_parent_file=NULL;
	ext_dirloc src,dst;
	bool published=false,cross;
	bool invalid;
	bool tx=false;
	int r,ur;
	invalid=!fo||!folder||!name||!name[0]||!sb||!node||!new_dir||node->ino==EXT_ROOT_INO;
	if(unlikely(invalid))RET(EINVAL);
	if(fo->alias_of)node=ext_file_node(fo->alias_of);
	if(folder->alias_of)new_dir=ext_file_node(folder->alias_of);
	if(new_dir->sb!=sb)RET(EXDEV);
	mutex_lock_uninterruptible(&sb->lock);
	if(unlikely(sb->read_only)){
		r=EROFS;
		goto out;
	}
	if(unlikely(ext_node_deep_extent(node))){
		r=ENOTSUP;
		goto out;
	}
	if(unlikely((r=ext_txn_begin(sb))!=0))goto out;
	tx=true;
	if(unlikely((r=ext_directory_cycle(node,new_dir))!=0))goto out;
	if(!sb->journal_active&&ext_node_is_dir(node)&&node->links==1){r=ENOTSUP;goto out;}
	old_dir=fo->parent?ext_node_ref(ext_file_node(fo->parent)):NULL;
	if(unlikely(!old_dir||old_dir->sb!=sb)){
		r=EIO;
		goto out;
	}
	cross=old_dir->ino!=new_dir->ino;
	if(unlikely((r=ext_dir_check_mutable(old_dir))!=0))goto out;
	if(unlikely((r=ext_dir_check_mutable(new_dir))!=0))goto out;
	if(cross&&ext_node_is_dir(node)&&
		unlikely((r=ext_dir_check_mutable(node))!=0))goto out;
	if(unlikely((r=ext_quota_check_node(node))!=0))goto out;
	if(unlikely((r=ext_quota_check_node(old_dir))!=0))goto out;
	if(unlikely((r=ext_quota_check_node(new_dir))!=0))goto out;
	if(((old_dir->flags&EXT_ENCRYPT_FL)&&
		!fscrypt_keyring_contains(&sb->keys,old_dir->crypt.policy.key_reference))||
		((new_dir->flags&EXT_ENCRYPT_FL)&&
		!fscrypt_keyring_contains(&sb->keys,new_dir->crypt.policy.key_reference))){
		r=ENOKEY;
		goto out;
	}
	if((r=ext_crypt_check_child(new_dir,node)))goto out;
	if(unlikely((r=ext_dir_find(old_dir,fo->name,&src))!=0||src.ino!=node->ino)){
		if(!r)r=ENOENT;
		goto out;
	}
	r=ext_dir_find(new_dir,name,&dst);
	if(!r){
		if(flags&FILE_RENAME_NOREPLACE){r=EEXIST;goto out;}
		if((flags&FILE_RENAME_EXCHANGE)&&(!target||dst.ino!=target->ino)){r=ENOENT;goto out;}
		if(dst.ino==node->ino)goto out;
		if((r=ext_node_get(sb,dst.ino,new_dir->ino,name,&victim)))goto out;
		if(unlikely((r=ext_quota_check_node(victim))!=0))goto out;
		{
			perm_cred cred;
			perm_cred_current(&cred);
			if((r=file_rename_target_check_cred(
				&cred,new_dir->uid,new_dir->mode,victim->uid))!=0)goto out;
		}
		if(flags&FILE_RENAME_EXCHANGE){
			if(cross&&ext_node_is_dir(victim)&&
				unlikely((r=ext_dir_check_mutable(victim))!=0))goto out;
			r=ext_exchange(node,victim,old_dir,new_dir,&src,&dst,fo->name,name);
			if(r)goto out;
			goto success;
		}
		if(ext_node_is_dir(victim)!=ext_node_is_dir(node)){
			r=ext_node_is_dir(victim)?EISDIR:ENOTDIR;
			goto out;
		}
		if(unlikely(ext_node_deep_extent(victim))){
			r=ENOTSUP;
			goto out;
		}
		if(ext_node_is_dir(victim)&&unlikely((r=ext_dir_empty(victim))!=0))goto out;
		if(unlikely(ext_node_is_dir(node)&&!old_dir->links)){
			r=EIO;
			goto out;
		}
		if(!sb->journal_active){
			if(ext_node_is_dir(node))ext_dir_link_inc(node);
			else node->links++;
			if(unlikely((r=ext_inode_sync(node))!=0||(r=ext_order(sb))!=0))goto corrupt;
		}
		r=ext_dir_replace(new_dir,&dst,node->ino,ext_node_file_type(node));
		if(!r){
			published=true;
			if(unlikely((r=ext_order(sb))!=0))goto corrupt;
			if(ext_node_is_dir(victim))victim->links=0;
			else if(victim->links)victim->links--;
			victim->unlinked=!victim->links;
			if(victim->unlinked)r=ext_orphan_add(victim);
			else{
				ext_inode_times_touch(victim,false,true);
				r=ext_inode_sync(victim);
			}
			if(unlikely(r!=0))goto corrupt;
		}
	}else if(r==ENOENT){
		if(flags&FILE_RENAME_EXCHANGE)goto out;
		if(unlikely(ext_node_is_dir(node)&&cross&&
			(!old_dir->links||!ext_dir_link_inc_allowed(new_dir)))){
			r=!old_dir->links?EIO:EMLINK;
			goto out;
		}
		if(!sb->journal_active){
			if(ext_node_is_dir(node))ext_dir_link_inc(node);
			else node->links++;
			r=ext_inode_sync(node);
			if(!r&&cross&&ext_node_is_dir(node)){
				ext_dir_link_inc(new_dir);
				r=ext_inode_sync(new_dir);
			}
			if(!r)r=ext_order(sb);
			if(unlikely(r))goto corrupt;
		}
		sb->dir_written=false;
		r=ext_dir_add(new_dir,name,node->ino,ext_node_file_type(node),&dst);
		if(!r)published=true;
		else if(!sb->journal_active&&!sb->dir_written){	/* the name is nowhere */
			if(ext_node_is_dir(node))ext_dir_link_dec(node);
			else node->links--;
			(void)ext_inode_sync(node);
			if(cross&&ext_node_is_dir(node)){
				ext_dir_link_dec(new_dir);
				(void)ext_inode_sync(new_dir);
			}
		}
	}
	if(unlikely(r))goto out;
	if(cross&&ext_node_is_dir(node)&&unlikely((r=ext_dir_set_parent(node,new_dir->ino))!=0))goto corrupt;
	if(unlikely((r=ext_order(sb))!=0))goto corrupt;
	if(unlikely((r=ext_dir_delete(old_dir,&src))!=0))goto corrupt;
	if(unlikely((r=ext_order(sb))!=0))goto corrupt;
	if(ext_node_is_dir(node)&&(cross||victim)){
		ext_dir_link_dec(old_dir);
		if(cross&&!victim&&sb->journal_active)ext_dir_link_inc(new_dir);
	}
	if(!sb->journal_active){
		if(ext_node_is_dir(node))ext_dir_link_dec(node);
		else node->links--;
	}
	ext_inode_times_touch(node,false,true);
	if(unlikely((r=ext_inode_sync(node))!=0))goto corrupt;
	ext_inode_times_touch(old_dir,true,true);
	if(unlikely((r=ext_inode_sync(old_dir))!=0))goto corrupt;
	if(cross){
		ext_inode_times_touch(new_dir,true,true);
		if(unlikely((r=ext_inode_sync(new_dir))!=0))goto corrupt;
	}
	node->parent_ino=new_dir->ino;
	strlcpy(node->name,name,sizeof(node->name));
success:
	if(cross){
		old_parent_file=fo->parent;
		fo->parent=file_ref(folder);
	}
	strlcpy(fo->name,name,sizeof(fo->name));
	r=0;goto out;
corrupt:
	if(published){
		log_error("rename of inode %u was only partially committed",node->ino);
	}
out:
	if(victim){
		ur=ext_node_unref_locked(victim);
		if(!r&&ur)r=ur;
	}
	if(old_dir){
		ur=ext_node_unref_locked(old_dir);
		if(!r&&ur)r=ur;
	}
	if(tx){
		if(!r)r=ext_txn_commit(sb);
		else ext_txn_abort(sb,r);
	}
	mutex_unlock(&sb->lock);
	if(old_parent_file)file_unref(old_parent_file);
	return r;
}

static int ext_move_cb(file*fo,file*folder){
	if(unlikely(!ext_file_node(fo)))RET(EINVAL);
	return ext_rename_cb(fo,folder,fo->name,NULL,0);
}

int ext_link_cb(file*source,file*parent,const char*name){
	ext_node*node=ext_file_node(source),*dir=ext_file_node(parent);
	ext_super*sb=ext_file_super(parent);
	uint32_t old_ctime_nsec=0;
	int64_t old_ctime=0;
	bool tx=false;
	int r=0;
	if(!node||!dir||!sb||node->sb!=sb)return EXDEV;
	mutex_lock_uninterruptible(&sb->lock);
	if(sb->read_only)r=EROFS;
	else if(!node->links||node->unlinked)r=ENOENT;
	else if(node->links==UINT16_MAX)r=EMLINK;
	else if((node->flags&EXT_ENCRYPT_FL)&&
		!fscrypt_keyring_contains(&sb->keys,node->crypt.policy.key_reference))r=ENOKEY;
	else if(!(r=ext_crypt_check_child(dir,node))){
		if((r=ext_dir_check_mutable(dir))!=0)goto out;
		if((r=ext_quota_check_node(dir))!=0)goto out;
		if((r=ext_txn_begin(sb))!=0)goto out;
		tx=true;
		old_ctime=node->ctime,old_ctime_nsec=node->ctime_nsec;
		r=ext_dir_add(dir,name,node->ino,ext_node_file_type(node),NULL);
		if(r)goto out;
		node->links++;
		ext_inode_times_touch(node,false,true);
		r=ext_inode_sync(node);
		if(r){
			node->links--;
			node->ctime=old_ctime,node->ctime_nsec=old_ctime_nsec;
			goto out;
		}
		ext_inode_times_touch(dir,true,true);
		r=ext_inode_sync(dir);
	}
out:
	if(tx){
		if(!r)r=ext_txn_commit(sb);
		else ext_txn_abort(sb,r);
	}
	mutex_unlock(&sb->lock);
	return r;
}

static int ext_get_nlink(file*fo,unsigned*links){
	ext_node*node=ext_file_node(fo);
	if(!node||!links)return EINVAL;
	mutex_lock_uninterruptible(&node->sb->lock);
	*links=node->links;
	mutex_unlock(&node->sb->lock);
	return 0;
}

int ext_sync_cb(filesystem*fs){
	ext_super*sb=fs?fs->userdata:NULL;
	int r;
	if(unlikely(!sb))RET(EINVAL);
	mutex_lock_uninterruptible(&sb->lock);
	r=ext_super_sync(sb,false);
	if(!r&&(!sb->read_only||sb->error_seen))r=ext_flush_media(sb);
	/*
	 * An error made the volume read-only: it was told to that caller alone, and
	 * metadata still dirty is never written. Record it for every open file, here
	 * and not as this call's result, which an unmount would fail over.
	 */
	if(sb->fallback_untold&&sb->read_only&&!sb->fallback_read_only){
		sb->fallback_untold=false;
		filesystem_writeback_failed(fs,EIO);
	}
	mutex_unlock(&sb->lock);
	return r;
}

