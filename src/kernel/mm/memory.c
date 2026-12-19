#include <xjos/types.h>
#include <xjos/debug.h>
#include <xjos/assert.h>
#include <xjos/memory.h>
#include <xjos/stdlib.h>
#include <xjos/string.h>
#include <xjos/bitmap.h>
#include <xjos/task.h>
#include <xjos/interrupt.h>
#include <xjos/syscall_nr.h>
#include <fs/fs.h>
#include <xjos/printk.h>
#include <xjos/boot_info.h>

#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

extern int sys_read(fd_t fd, char *buf, int len);
int sys_munmap(void *addr, size_t length);
extern int sys_lseek(fd_t fd, int offset, int whence);

static u32 copy_page(u32 src_vaddr);

// user space: [USER_EXEC_ADDR, USER_STACK_TOP). everything else is kernel space.

static bool is_user_vaddr(u32 vaddr) {
    return vaddr >= USER_EXEC_ADDR && vaddr < USER_STACK_TOP;
}

static bool is_kernel_vaddr(u32 vaddr) {
    return !is_user_vaddr(vaddr);
}

#define ZONE_VALID 1    // ards Valid zone
#define ZONE_RESERVED 2 // ards Reserved zone

/*  
    directory page index (31 ~ 22)bits
    page table index (21 ~ 12)bits
    page offset (11 ~ 0)bits
*/
#define DIDX(addr) (((u32)addr >> 22) & 0x3ff)          // get addr pde indx 
#define TIDX(addr) (((u32)addr >> 12) & 0x3ff)          // get addr pte indx 
#define IDX(addr) ((u32)(addr) >> 12)                   //get addr page index 
#define PAGE(idx) ((u32)(idx) << 12)                    // page start address
#define ASSERT_PAGE(addr) assert((addr & 0xfff) == 0)   // once page start address

#define COPY_WINDOW 0xFF800000
#define PDE_MASK 0XFFC00000     // ->pde

// kernel page directory
#define KERNEL_PAGE_DIR 0x1000

// kernel page table
static u32 KERNEL_PAGE_TABLE[] = {
    0x2000,
    0x3000,
    0x4000,
    0x5000,
};

#define KERNEL_MAP_BITS 0x6000


bitmap_t kernel_map;

typedef struct {
    u64 base;   // memory base
    u64 size;   // memory length
    u32 type;   // memory type
}_packed ards_t;


static u32 memory_base = 0;    // Available memory base, value should = 1M
static u32 memory_size = 0;    // Available memory size
static u32 total_pages = 0;    // all memory pages
static u32 free_pages = 0;     // free memory pages

#define used_pages (total_pages - free_pages)   // used memory pages


void memory_init(boot_info_t *info) {
    u32 count;
    ards_t *ptr;

    // validate the boot contract before trusting any of its fields
    if (!info || info->magic != BOOT_MAGIC || info->version != BOOT_VERSION)
        panic("Memory init failed: bad boot_info (magic 0x%p version %d)\n",
            info ? (u32)info->magic : 0, info ? (int)info->version : -1);

    count = info->ards_count;
    if (count > ARDS_MAX)
        count = ARDS_MAX;
    ptr = (ards_t *)info->ards_addr;

    LOGK("Kernel 0x%p size 0x%p (%d sectors), loader %d sectors\n",
        (u32)info->kernel_start, (u32)info->kernel_size,
        (int)info->kernel_sectors, (int)info->loader_sectors);

    for (u32 i = 0; i < count; i++, ptr++) {
        LOGK("Memory base 0x%p size 0x%p type %d\n",
            (u32)ptr->base, (u32)ptr->size, (u32)ptr->type);
        // find max valid memory zone
        if (ptr->type == ZONE_VALID && ptr->size > memory_size) {
            memory_base = (u32)ptr->base;
            memory_size = (u32)ptr->size;
        }
    }

    LOGK("ARDS count %d\n", count);
    LOGK("Memory base 0x%p size 0x%p\n", (u32)memory_base, (u32)memory_size);

    assert(memory_base == MEMORY_BASE);
    assert((memory_size & 0xfff) == 0);

    // calculate total and free pages
    total_pages = IDX(memory_size) + IDX(MEMORY_BASE);  // 31M + 1M
    free_pages = IDX(memory_size);

    LOGK("Total pages %d Free pages %d\n", total_pages, free_pages);

    // check system memory size
    if (memory_size < KERNEL_MEMORY_SIZE) {
        panic("System memory is %dM too small, at least %dM needed\n", 
            memory_size / MEMORY_BASE, KERNEL_MEMORY_SIZE / MEMORY_BASE);
    }
}


static u32 start_page = 0;      // free start page index
static u8 *memory_map;          // pyhsical memory map
static u32 memory_map_pages = 0;    // physical memory used pages


void memory_map_init() {

    // init pyhsical memory map, 0x100000
    memory_map = (u8*)memory_base;

    /*
        why need div_round_up?
        Since we need to store the status of each page using one byte, 
        such as 0x00, 0x01, etc., 
        and we have to manage a total of total_pages (8162) pages, 
        we need to use `pages` to store them. 
        8162 divided by 4096 and rounded up gives us 2 pages.
    */
    memory_map_pages = div_round_up(total_pages, PAGE_SIZE);

    LOGK("Memory map page count %d\n", memory_map_pages);

    // clear pyhsical memory map
    memset((void*)memory_base, 0, memory_map_pages * PAGE_SIZE);

    // set start page index
    start_page = IDX(memory_base) + memory_map_pages;
    LOGK("Start page index %d\n", start_page);

    for (size_t i = 0; i < start_page; i++) {
        memory_map[i] = 1;  // kernel image, boot data and the map itself
    }

    // one physical allocator with two pools:
    // [start_page, 16M) kernel pages (identity mapped), [16M, total) user pages.
    free_pages = total_pages - start_page;

    LOGK("Total pages %d free pages %d\n", total_pages, free_pages);

    // 2048 - 256 = 1792 page, need use bytes / 8 
    u32 length = (IDX(KERNEL_MEMORY_SIZE) - IDX(MEMORY_BASE)) / 8;
    bitmap_init(&kernel_map, (u8*)KERNEL_MAP_BITS, length, IDX(MEMORY_BASE));
    bitmap_scan(&kernel_map, memory_map_pages);

}


// distribute one page in [first, last), return its address or EOF
static u32 get_page_in(u32 first, u32 last) {
    for (u32 i = first; i < last; i++) {
        if (!memory_map[i]) {
            memory_map[i] = 1;
            if (!free_pages)
                panic("Free page counter underflow\n");
            free_pages--;
            if (i < start_page)
                start_page = i;

            MM_TRACEK("Get page index 0x%x addr 0x%p\n", i, PAGE(i));
            return PAGE(i);
        }
    }

    return EOF;
}


// distribute a page memory (user pool: [16M, total))
static u32 get_page() {
    return get_page_in(IDX(KERNEL_MEMORY_SIZE), total_pages);
}


// distribute a page memory from the identity mapped kernel pool
static u32 get_kpage() {
    return get_page_in(start_page, IDX(KERNEL_MEMORY_SIZE));
}


// free a page memory
static void put_page(u32 addr) {
    ASSERT_PAGE(addr);      // page start address

    u32 idx = IDX(addr);
    if (idx < start_page || idx >= total_pages) {
        LOGK("put_page: bad address 0x%p\n", addr);
        return;
    }

    if (!memory_map[idx]) {
        LOGK("put_page: page 0x%p already free\n", addr);
        return;
    }

    // pyhsical refer -1
    memory_map[idx]--;
    if (!memory_map[idx]) {
        free_pages++;
        if (idx < start_page)
            start_page = idx;
    }

    MM_TRACEK("Put page addr 0x%p\n", addr);
}


u32 get_cr2() {
    u32 val;
    asm volatile("movl %%cr2, %0" : "=r"(val));
    return val;
}


// get cr3 register value, page directory base address
u32 _inline get_cr3() {
    u32 val;
    asm volatile("movl %%cr3, %0" : "=r"(val));
    return val;
    // store eax, return cr3 value
}


// arg pde is the page directory entry address
_inline void set_cr3(u32 pde) {
    ASSERT_PAGE(pde);
    asm volatile("movl %%eax, %%cr3\n" ::"a"(pde));
}


// set cr3 reg, PE -> 1, enable paging
static _inline void enable_page() {
    asm volatile(
        "movl %cr0, %eax\n"
        "orl $0x80000000, %eax\n"
        "movl %eax, %cr0\n"
    );
}


static void entry_init(page_entry_t *entry, u32 index) {
    *(u32 *)entry = 0;

    entry->present = 1;
    entry->write = 1;
    entry->user = 0;    // ring 3 may not touch it unless the caller opts in
    entry->index = index;
}


static page_entry_t *get_pde() {
    // get pde[1023] -> pte[1023] -> page directory
    return (page_entry_t *)(0xfffff000);
}


static page_entry_t *get_pte(u32 vaddr, bool create) {
    page_entry_t *pde = get_pde();
    u32 pde_idx = DIDX(vaddr);
    page_entry_t *entry = &pde[pde_idx];    // get pde*

    if (!create && !entry->present)
        return NULL;

    page_entry_t *table = (page_entry_t *)(PDE_MASK | (pde_idx << 12));

    if (!entry->present) {
        MM_TRACEK("Get and create page table entry for 0x%p\n", vaddr);
        u32 page = get_page();  // page table
        if (page == EOF)
            return NULL;        // out of physical memory
        entry_init(entry, IDX(page));
        entry->user = is_user_vaddr(vaddr);
        flush_tlb((u32)table);
        memset(table, 0, PAGE_SIZE);
    }

    return table;       // return page table *
}


page_entry_t *get_entry(u32 vaddr, bool create) {
    page_entry_t *pte = get_pte(vaddr, create);
    if (!pte)
        return NULL;
    return &pte[TIDX(vaddr)];
}


// 私有化页表项，写时复制
page_entry_t *get_entry_private(u32 vaddr, bool create) {
    page_entry_t *pde = get_pde();
    u32 didx = DIDX(vaddr);
    page_entry_t *dentry = &pde[didx];

    if (!dentry->present) {
        return get_entry(vaddr, create);
    }

    if (!dentry->write) {
        assert(memory_map[dentry->index] > 0);

        if (memory_map[dentry->index] > 1) {
            page_entry_t *table = (page_entry_t *)(PDE_MASK | (didx << 12));
            u32 paddr = copy_page((u32)table);
            if (paddr == EOF)
                return NULL;
            memory_map[dentry->index]--;
            dentry->index = IDX(paddr);
        }

        dentry->write = true;
        flush_tlb((u32)(PDE_MASK | (didx << 12)));
        flush_tlb(vaddr);
    }

    return get_entry(vaddr, create);
}


// va -> pa
u32 get_paddr(u32 vaddr) {
    page_entry_t *pde = get_pde();
    page_entry_t *entry = &pde[DIDX(vaddr)];
    if (!entry->present)
        return 0;
    
    entry = get_entry(vaddr, false);
    if (!entry->present)
        return 0;

    return PAGE(entry->index) | (vaddr & 0xfff);
}


void flush_tlb(u32 vaddr) {
    asm volatile("invlpg (%0)" :: "r"(vaddr) : "memory");
}


void mapping_init() {
/*   pyhsical 0x201000 (Page Table)
     +-----------------------------------------------------------------+
     | PTE[0] | PTE[1] | PTE[2] | ... | PTE[1023] |
     +-----------------------------------------------------------------+
     ^        ^        ^
     |        |        |
     0x201000 0x201004 0x201008

     (Physical Page Frames)
     +--------+--------+--------+-----+-----------+
     | PFN 0  | PFN 1  | PFN 2  | ... | PFN 1023  |
     +------------------------------------------------------------------+
     ^        ^        ^               ^
     |        |        |               |
     0x0000   0x1000   0x2000          0x3FF000
*/
    page_entry_t *pde = (page_entry_t*)KERNEL_PAGE_DIR;
    memset(pde, 0, PAGE_SIZE);

    idx_t index = 0;
    // page directory init
    for (idx_t didx = 0; didx < (sizeof(KERNEL_PAGE_TABLE) / 4); didx++) {
        page_entry_t *pte = (page_entry_t*)KERNEL_PAGE_TABLE[didx];
        memset(pte, 0, PAGE_SIZE);

        page_entry_t *entry = &pde[didx];   // pde -> pte
        entry_init(entry, IDX((u32)pte));
        entry->user = 0;    // user can not touch kernel page tables

        for (idx_t tidx = 0; tidx < 1024; tidx++, index++) {
            // dont mapping the first page, *(null)
            if (index == 0)
                continue;
            page_entry_t *tentry = &pte[tidx];
            entry_init(tentry, index);
            tentry->user = 0;   // user can not touch kernel pages
        }
    }

    // One supervisor-only scratch table shared by all address spaces.
    // copy_page runs without sleeping on this single CPU.
    u32 scratch = alloc_kpage(1);
    memset((void *)scratch, 0, PAGE_SIZE);
    entry_init(&pde[DIDX(COPY_WINDOW)], IDX(scratch));

    // pde[1023] -> page directory, we can access all page table
    page_entry_t *entry = &pde[1023];
    entry_init(entry, IDX(KERNEL_PAGE_DIR));
    entry->user = 0;

    set_cr3((u32)pde);

    enable_page((u32)pde);
}


// find continuous count pages in a virtual bitmap, EOF when it does not fit
static u32 scan_page(bitmap_t *map, u32 count) {
    assert(count > 0);

    int32 index = bitmap_scan(map, count);

    if (index == EOF)
        return EOF;

    idx_t addr = PAGE(index);
    MM_TRACEK("Scan page addr 0x%p count %d\n", addr, count);
    return addr;
}


// alloc count contiguous kernel pages from the identity mapped pool
u32 try_alloc_kpage(u32 count) {
    assert(count > 0);

    u32 first = EOF;
    u32 run = 0;
    for (u32 i = IDX(MEMORY_BASE); i < IDX(KERNEL_MEMORY_SIZE); i++) {
        if (!memory_map[i]) {
            if (!run++)
                first = i;
            if (run == count)
                break;
        } else {
            run = 0;
        }
    }

    if (run < count)
        return 0;

    for (u32 i = 0; i < count; i++) {
        memory_map[first + i] = 1;
        if (!free_pages)
            panic("Free page counter underflow\n");
        free_pages--;
    }

    u32 vaddr = PAGE(first);
    MM_TRACEK("Alloc kernel pages 0x%p count %d\n", vaddr, count);
    memset((void *)vaddr, 0, count * PAGE_SIZE);
    return vaddr;
}


u32 alloc_kpage(u32 count) {
    u32 page = try_alloc_kpage(count);
    if (!page) {
        LOGK("Alloc kernel pages %d requested, free pages %d\n", count, free_pages);
        panic("Kernel page pool exhausted\n");
    }
    return page;
}


void free_kpage(u32 vaddr, u32 count) {
    ASSERT_PAGE(vaddr);
    assert(count > 0);

    for (u32 i = 0; i < count; i++)
        put_page(vaddr + i * PAGE_SIZE);

    MM_TRACEK("free kernel pages 0x%p count %d\n", vaddr, count);
}


// A table can be reclaimed only after it is private and all entries are absent.
static void drop_empty_table(u32 addr) {
    page_entry_t *dir = &get_pde()[DIDX(addr)];
    if (!is_user_vaddr(addr) || !dir->present || !dir->write)
        return;
    page_entry_t *pt = get_pte(addr, false);
    for (u32 i = 0; i < 1024; ++i)
        if (pt[i].present)
            return;
    u32 frame = PAGE(dir->index);
    *dir = (page_entry_t){0};
    flush_tlb((u32)pt);
    put_page(frame);
}

err_t link_page(u32 vaddr) {
    ASSERT_PAGE(vaddr);

    // pte -> page table
    page_entry_t *entry = get_entry_private(vaddr, true);
    if (!entry)
        return -ENOMEM;

    // page present
    if (entry->present)
        return EOK;

    u32 paddr = get_page();     // data page
    if (paddr == EOF) {
        drop_empty_table(vaddr);
        LOGK("link_page: no free page for 0x%p\n", vaddr);
        return -ENOMEM;
    }

    entry_init(entry, IDX(paddr));
    entry->user = is_user_vaddr(vaddr);
    flush_tlb(vaddr);

    if (entry->user)
        memset((void *)vaddr, 0, PAGE_SIZE);
    MM_TRACEK("Link from 0x%p to 0x%p\n", vaddr, paddr);
    return EOK;
}


// Make all affected page tables writable before clearing the first mapping.
// On OOM the original mappings and virtual allocation bitmap stay intact.
static err_t prepare_unmap(u32 begin, u32 end) {
    for (u32 addr = begin; addr < end; addr = (addr & ~0x3fffffu) + 0x400000u) {
        if (get_pde()[DIDX(addr)].present && !get_entry_private(addr, false))
            return -ENOMEM;
    }
    return EOK;
}

static void unlink_range(u32 begin, u32 end) {
    for (u32 addr = begin; addr < end; addr += PAGE_SIZE) {
        page_entry_t *pte = get_entry(addr, false);
        if (!pte)
            continue;
        assert(get_pde()[DIDX(addr)].write);
        if (pte->present) {
            u32 frame = PAGE(pte->index);
            *pte = (page_entry_t){0};
            flush_tlb(addr);
            put_page(frame);
        }
        if (addr + PAGE_SIZE == end || TIDX(addr) == 1023)
            drop_empty_table(addr);
    }
}

err_t map_page(u32 vaddr, u32 paddr) {
    ASSERT_PAGE(vaddr);
    ASSERT_PAGE(paddr);

    page_entry_t *entry = get_entry(vaddr, true);
    if (!entry)
        return -ENOMEM;

    if (entry->present)
        return EOK;
    if (!paddr) {
        paddr = get_page();
        if (paddr == EOF) {
            LOGK("map_page: no free page for 0x%p\n", vaddr);
            return -ENOMEM;
        }
    }

    entry_init(entry, IDX(paddr));
    entry->user = is_user_vaddr(vaddr);
    flush_tlb(vaddr);
    return EOK;
}


err_t map_area(u32 paddr, u32 size) {
    ASSERT_PAGE(paddr);
    u32 page_count = div_round_up(size, PAGE_SIZE);
    for (size_t i = 0; i < page_count; i++) {
        err_t err = map_page(paddr + i * PAGE_SIZE, paddr + i * PAGE_SIZE);
        if (err < 0)
            return err;
    }

    LOGK("Map memory 0x%p size 0x%x\n", paddr, size);
    return EOK;
}


// copy one page to a freshly allocated frame, return its paddr or EOF.
// the source is a virtual address, the destination is reached through a fixmap
// window so no user (and no physical 0) address is ever touched.


static u32 copy_page(u32 src_vaddr) {
    u32 paddr = get_page();
    if (paddr == EOF)
        return EOF;

    page_entry_t *entry = get_entry(COPY_WINDOW, true);
    if (!entry) {
        put_page(paddr);
        return EOF;
    }

    entry_init(entry, IDX(paddr));
    entry->user = 0;
    flush_tlb(COPY_WINDOW);

    memcpy((void *)COPY_WINDOW, (void *)PAGE(IDX(src_vaddr)), PAGE_SIZE);

    entry->present = false;
    flush_tlb(COPY_WINDOW);
    return paddr;
}


u8 memory_page_refcount(u32 paddr) {
    u32 idx = IDX(paddr);
    if (idx >= total_pages)
        return 0;
    return memory_map[idx];
}

u32 memory_free_pages(void) {
    return free_pages;
}

// Release all user-space data pages and page tables while CR3 == task->pde.
static void release_user_pages(page_entry_t *pde) {
    for (size_t didx = (sizeof(KERNEL_PAGE_TABLE) / 4); didx < USER_STACK_TOP >> 22; didx++) {
        page_entry_t *dentry = &pde[didx];
        if (!dentry->present)
            continue;

        page_entry_t *pte = (page_entry_t *)(PDE_MASK | didx << 12);

        for (size_t titx = 0; titx < 1024; titx++) {
            page_entry_t *entry = &pte[titx];
            if (!entry->present)
                continue;

            assert(memory_map[entry->index] > 0);
            put_page(PAGE(entry->index));
        }

        put_page(PAGE(dentry->index));
        dentry->present = 0;
    }
}

void clear_user_space(void) {
    task_t *task = running_task();
    assert(task->uid != KERNEL_USER);

    irqsave_t intr = irqsave();
    u32 cur_pde = task->pde;
    assert(cur_pde != KERNEL_PAGE_DIR);
    assert(get_cr3() == cur_pde);
    assert(memory_page_refcount(cur_pde) > 0);

    release_user_pages(get_pde());
    if (task->vmap && task->vmap != &kernel_map && task->vmap->bits) {
        memset(task->vmap->bits, 0, PAGE_SIZE);
    }
    set_cr3(cur_pde);
    irqrestore(intr);
}

void free_pde() {
    task_t *task = running_task();

    assert(task->uid != KERNEL_USER);

    irqsave_t intr = irqsave();
    u32 old_pde = task->pde;
    if (old_pde == KERNEL_PAGE_DIR) {
        irqrestore(intr);
        return;
    }

    // Recursive mappings (0xFFC00000..0xFFFFFFFF) require CR3 == old_pde.
    assert(get_cr3() == old_pde);
    assert(memory_page_refcount(old_pde) > 0);

    release_user_pages(get_pde());

    // Switch task->pde and CR3 to KERNEL_PAGE_DIR before freeing old_pde so
    // hardware CR3 never references a freed page and task_activate() can never
    // reload old_pde if the exiting task is rescheduled later.
    task->pde = KERNEL_PAGE_DIR;
    set_cr3(KERNEL_PAGE_DIR);
    free_kpage(old_pde, 1);

    u32 pages_left = free_pages;
    irqrestore(intr);

    LOGK("free pages %d\n", pages_left);
}


// copy current pde; allocates the new directory page first so OOM never
// mutates parent PTEs or leaks page reference counts.
page_entry_t *copy_pde() {
    task_t *task = running_task();

    u32 new_pde_addr = try_alloc_kpage(1);
    if (!new_pde_addr)
        return NULL;

    // At most one reference per process for each anonymous frame.
    _Static_assert(TASK_NR < 255, "revisit frame refcounts before raising TASK_NR");
    page_entry_t *pde = (page_entry_t *)task->pde;
    page_entry_t *dentry = NULL;
    page_entry_t *entry = NULL;

    for (size_t didx = ((sizeof(KERNEL_PAGE_TABLE) / 4)); didx < USER_STACK_TOP >> 22; didx++) {
        dentry = &pde[didx];
        if (!dentry->present)
            continue;

        assert(memory_map[dentry->index] > 0);
        dentry->write = false;   // read only
        memory_map[dentry->index]++;   // ref count + 1
        assert(memory_map[dentry->index] < 255);

        // pde[0] + didx << 12
        page_entry_t *pte = (page_entry_t *)(PDE_MASK | (didx << 12));

        for (size_t tidx = 0; tidx < 1024; tidx++) {
            entry = &pte[tidx];
            if (!entry->present)
                continue;

            // present
            assert(memory_map[entry->index] > 0);
            // if dont shared page, read only
            if (!entry->shared) {
                entry->write = false;
            }
            memory_map[entry->index]++;

            assert(memory_map[entry->index] < 255);
        }
    }

    pde = (page_entry_t *)new_pde_addr;
    memcpy(pde, (void *)task->pde, PAGE_SIZE);   // copy pde

    entry = &pde[1023];
    entry_init(entry, IDX(pde));   // pde[1023] -> pde

    set_cr3(task->pde); // active parent process pde

    return pde;
}


int sys_brk(void *addr) {
    // LOGK("task brk 0x%p\n", addr);
    u32 brk = (u32)addr;
    task_t *task = running_task();

    if (brk & (PAGE_SIZE - 1))
        return -EINVAL;

    if (task->uid == KERNEL_USER)
        return -EPERM;
    if (brk < task->end || brk > USER_MMAP_ADDR)
        return -EINVAL;
    u32 old_brk = task->brk;

    // if brk < old_brk, need free page
    if (old_brk > brk) {
        if (prepare_unmap(brk, old_brk) < 0)
            return -ENOMEM;
        unlink_range(brk, old_brk);
    } else if (div_round_up(brk - old_brk, PAGE_SIZE) > free_pages) {
        return -ENOMEM;
    }

    task->brk = brk;
    return 0;
}

#ifdef XJOS_KERNEL_SELFTEST
#include <xjos/wait_test.h>
static task_t *fail_second_map;
#endif

// map count pages at vaddr, roll the partial mapping back on failure
static err_t mmap_pages(task_t *task, u32 vaddr, u32 count, int prot, int flags) {
    for (u32 i = 0; i < count; i++) {
        u32 page = vaddr + i * PAGE_SIZE;
        err_t err;
#ifdef XJOS_KERNEL_SELFTEST
        if (task == fail_second_map && i == 1)
            err = -ENOMEM;
        else
#endif
            err = link_page(page);
        if (err < 0) {
            unlink_range(vaddr, page);
            for (u32 j = 0; j < count; ++j)
                bitmap_set(task->vmap, IDX(vaddr) + j, false);
            return err;
        }

        bitmap_set(task->vmap, IDX(page), true);
        page_entry_t *entry = get_entry(page, false);
        assert(entry && entry->present);
        entry->user = true;
        entry->write = false;
        entry->readonly = true;
        if (prot & PROT_WRITE) {
            entry->readonly = false;
            entry->write = true;
        }
        if (flags & MAP_SHARED) {
            entry->shared = true;
        }
        if (flags & MAP_PRIVATE) {
            entry->privat = true;
        }
        flush_tlb(page);
    }

    return EOK;
}

void *sys_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
    if (!length || length > USER_MMAP_SIZE || (length & 0xfff) || ((u32)addr & 0xfff))
        return (void *)-EINVAL;

    u32 count = div_round_up(length, PAGE_SIZE);
    u32 vaddr = (u32)addr;
    task_t *task = running_task();

    // if addr is NULL, scan the task virtual map
    if (!vaddr) {
        vaddr = scan_page(task->vmap, count);
        if (vaddr == EOF)
            return (void *)-ENOMEM;
    } else {
        if (vaddr < USER_MMAP_ADDR || vaddr > USER_MMAP_LIMIT - length)
            return (void *)-EINVAL;
        for (u32 i = 0; i < count; ++i)
            if (bitmap_test(task->vmap, IDX(vaddr) + i))
                return (void *)-EEXIST;
    }

    err_t err = mmap_pages(task, vaddr, count, prot, flags);
    if (err < 0)
        return (void *)err;

    if (fd != EOF) {
        if (sys_lseek(fd, offset, SEEK_SET) < 0 ||
            sys_read(fd, (void *)vaddr, length) < 0) {
            sys_munmap((void *)vaddr, length);
            return (void *)-EIO;
        }
    }

    return (void *)vaddr;
}

int sys_munmap(void *addr, size_t length) {
    u32 vaddr = (u32)addr;

    if (!length || length > USER_MMAP_SIZE || (length & 0xfff) || (vaddr & 0xfff))
        return -EINVAL;

    u32 count = div_round_up(length, PAGE_SIZE);
    if (vaddr < USER_MMAP_ADDR || vaddr > USER_MMAP_LIMIT - length)
        return -EINVAL;

    task_t *task = running_task();
    if (prepare_unmap(vaddr, vaddr + length) < 0)
        return -ENOMEM;
    unlink_range(vaddr, vaddr + length);
    for (u32 i = 0; i < count; ++i)
        bitmap_set(task->vmap, IDX(vaddr) + i, false);

    return 0;
}


#ifdef XJOS_KERNEL_SELFTEST
int memory_test_rollback(void) {
    task_t *task = running_task();
    u32 before = free_pages;
    fail_second_map = task;
    void *ptr = sys_mmap(NULL, PAGE_SIZE * 3, PROT_WRITE, MAP_PRIVATE, EOF, 0);
    fail_second_map = NULL;
    if (ptr != (void *)-ENOMEM || free_pages != before)
        return -EIO;
    for (u32 i = 0; i < 3; ++i)
        if (bitmap_test(task->vmap, IDX(USER_MMAP_ADDR) + i))
            return -EIO;
    return EOK;
}
#endif

/* 页表写时拷贝
* @param vaddr 访问的虚拟地址
*/
int copy_on_write(u32 vaddr) {
    // 1. 页表本身私有且可写
    page_entry_t *entry = get_entry_private(vaddr, false);
    if (!entry)
        return -ENOMEM;

    // 2. 页表项不可写，说明是共享页，进行写时复制
    if (entry->write)
        return EOK;

    assert(memory_map[entry->index] > 0);

    // 3. 物理页
    if (memory_map[entry->index] == 1) {
        entry->write = true;
        MM_TRACEK("WRITE page for 0x%p (ref=1)\n", vaddr);
    } else {
        // 引用计数 > 1 需要复制物理页
        u32 paddr = copy_page(vaddr);
        if (paddr == EOF)
            return -ENOMEM;

        memory_map[entry->index]--;   // 原物理页引用计数 - 1
        entry_init(entry, IDX(paddr));
        entry->user = true;
        entry->write = true;         // 设置为可写
        MM_TRACEK("COPY page for 0x%p (ref=%d)\n", vaddr, memory_map[entry->index] + 1);
    }

    // 4. 刷新TLB
    flush_tlb(vaddr);
    return EOK;
}

typedef struct {
    u8 present : 1;
    u8 write : 1;
    u8 user : 1;
    u8 reserved0 : 1;
    u8 fetch : 1;
    u8 protection : 1;
    u8 shadow : 1;
    u16 reserved1 : 8;
    u8 sgx : 1;
    u16 reserved2;
}_packed page_error_code_t;


void page_fault(u32 vector,
    u32 edi, u32 esi, u32 ebp, u32 esp,
    u32 ebx, u32 edx, u32 ecx, u32 eax,
    u32 gs, u32 fs, u32 es, u32 ds,
    u32 vector0, u32 error, u32 eip, u32 cs, u32 eflags) {
    
    assert(vector == 0xe);
    u32 vaddr = get_cr2();

    page_error_code_t *code = (page_error_code_t *)&error;
    task_t *task = running_task();

    // 16M -- 256M
    // assert((KERNEL_MEMORY_SIZE <= vaddr) && (vaddr < USER_STACK_TOP));
    
    // if user process access kernel memory, panic
    if (vaddr < USER_EXEC_ADDR || vaddr >= USER_STACK_TOP) {
        assert(task->uid);
        LOGK("fault address 0x%p eip 0x%p\n", vaddr, eip);
        printk("Segmentation Fault: Invalid memory access at 0x%p by task %s\n",
            vaddr, task->name);

        task_exit(-1);
    }

    // * Copy-on-Write (CoW)
    if (code->present && code->write) { 
        page_entry_t *entry = get_entry(vaddr, false);
        if (!entry) {
            task_exit(-1);
            return;
        }

        if (entry->readonly) {
            LOGK("fault address 0x%p eip 0x%p\n", vaddr, eip);
            printk("Segmentation Fault: Write to Read-Only page at 0x%p\n", vaddr);
            task_exit(-1);
            return;
        }

        if (copy_on_write(vaddr) < 0) {
            printk("Out of memory for task %s at 0x%p\n", task->name, vaddr);
            task_exit(-1);
        }
        return;
    }


    //* Demand Paging
    // stack 254 - 256M, heap < task->brk 
    if (!code->present && (vaddr < task->brk || vaddr >= USER_STACK_BOTTOM)) {
        u32 page = PAGE(IDX(vaddr));
        if (link_page(page) < 0) {
            printk("Out of memory for task %s at 0x%p\n", task->name, vaddr);
            task_exit(-1);
        }

        return;
    }

    LOGK("fault address 0x%p eip 0x%p\n", vaddr, eip);
    LOGK("task 0x%p name %s brk 0x%p page fault\n", task, task->name, task->brk);

    printk("Segmentation Fault: unmapped access at 0x%p by task %s\n",
        vaddr, task->name);
    task_exit(-1);
}

bool memory_access(void *vaddr, size_t size, bool write, bool user) {
    u32 page = PAGE(IDX(vaddr));
    u32 last = (u32)vaddr + size;

    if (last < (u32)vaddr)     // wrap around
        return false;

    page_entry_t *entry;
    for (size_t i = 0; page < last; i++, page += PAGE_SIZE) {
        // 页目录
        page_entry_t *pde = get_pde();
        idx_t idx = DIDX(page);

        // 页框
        entry = &pde[idx];
        if (!entry->present)
            return false;
        if (user && !entry->user)
            return false;

        // 页表
        page_entry_t *table = (page_entry_t *)(PDE_MASK | (idx << 12));
        entry = &table[TIDX(page)];

        if (!entry->present)
            return false;
        if (write && entry->readonly)
            return false;
        if (user && !entry->user)
            return false;
    }

    return true;
}