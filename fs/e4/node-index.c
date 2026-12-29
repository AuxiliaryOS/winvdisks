/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The index of open inodes: chains in a table that does not grow. */
#include "ext4.h"

#define BUCKETS 256u

static fs_node_entry *entry_of(list *l) { return l ? container_of(l, fs_node_entry, hash) : NULL; }

void *fs_node_find(fs_node_index *index, uint64_t key)
{
    if (index->table.buckets)
        for (list *l = index->table.buckets[key % BUCKETS]; l; l = l->next)
            if (entry_of(l)->key == key)
                return entry_of(l)->value;
    return NULL;
}

static void *from(fs_node_index *index, unsigned bucket)
{
    for (; index->table.buckets && bucket < BUCKETS; bucket++)
        if (index->table.buckets[bucket])
            return entry_of(index->table.buckets[bucket])->value;
    return NULL;
}

void *fs_node_first(fs_node_index *index) { return from(index, 0); }

void *fs_node_next(fs_node_index *index, fs_node_entry *entry)
{
    return entry->hash.next ? entry_of(entry->hash.next)->value : from(index, entry->key % BUCKETS + 1);
}

int fs_node_insert(fs_node_index *index, fs_node_entry *entry, uint64_t key, void *value)
{
    list **head;

    if (!index->table.buckets && !(index->table.buckets = calloc(BUCKETS, sizeof(list *))))
        return ENOMEM;
    head = &index->table.buckets[key % BUCKETS];
    entry->key = key;
    entry->value = value;
    entry->indexed = true;
    entry->hash.prev = NULL;
    entry->hash.next = *head;
    if (*head)
        (*head)->prev = &entry->hash;
    *head = &entry->hash;
    return 0;
}

void fs_node_erase(fs_node_index *index, fs_node_entry *entry)
{
    if (!entry->indexed)
        return;
    if (entry->hash.prev)
        entry->hash.prev->next = entry->hash.next;
    else
        index->table.buckets[entry->key % BUCKETS] = entry->hash.next;
    if (entry->hash.next)
        entry->hash.next->prev = entry->hash.prev;
    entry->indexed = false;
}

void fs_node_index_destroy(fs_node_index *index)
{
    free(index->table.buckets);
    index->table.buckets = NULL;
}
