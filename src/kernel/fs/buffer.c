#include <fs/buffer.h>
#include <xjos/memory.h>
#include <xjos/debug.h>
#include <xjos/task.h>
#include <xjos/interrupt.h>
#include <xjos/wait.h>
#include <xjos/assert.h>
#include <xjos/string.h>
#include <drivers/device.h>
#include <xjos/errno.h>

#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

// Lock hierarchy (strict, never inverted):
//   1. bf->lock    (outer: held during disk I/O in bread/bwrite)
//   2. cache_lock  (inner: protects hash_table, free_list, dirty_list,
//                   buffer_ptr/buffer_data, bf->count/dev/block/dirty/valid/dirty_seq;
//                   NEVER held across device_request() or wait_queue_sleep_locked())
//   3. irqsave()   (leaf: protects buffer_waiters sleep/wake & free_seq snapshot)

static list_t *hash_table;
static u32 hash_mask;
static u32 hash_size;

static buffer_t *buffer_start;
static u32 buffer_count = 0;

static buffer_t *buffer_ptr;
static void *buffer_data;

static list_t free_list;           // idle buffers (count == 0), head=MRU, tail=LRU
static list_t dirty_list;          // all dirty buffers
static wait_queue_t buffer_waiters; // tasks waiting for any buffer to become idle
static volatile u32 free_seq = 0;  // bumped when a buffer returns to free_list
static u32 bsync_gen = 0;          // monotonic pass counter for bsync()

static mutex_t cache_lock;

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

static buffer_t *get_from_hash_table(dev_t dev, idx_t block) {
    u32 idx = hash_fn(dev, block);
    list_t *list = &hash_table[idx];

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
    list_push(list, &bf->hnode);
}

static void hash_remove(buffer_t *bf) {
    if (bf->hnode.next && bf->hnode.prev) {
        list_remove(&bf->hnode);
    }
}

static void bdirty_locked(buffer_t *bf, bool dirty) {
    if (dirty) {
        bf->dirty = true;
        bf->dirty_seq++;
        if (!bf->dirty_node.prev && !bf->dirty_node.next) {
            list_push(&dirty_list, &bf->dirty_node);
        }
    } else {
        bf->dirty = false;
        if (bf->dirty_node.prev && bf->dirty_node.next) {
            list_remove(&bf->dirty_node);
        }
    }
}

static buffer_t *get_new_buffer_locked(void) {
    buffer_t *bf = NULL;

    if ((u32)buffer_ptr + sizeof(buffer_t) <= (u32)buffer_data) {
        bf = buffer_ptr;
        bf->data = buffer_data;
        bf->dev = EOF;
        bf->block = 0;
        bf->count = 0;
        bf->dirty = false;
        bf->valid = false;
        bf->dirty_seq = 0;
        bf->sync_gen = 0;
        list_node_init(&bf->hnode);
        list_node_init(&bf->lru_node);
        list_node_init(&bf->dirty_node);
        mutex_init(&bf->lock);

        buffer_count++;
        buffer_ptr++;
        buffer_data = (char *)buffer_data - BLOCK_SIZE;
    }
    return bf;
}

static buffer_t *find_lru_clean_locked(void) {
    for (list_node_t *node = free_list.head.prev; node != &free_list.head; node = node->prev) {
        buffer_t *bf = list_entry(node, buffer_t, lru_node);
        if (!bf->dirty)
            return bf;
    }
    return NULL;
}

buffer_t *getblk(dev_t dev, idx_t block) {
    while (true) {
        mutex_lock(&cache_lock);

        // 1. Always check hash table under cache_lock (also re-checked after
        //    waking from sleep or flushing a dirty victim).
        buffer_t *bf = get_from_hash_table(dev, block);
        if (bf) {
            bool from_free = (bf->count == 0);
            if (from_free) {
                assert(bf->lru_node.next && bf->lru_node.prev);
                list_remove(&bf->lru_node);
            }
            bf->count++;
            // Relay wakeup if we did not consume from free_list while free buffers exist.
            if (!from_free && !list_empty(&free_list)) {
                wait_queue_wake_one(&buffer_waiters, EOK);
            }
            mutex_unlock(&cache_lock);
            return bf;
        }

        // 2. Allocate a fresh never-used buffer from the pool.
        bf = get_new_buffer_locked();
        if (bf) {
            bf->count = 1;
            bf->dev = dev;
            bf->block = block;
            bf->valid = false;
            bf->dirty = false;
            bf->dirty_seq = 0;
            bf->sync_gen = 0;
            hash_insert(bf);
            mutex_unlock(&cache_lock);
            return bf;
        }

        // 3. Reclaim the oldest clean idle buffer from the LRU tail.
        bf = find_lru_clean_locked();
        if (bf) {
            assert(bf->count == 0);
            assert(!bf->dirty);
            assert(!bf->dirty_node.prev && !bf->dirty_node.next);
            assert(bf->lock.holder == NULL);
            list_remove(&bf->lru_node);
            hash_remove(bf);
            bf->count = 1;
            bf->dev = dev;
            bf->block = block;
            bf->valid = false;
            bf->dirty = false;
            bf->dirty_seq = 0;
            bf->sync_gen = 0;
            hash_insert(bf);
            mutex_unlock(&cache_lock);
            return bf;
        }

        // 4. All idle buffers are dirty: pin the oldest dirty victim while keeping
        //    its hash identity intact, release cache_lock, flush it, then drop
        //    the pin and re-check from step 1.
        if (!list_empty(&free_list)) {
            buffer_t *victim = list_entry(free_list.head.prev, buffer_t, lru_node);
            assert(victim->count == 0);
            assert(victim->dirty);
            list_remove(&victim->lru_node);
            victim->count = 1;
            mutex_unlock(&cache_lock);

            err_t wret = bwrite(victim);
            brelse(victim);
            if (wret < EOK)
                return NULL;
            continue;
        }

        // 5. Cache exhausted: release cache_lock and sleep on buffer_waiters
        //    without lost wakeup using free_seq + irqsave().
        u32 seq = free_seq;
        mutex_unlock(&cache_lock);

        irqsave_t saved = irqsave();
        if (free_seq == seq && list_empty(&free_list)) {
            err_t rc = wait_queue_sleep_locked(&buffer_waiters, WAIT_UNINTERRUPTIBLE, TIMELESS);
            assert(rc == EOK);
        }
        irqrestore(saved);
    }
}

buffer_t *bread(dev_t dev, idx_t block) {
    buffer_t *bf = getblk(dev, block);
    if (!bf)
        return NULL;

    mutex_lock(&bf->lock);
    if (!bf->valid) {
        err_t ret = device_request(bf->dev, bf->data, BLOCK_SECS,
                                   bf->block * BLOCK_SECS, 0, REQ_READ);
        if (ret < 0) {
            LOGK("bread: block %d on device %d failed: %d\n", bf->block, bf->dev, ret);
            mutex_lock(&cache_lock);
            bdirty_locked(bf, false);
            bf->valid = false;
            if (bf->count == 1) {
                hash_remove(bf);
                bf->dev = EOF;
                bf->block = 0;
            }
            mutex_unlock(&cache_lock);
            mutex_unlock(&bf->lock);
            brelse(bf);
            return NULL;
        }

        mutex_lock(&cache_lock);
        bdirty_locked(bf, false);
        bf->valid = true;
        mutex_unlock(&cache_lock);
    }

    mutex_unlock(&bf->lock);
    return bf;
}

err_t bwrite(buffer_t *bf) {
    assert(bf != NULL);
    assert(bf->count > 0);

    mutex_lock(&bf->lock);

    mutex_lock(&cache_lock);
    if (!bf->dirty) {
        mutex_unlock(&cache_lock);
        mutex_unlock(&bf->lock);
        return EOK;
    }
    u32 seq = bf->dirty_seq;
    dev_t dev = bf->dev;
    idx_t block = bf->block;
    mutex_unlock(&cache_lock);

    err_t ret = device_request(dev, bf->data, BLOCK_SECS, block * BLOCK_SECS, 0, REQ_WRITE);
    if (ret < 0) {
        mutex_unlock(&bf->lock);
        LOGK("bwrite: block %d on device %d failed: %d\n", block, dev, ret);
        return -EIO;
    }

    mutex_lock(&cache_lock);
    // Only mark clean if no concurrent writer dirtied this buffer during I/O.
    if (bf->dirty_seq == seq)
        bdirty_locked(bf, false);
    bf->valid = true;
    mutex_unlock(&cache_lock);

    mutex_unlock(&bf->lock);
    return EOK;
}

void brelse(buffer_t *bf) {
    if (!bf)
        return;

    mutex_lock(&cache_lock);

    assert(bf->count > 0);
    bf->count--;

    if (bf->count == 0) {
        assert(!bf->lru_node.next && !bf->lru_node.prev);
        if (!bf->valid) {
            list_pushback(&free_list, &bf->lru_node);
        } else {
            list_push(&free_list, &bf->lru_node);
        }
        irqsave_t saved = irqsave();
        free_seq++;
        wait_queue_wake_one(&buffer_waiters, EOK);
        irqrestore(saved);
    }

    mutex_unlock(&cache_lock);
}

void bsync() {
    int flushed_count = 0;
    int failed_count = 0;

    mutex_lock(&cache_lock);
    u32 gen = ++bsync_gen;
    if (gen == 0)
        gen = ++bsync_gen;
    u32 attempts = 0;
    u32 limit = buffer_count + 1;

    while (attempts < limit) {
        buffer_t *bf = NULL;
        list_node_t *node;
        list_for_each(node, &dirty_list) {
            buffer_t *cand = list_entry(node, buffer_t, dirty_node);
            if (cand->sync_gen != gen) {
                bf = cand;
                break;
            }
        }
        if (!bf)
            break;

        bf->sync_gen = gen;
        attempts++;

        // Pin bf while holding cache_lock so it cannot be evicted during writeback.
        if (bf->count == 0) {
            assert(bf->lru_node.next && bf->lru_node.prev);
            list_remove(&bf->lru_node);
        }
        bf->count++;
        mutex_unlock(&cache_lock);

        if (bwrite(bf) < 0)
            failed_count++;
        else
            flushed_count++;

        brelse(bf);
        mutex_lock(&cache_lock);
    }
    mutex_unlock(&cache_lock);

    if (flushed_count > 0) {
        LOGK("bsync: [Dirty List Logic] Flushed %d blocks to disk.\n", flushed_count);
    }
    if (failed_count > 0) {
        LOGK("bsync: %d blocks could not be written back.\n", failed_count);
    }
}

void bdirty(buffer_t *bf, bool dirty) {
    assert(bf != NULL);
    mutex_lock(&cache_lock);
    bdirty_locked(bf, dirty);
    mutex_unlock(&cache_lock);
}

void buffer_init() {
    LOGK("buffer_init: init...\n");

    mutex_init(&cache_lock);

    list_init(&free_list);
    list_init(&dirty_list);
    wait_queue_init(&buffer_waiters);
    free_seq = 0;
    bsync_gen = 0;
    buffer_count = 0;

    u32 total_mem_size = KERNEL_BUFFER_SIZE;
    u32 entry_size = sizeof(buffer_t) + BLOCK_SIZE;
    u32 max_buffers = total_mem_size / entry_size;

    LOGK("buffer_init: estimated max buffers = %d\n", max_buffers);
    hash_size = 1;
    while (hash_size < max_buffers)
        hash_size <<= 1;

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
