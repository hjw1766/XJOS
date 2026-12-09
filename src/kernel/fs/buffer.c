#include <fs/buffer.h>
#include <xjos/memory.h>
#include <xjos/debug.h>
#include <xjos/task.h>
#include <xjos/assert.h>
#include <xjos/string.h>
#include <drivers/device.h>
#include <xjos/errno.h>


#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

// hash
static list_t *hash_table;   // hash table
static u32 hash_mask;
static u32 hash_size;

static buffer_t *buffer_start;
static u32 buffer_count = 0;

// current buffer ptr
static buffer_t *buffer_ptr;
// current data buffer ptr
static void *buffer_data;

static list_t free_list;    // cache free list(LRU)
static list_t dirty_list;   // cache dirty list [新增: 脏缓冲链表]
static list_t wait_list;    // wait list

// one lock for the cache structures: hash buckets, free/dirty/wait lists and
// the reference counts that decide which list a buffer sits on.  It is never
// held while waiting for a task or for disk I/O.
static mutex_t cache_lock;

/**
 * hash function
 */
static u32 hash_fn(dev_t dev, idx_t block) {
    u32 key = dev ^ block;
    key += ~(key << 15);
    key ^= (key >> 10);
    key += (key << 3);
    key ^= (key >> 6);
    key += ~(key << 11);
    key ^= (key >> 16);
    return key & hash_mask;
}


/**
 * hash table handle
 */

static buffer_t *get_from_hash_table(dev_t dev, idx_t block) {
    u32 idx = hash_fn(dev, block);
    list_t *list = &hash_table[idx];

    // traverse bucket - list
    for (list_node_t *node = list->head.next; node != &list->head; node = node->next) {
        buffer_t *bf = list_entry(node, buffer_t, hnode);
        if (bf->dev == dev && bf->block == block) {
            return bf;
        }
    }
    return NULL;
}


static void hash_insert(buffer_t *bf) {
    u32 idx = hash_fn(bf->dev, bf->block);
    list_t *list = &hash_table[idx];
    // insert to head, locality
    list_push(list, &bf->hnode);
}


static void hash_remove(buffer_t *bf) {
    // bf exists in hash table
    if (bf->hnode.next && bf->hnode.prev) {
        list_remove(&bf->hnode);
    }
}


/**
 * buffer alloc and control
 */

static buffer_t *get_new_buffer() {
    buffer_t *bf = NULL;

    if ((u32)buffer_ptr + sizeof(buffer_t) < (u32)buffer_data) {
        bf = buffer_ptr;
        bf->data = buffer_data;
        bf->dev = EOF;
        bf->block = 0;
        bf->count = 0;
        bf->dirty = false;
        bf->valid = false;
        list_node_init(&bf->hnode);
        list_node_init(&bf->lru_node);
        list_node_init(&bf->dirty_node);
        mutex_init(&bf->lock);
        
        buffer_count++;
        buffer_ptr++;
        buffer_data -= BLOCK_SIZE;
    }
    return bf;
}


static buffer_t *get_free_buffer() {
    buffer_t *bf = NULL;
    while (true) {
        // 1. try to get new buffer
        bf = get_new_buffer();
        if (bf) {
            return bf;
        }

        // 2. LRU back replace
        if (!list_empty(&free_list)) {
            bf = list_entry(list_popback(&free_list), buffer_t, lru_node);
            
            if (bf->dirty) {
                // must write back first; if the disk refuses, do not reuse
                // this buffer or the only copy of the block is lost
                if (bwrite(bf) < 0)
                    return NULL;
            }
            hash_remove(bf);

            bf->valid = false;
            bf->dirty = false;  // 多余操作
            return bf;
        }

        // 3. wait for buffer release
        task_block(running_task(), &wait_list, TASK_WAITING, TIMELESS);
    }
}


/**
 * buffer kernel API
 */

buffer_t *getblk(dev_t dev, idx_t block) {
    mutex_lock(&cache_lock);

    buffer_t *bf = get_from_hash_table(dev, block);
    if (bf) {
        // cache hit
        bf->count++;
        if (bf->count == 1) {
            // 被复用
            list_remove(&bf->lru_node);
        }
        mutex_unlock(&cache_lock);
        return bf;
    }

    mutex_unlock(&cache_lock);

    // cache miss: get_free_buffer() may sleep on wait_list, so the cache lock
    // must not be held here
    bf = get_free_buffer();
    if (!bf)
        return NULL;

    assert(bf->count == 0);
    assert(bf->dirty == false);

    bf->count = 1;
    bf->dev = dev;
    bf->block = block;

    mutex_lock(&cache_lock);
    hash_insert(bf);
    mutex_unlock(&cache_lock);

    return bf;
}


buffer_t *bread(dev_t dev, idx_t block) {
    buffer_t *bf = getblk(dev, block);
    if (!bf)
        return NULL;

    if (bf->valid)
        return bf;

    mutex_lock(&bf->lock);
    if (!bf->valid) {
        // read disk
        err_t ret = device_request(bf->dev, bf->data, BLOCK_SECS, bf->block * BLOCK_SECS, 0, REQ_READ);
        if (ret < 0) {
            mutex_unlock(&bf->lock);
            LOGK("bread: block %d on device %d failed: %d", bf->block, bf->dev, ret);
            hash_remove(bf);
            bdirty(bf, false);
            bf->valid = false;
            bf->count--;
            brelse(bf);
            return NULL;
        }

        bdirty(bf, false);
        bf->valid = true;
    }

    mutex_unlock(&bf->lock);
    return bf;
}


err_t bwrite(buffer_t *bf) {
    assert(bf);

    mutex_lock(&bf->lock);

    if (!bf->dirty) {     // no need to write
        mutex_unlock(&bf->lock);
        return EOK;
    }

    // write to disk
    err_t ret = device_request(bf->dev, bf->data, BLOCK_SECS, bf->block * BLOCK_SECS, 0, REQ_WRITE);
    if (ret < 0) {
        // keep the buffer dirty: the data on disk is stale
        mutex_unlock(&bf->lock);
        LOGK("bwrite: block %d on device %d failed: %d", bf->block, bf->dev, ret);
        return -EIO;
    }

    bdirty(bf, false);
    bf->valid = true;

    mutex_unlock(&bf->lock);
    return EOK;
} 


void brelse(buffer_t *bf) {
    if (!bf)
        return;

    mutex_lock(&cache_lock);

    bf->count--;
    assert(bf->count >= 0);

    if (bf->count == 0) {
        // 只要引用归零， 就放入 free_list
        list_push(&free_list, &bf->lru_node);
        // wake-up waiters
        if (!list_empty(&wait_list)) {
            // wake up one waiting task
            task_t *task = list_entry(list_pop(&wait_list), task_t, node);
            task_unblock(task, EOK);
        }
    }

    mutex_unlock(&cache_lock);
}


void bsync() {
    // [修改] 优化后的 sync，只处理脏链表
    buffer_t *bf = NULL;
    int flushed_count = 0; // 新增统计
    int failed_count = 0;
    list_node_t *node = dirty_list.head.next;
    while (node != &dirty_list.head) {
        bf = list_entry(node, buffer_t, dirty_node);
        node = node->next; // 先保存下一个节点，防止 bwrite 修改链表

        if (bwrite(bf) < 0)
            failed_count++;
        else
            flushed_count++;
    }

    if (flushed_count > 0) {
        LOGK("bsync: [Dirty List Logic] Flushed %d blocks to disk.\n", flushed_count);
    }
    if (failed_count > 0) {
        LOGK("bsync: %d blocks could not be written back.\n", failed_count);
    }
}


void bdirty(buffer_t *bf, bool dirty) {
    mutex_lock(&cache_lock);

    if (bf->dirty == dirty) {
        mutex_unlock(&cache_lock);
        return;
    }

    if (dirty) {
        // 变脏
        if (!bf->dirty_node.prev && !bf->dirty_node.next) {
            list_push(&dirty_list, &bf->dirty_node);
        }
    } else {
        // 变干净
        if (bf->dirty_node.prev && bf->dirty_node.next) {
            list_remove(&bf->dirty_node);
            list_node_init(&bf->dirty_node);
        }
    }
    bf->dirty = dirty;

    mutex_unlock(&cache_lock);
}


/**
 * init
 */

void buffer_init() {
    LOGK("buffer_init: init...\n");

    mutex_init(&cache_lock);

    list_init(&free_list);
    list_init(&dirty_list); // [新增] 初始化脏链表
    list_init(&wait_list);

    u32 total_mem_size = KERNEL_BUFFER_SIZE;
    u32 entry_size = sizeof(buffer_t) + BLOCK_SIZE;
    u32 max_buffers = total_mem_size / entry_size;
    
    LOGK("buffer_init: estimated max buffers = %d\n", max_buffers);
    hash_size = 1;
    while (hash_size < max_buffers)
        hash_size <<= 1;    // bucket >= max_buffers
    
    hash_mask = hash_size - 1;
    LOGK("buffer_init: hash table size = %d, mask = 0x%x\n", hash_size, hash_mask);

    hash_table = (list_t *)KERNEL_BUFFER_MEM; 
    u32 hash_table_bytes = hash_size * sizeof(list_t);

    for (u32 i = 0; i < hash_size; i++) {
        list_init(&hash_table[i]);
    }

    buffer_start = (buffer_t *)(KERNEL_BUFFER_MEM + hash_table_bytes);
    buffer_ptr = buffer_start;

    buffer_data = (void *)(KERNEL_BUFFER_MEM + KERNEL_BUFFER_SIZE - BLOCK_SIZE);
    assert((u32)buffer_ptr < (u32)buffer_data);
}
