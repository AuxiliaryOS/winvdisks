/* SPDX-License-Identifier: GPL-2.0-or-later */
#include"ext4.h"
#include<kernel/fs/inode.h>

void ext_nodes_destroy(ext_super*sb){
	ext_node*node;
	while((node=fs_node_first(&sb->nodes))){
		fs_node_erase(&sb->nodes,&node->index);
		if(S_ISREG(node->mode))filemap_destroy(&node->mapping);
		ext_map_drop(node);
		free(node);
	}
	fs_node_index_destroy(&sb->nodes);
}

