#ifndef XJOS_BUFFER_H
#define XJOS_BUFFER_H

#include <xjos/types.h>
#include <fs/fs.h>
#include <xjos/list.h>
#include <xjos/mutex.h>

#define BLOCK_SIZE 1024                       // 块大小
#define SECTOR_SIZE 512
#define BLOCK_SECS (BLOCK_SIZE / SECTOR_SIZE) // 1 block = 2 sectors

typedef struct buffer_t {
    char *data;             // buffer data ptr
    dev_t dev;              // device number
    idx_t block;            // block number
    int count;              // reference count
    list_node_t hnode;      // hash list node

    list_node_t lru_node;   // node for free_list (idle buffers, count == 0)
    list_node_t dirty_node; // node for dirty_list (all dirty buffers)

    mutex_t lock;           // per-buffer I/O lock (outer to cache_lock)
    bool dirty;             // has been modified
    bool valid;             // has been read from disk
    u32 dirty_seq;          // incremented on every dirty mark (guards writeback)
    u32 sync_gen;           // last bsync pass that attempted this buffer
} buffer_t;

void bdirty(buffer_t *bf, bool dirty);

buffer_t *getblk(dev_t dev, idx_t block);
buffer_t *bread(dev_t dev, idx_t block);
err_t bwrite(buffer_t *bf);
void brelse(buffer_t *bf);

void buffer_init();

void bsync();

#endif // XJOS_BUFFER_H
