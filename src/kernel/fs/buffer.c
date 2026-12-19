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

#ifdef XJOS_KERNEL_SELFTEST
#include <xjos/wait_test.h>
static u32 test_pool_cap = 0;
static buffer_t *test_pinned[4096];
static u32 test_pinned_cnt = 0;
static u32 test_miss_seq = 0;
#endif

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
#ifdef XJOS_KERNEL_SELFTEST
    if (test_pool_cap && buffer_count >= test_pool_cap)
        return NULL;
#endif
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

#ifdef XJOS_KERNEL_SELFTEST
static int buffer_check_invariants_locked(void) {
    // 1. No duplicate (dev, block) in any hash bucket
    for (u32 i = 0; i < hash_size; i++) {
        list_t *bucket = &hash_table[i];
        for (list_node_t *n1 = bucket->head.next; n1 != &bucket->head; n1 = n1->next) {
            buffer_t *b1 = list_entry(n1, buffer_t, hnode);
            if (b1->dev == EOF)
                return -EIO;
            for (list_node_t *n2 = n1->next; n2 != &bucket->head; n2 = n2->next) {
                buffer_t *b2 = list_entry(n2, buffer_t, hnode);
                if (b1->dev == b2->dev && b1->block == b2->block)
                    return -EIO;
            }
        }
    }

    // 2. Every free_list entry has count == 0 and unlocked bf->lock
    for (list_node_t *n = free_list.head.next; n != &free_list.head; n = n->next) {
        buffer_t *bf = list_entry(n, buffer_t, lru_node);
        if (bf->count != 0 || bf->lock.holder != NULL)
            return -EIO;
    }

    // 3. Every dirty_list entry has dirty == true
    for (list_node_t *n = dirty_list.head.next; n != &dirty_list.head; n = n->next) {
        buffer_t *bf = list_entry(n, buffer_t, dirty_node);
        if (!bf->dirty)
            return -EIO;
    }

    return EOK;
}

int buffer_test_command(u32 cmd) {
    device_t *mdb = device_find(DEV_RAMDISK, 1);
    if (!mdb)
        return -ENODEV;

    switch (cmd) {
    case TEST_IO_IDLE: {
        mutex_lock(&cache_lock);
        int rc = buffer_check_invariants_locked();
        bool waiters_empty = wait_queue_empty(&buffer_waiters);
        mutex_unlock(&cache_lock);
        return (rc == EOK && waiters_empty && test_pinned_cnt == 0 && test_pool_cap == 0)
                   ? EOK
                   : -EBUSY;
    }
    case TEST_BUF_CORE: {
        // Test cache hit, refcount tracking, dirty writeback and zero duplicates on /dev/mdb
        buffer_t *b1 = bread(mdb->dev, 10);
        if (!b1 || b1->count != 1 || !b1->valid)
            return -EIO;
        buffer_t *b2 = getblk(mdb->dev, 10);
        if (b2 != b1 || b1->count != 2) {
            if (b2) brelse(b2);
            brelse(b1);
            return -EIO;
        }
        memset(b1->data, 0x5A, BLOCK_SIZE);
        bdirty(b1, true);
        if (bwrite(b1) != EOK || b1->dirty) {
            brelse(b2);
            brelse(b1);
            return -EIO;
        }
        brelse(b2);
        if (b1->count != 1) {
            brelse(b1);
            return -EIO;
        }
        brelse(b1);

        // Read back and verify persisted bytes on ramdisk
        buffer_t *b3 = bread(mdb->dev, 10);
        if (!b3)
            return -EIO;
        bool match = true;
        for (int i = 0; i < BLOCK_SIZE; i++) {
            if ((u8)b3->data[i] != 0x5A) {
                match = false;
                break;
            }
        }
        brelse(b3);

        mutex_lock(&cache_lock);
        int inv = buffer_check_invariants_locked();
        mutex_unlock(&cache_lock);
        return (match && inv == EOK) ? EOK : -EIO;
    }
    case TEST_BUF_EXHAUST_BEGIN: {
        bsync();
        mutex_lock(&cache_lock);
        if (test_pinned_cnt != 0 || test_pool_cap != 0) {
            mutex_unlock(&cache_lock);
            return -EBUSY;
        }
        // Ensure at least 2 buffers exist and are pinned
        while (buffer_count < 4) {
            buffer_t *nb = get_new_buffer_locked();
            if (!nb)
                break;
            nb->dev = mdb->dev;
            nb->block = 500 + buffer_count;
            nb->count = 0;
            nb->valid = true;
            hash_insert(nb);
            list_push(&free_list, &nb->lru_node);
        }
        test_pool_cap = buffer_count;
        while (!list_empty(&free_list) && test_pinned_cnt < 4096) {
            buffer_t *bf = list_entry(list_pop(&free_list), buffer_t, lru_node);
            assert(bf->count == 0);
            bf->count = 1;
            test_pinned[test_pinned_cnt++] = bf;
        }
        int cnt = (int)test_pinned_cnt;
        mutex_unlock(&cache_lock);
        return cnt > 0 ? cnt : -EIO;
    }
    case TEST_BUF_EXHAUST_MISS: {
        idx_t blk = 200 + (test_miss_seq++ % 64);
        buffer_t *bf = getblk(mdb->dev, blk);
        if (!bf)
            return -EIO;
        bool ok = (bf->dev == mdb->dev && bf->block == blk && bf->count >= 1);
        brelse(bf);
        return ok ? EOK : -EIO;
    }
    case TEST_BUF_WAITERS: {
        irqsave_t saved = irqsave();
        int n = (int)list_len(&buffer_waiters.tasks);
        irqrestore(saved);
        return n;
    }
    case TEST_BUF_HIT_CHECK: {
        if (test_pinned_cnt == 0)
            return -EINVAL;
        buffer_t *target = test_pinned[0];
        // Calling getblk on a pinned block proves cache_lock is not held by sleepers.
        buffer_t *hit = getblk(target->dev, target->block);
        if (hit != target || hit->count < 2) {
            if (hit) brelse(hit);
            return -EIO;
        }
        brelse(hit);
        return EOK;
    }
    case TEST_BUF_RELEASE_ONE: {
        if (test_pinned_cnt == 0)
            return -EINVAL;
        buffer_t *bf = test_pinned[--test_pinned_cnt];
        test_pinned[test_pinned_cnt] = NULL;
        brelse(bf);
        return EOK;
    }
    case TEST_BUF_EXHAUST_END: {
        while (test_pinned_cnt > 0) {
            buffer_t *bf = test_pinned[--test_pinned_cnt];
            test_pinned[test_pinned_cnt] = NULL;
            brelse(bf);
        }
        mutex_lock(&cache_lock);
        test_pool_cap = 0;
        int inv = buffer_check_invariants_locked();
        bool empty = wait_queue_empty(&buffer_waiters);
        mutex_unlock(&cache_lock);
        return (inv == EOK && empty) ? EOK : -EIO;
    }
    case TEST_BUF_SAME_BLOCK: {
        buffer_t *bf = bread(mdb->dev, 123);
        if (!bf || !bf->valid)
            return -EIO;
        mutex_lock(&cache_lock);
        int inv = buffer_check_invariants_locked();
        mutex_unlock(&cache_lock);
        brelse(bf);
        return inv;
    }
    default:
        return -EINVAL;
    }
}
#endif
