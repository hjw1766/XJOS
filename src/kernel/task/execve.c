#include <xjos/types.h>
#include <fs/fs.h>
#include <xjos/memory.h>
#include <xjos/stdlib.h>
#include <xjos/string.h>
#include <xjos/assert.h>
#include <xjos/debug.h>
#include <xjos/errno.h>
#include <xjos/task.h>
#include <xjos/global.h>
#include <xjos/arena.h>

// user supplied argv/envp limits
#define MAX_ARGS 64
#define ARG_MAX  (8 * 1024)

#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

typedef u32 Elf32_Word;
typedef u32 Elf32_Addr;
typedef u32 Elf32_Off;
typedef u16 Elf32_Half;

typedef struct ELFIdent {
    u8 ei_magic[4];
    u8 ei_class;
    u8 ei_data;
    u8 ei_version;
    u8 ei_pad[16 - 7];
} _packed ELFIdent;

typedef struct Elf32_Ehdr {
    ELFIdent e_ident;
    Elf32_Half e_type;
    Elf32_Half e_machine;
    Elf32_Word e_version;
    Elf32_Addr e_entry;
    Elf32_Off  e_phoff;
    Elf32_Off  e_shoff;
    Elf32_Word e_flags;
    Elf32_Half e_ehsize;
    Elf32_Half e_phentsize;
    Elf32_Half e_phnum;
    Elf32_Half e_shentsize;
    Elf32_Half e_shnum;
    Elf32_Half e_shstrndx;
} Elf32_Ehdr;

enum Etype {
    ET_NONE = 0,
    ET_REL = 1,
    ET_EXEC = 2,
    ET_DYN = 3,
    ET_CORE = 4,
    ET_LOPROC = 0xff00,
    ET_HIPROC = 0xffff
};

enum Emachine {
    EM_NONE = 0,
    EM_M32 = 1,
    EM_SPARC = 2,
    EM_386 = 3,
    EM_68K = 4,
    EM_88K = 5,
    EM_860 = 7,
    EM_MIPS = 8
};

enum Eversion {
    EV_NONE = 0,
    EV_CURRENT = 1
};

typedef struct Elf32_Phdr {
    Elf32_Word p_type;
    Elf32_Off  p_offset;
    Elf32_Addr p_vaddr;
    Elf32_Addr p_paddr;
    Elf32_Word p_filesz;
    Elf32_Word p_memsz;
    Elf32_Word p_flags;
    Elf32_Word p_align;
} Elf32_Phdr;

enum SegmentType {
    PT_NULL = 0,
    PT_LOAD = 1,
    PT_DYNAMIC = 2,
    PT_INTERP = 3,
    PT_NOTE = 4,
    PT_SHLIB = 5,
    PT_PHDR = 6,
    PT_LOPROC = 0x70000000,
    PT_HIPROC = 0x7fffffff
};

enum SegmentFlags {
    PF_X = 0x1,
    PF_W = 0x2,
    PF_R = 0x4
};

typedef struct exec_arg_stage_t {
    u32 pages;
    char *ktop;
    u32 len;
    u32 utop;
} exec_arg_stage_t;

static bool elf_validate(Elf32_Ehdr *ehdr) {
    if (memcmp(&ehdr->e_ident, "\177ELF\1\1\1", 7))
        return false;
    if (ehdr->e_type != ET_EXEC)
        return false;
    if (ehdr->e_machine != EM_386)
        return false;
    if (ehdr->e_version != EV_CURRENT)
        return false;
    if (ehdr->e_phentsize != sizeof(Elf32_Phdr))
        return false;
    if (ehdr->e_phnum == 0)
        return false;
    return true;
}

static bool validate_phdr(inode_t *inode, Elf32_Phdr *phdr) {
    if (phdr->p_align != PAGE_SIZE)
        return false;
    if ((phdr->p_vaddr & (PAGE_SIZE - 1)) != 0)
        return false;
    if (phdr->p_filesz > phdr->p_memsz)
        return false;
    if (phdr->p_offset > inode->size || phdr->p_filesz > inode->size - phdr->p_offset)
        return false;

    u32 span_pages = div_round_up(phdr->p_memsz, PAGE_SIZE);
    if (span_pages > (USER_MMAP_ADDR - USER_EXEC_ADDR) / PAGE_SIZE)
        return false;
    u32 span_bytes = span_pages * PAGE_SIZE;
    if (phdr->p_vaddr < USER_EXEC_ADDR || phdr->p_vaddr >= USER_MMAP_ADDR)
        return false;
    if (span_bytes > USER_MMAP_ADDR - phdr->p_vaddr)
        return false;
    return true;
}

// Validate ELF header and all PT_LOAD program headers into a kernel page
// before tearing down the caller's address space.
static err_t elf_precheck_load_hdr(inode_t *inode, u32 *hdr_page_out) {
    u32 page = try_alloc_kpage(1);
    if (!page)
        return -ENOMEM;

    int n = inode->op->read(inode, (char *)page, sizeof(Elf32_Ehdr), 0);
    if (n != (int)sizeof(Elf32_Ehdr)) {
        free_kpage(page, 1);
        return -ENOEXEC;
    }

    Elf32_Ehdr *ehdr = (Elf32_Ehdr *)page;
    u32 phdr_bytes = (u32)ehdr->e_phnum * (u32)ehdr->e_phentsize;
    if (!elf_validate(ehdr) ||
        phdr_bytes > PAGE_SIZE - sizeof(Elf32_Ehdr) ||
        ehdr->e_phoff > inode->size ||
        phdr_bytes > inode->size - ehdr->e_phoff ||
        ehdr->e_entry < USER_EXEC_ADDR || ehdr->e_entry >= USER_MMAP_ADDR) {
        free_kpage(page, 1);
        return -ENOEXEC;
    }

    Elf32_Phdr *phdrs = (Elf32_Phdr *)(page + sizeof(Elf32_Ehdr));
    n = inode->op->read(inode, (char *)phdrs, phdr_bytes, ehdr->e_phoff);
    if (n != (int)phdr_bytes) {
        free_kpage(page, 1);
        return -ENOEXEC;
    }

    u32 loadable = 0;
    for (u32 i = 0; i < ehdr->e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD)
            continue;
        if (!validate_phdr(inode, &phdrs[i])) {
            free_kpage(page, 1);
            return -ENOEXEC;
        }
        loadable++;
    }
    if (loadable == 0) {
        free_kpage(page, 1);
        return -ENOEXEC;
    }

    *hdr_page_out = page;
    return EOK;
}

static err_t load_segment(inode_t *inode, Elf32_Phdr *phdr) {
    u32 vaddr = phdr->p_vaddr;
    u32 count = div_round_up(phdr->p_memsz, PAGE_SIZE);

    for (u32 i = 0; i < count; i++) {
        u32 addr = vaddr + i * PAGE_SIZE;
        err_t err = link_page(addr);
        if (err < 0)
            return err;
    }

    if (phdr->p_filesz > 0) {
        int rd = inode->op->read(inode, (char *)vaddr, phdr->p_filesz, phdr->p_offset);
        if (rd != (int)phdr->p_filesz)
            return -EIO;
    }

    if (phdr->p_filesz < phdr->p_memsz) {
        memset((char *)vaddr + phdr->p_filesz, 0, phdr->p_memsz - phdr->p_filesz);
    }

    if ((phdr->p_flags & PF_W) == 0) {
        for (u32 i = 0; i < count; i++) {
            u32 addr = vaddr + i * PAGE_SIZE;
            page_entry_t *entry = get_entry_private(addr, false);
            if (!entry)
                return -ENOMEM;
            entry->write = false;
            entry->readonly = true;
            flush_tlb(addr);
        }
    }

    task_t *task = running_task();
    if (phdr->p_flags == (PF_R | PF_X)) {
        task->text = vaddr;
    } else if (phdr->p_flags == (PF_R | PF_W)) {
        task->data = vaddr;
    }

    task->end = MAX(task->end, vaddr + count * PAGE_SIZE);
    return EOK;
}

static err_t load_elf_from_hdr(inode_t *inode, u32 hdr_page, u32 *entry_out) {
    Elf32_Ehdr *ehdr = (Elf32_Ehdr *)hdr_page;
    Elf32_Phdr *phdrs = (Elf32_Phdr *)(hdr_page + sizeof(Elf32_Ehdr));

    for (u32 i = 0; i < ehdr->e_phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD)
            continue;
        err_t err = load_segment(inode, &phdrs[i]);
        if (err < 0)
            return err;
    }

    *entry_out = ehdr->e_entry;
    return EOK;
}

static err_t copy_cstr_checked(char *dst, const char *src, size_t maxlen, bool from_kernel, size_t *len_out) {
    if (!src)
        return -EFAULT;
    for (size_t i = 0; i < maxlen; i++) {
        if (!from_kernel && !memory_access((void *)(src + i), 1, false, true))
            return -EFAULT;
        char c = src[i];
        if (dst)
            dst[i] = c;
        if (c == '\0') {
            if (len_out)
                *len_out = i;
            return EOK;
        }
    }
    return -E2BIG;
}

static err_t count_ptr_array(char *arr[], bool from_kernel, int *count_out) {
    if (!arr) {
        *count_out = 0;
        return EOK;
    }
    int i = 0;
    while (true) {
        if (!from_kernel && !memory_access(&arr[i], sizeof(char *), false, true))
            return -EFAULT;
        if (arr[i] == NULL)
            break;
        i++;
        if (i > MAX_ARGS)
            return -E2BIG;
    }
    *count_out = i;
    return EOK;
}

// Stage argv/envp into kernel pages only. Never writes to USER_STACK_TOP so a
// failing execve() leaves the caller's live user stack completely untouched.
static err_t stage_argv_envp(char *argv[], char *envp[], bool from_kernel, exec_arg_stage_t *stage) {
    memset(stage, 0, sizeof(*stage));

    int argc = 0, envc = 0;
    err_t err = count_ptr_array(argv, from_kernel, &argc);
    if (err < 0)
        return err;
    err = count_ptr_array(envp, from_kernel, &envc);
    if (err < 0)
        return err;

    u32 pages = try_alloc_kpage(4);
    if (!pages)
        return -ENOMEM;
    u32 pages_end = pages + 4 * PAGE_SIZE;

    char **argvk = (char **)try_alloc_kpage(1);
    if (!argvk) {
        free_kpage(pages, 4);
        return -ENOMEM;
    }

    char *ktop = (char *)pages_end;
    char *utop = (char *)USER_STACK_TOP;

    argvk[argc] = NULL;
    char **envpk = argvk + argc + 1;
    envpk[envc] = NULL;

    for (int i = envc - 1; i >= 0; i--) {
        size_t slen = 0;
        err = copy_cstr_checked(NULL, envp[i], ARG_MAX, from_kernel, &slen);
        if (err < 0)
            goto rollback;
        u32 bytes = (u32)(slen + 1);
        if ((u32)ktop - pages < bytes) {
            err = -E2BIG;
            goto rollback;
        }
        ktop -= bytes;
        utop -= bytes;
        memcpy(ktop, envp[i], bytes);
        envpk[i] = utop;
    }

    for (int i = argc - 1; i >= 0; i--) {
        size_t slen = 0;
        err = copy_cstr_checked(NULL, argv[i], ARG_MAX, from_kernel, &slen);
        if (err < 0)
            goto rollback;
        u32 bytes = (u32)(slen + 1);
        if ((u32)ktop - pages < bytes) {
            err = -E2BIG;
            goto rollback;
        }
        ktop -= bytes;
        utop -= bytes;
        memcpy(ktop, argv[i], bytes);
        argvk[i] = utop;
    }

    u32 ptr_bytes = (u32)(envc + argc + 3) * 4;
    if ((u32)ktop - pages < ptr_bytes) {
        err = -E2BIG;
        goto rollback;
    }

    ktop -= (envc + 1) * 4;
    memcpy(ktop, envpk, (envc + 1) * 4);

    ktop -= (argc + 1) * 4;
    memcpy(ktop, argvk, (argc + 1) * 4);

    ktop -= 4;
    *(int *)ktop = argc;

    u32 total_len = pages_end - (u32)ktop;
    if (total_len > USER_STACK_SIZE) {
        err = -E2BIG;
        goto rollback;
    }

    free_kpage((u32)argvk, 1);
    stage->pages = pages;
    stage->ktop = ktop;
    stage->len = total_len;
    stage->utop = USER_STACK_TOP - total_len;
    return EOK;

rollback:
    free_kpage((u32)argvk, 1);
    free_kpage(pages, 4);
    return err;
}

static err_t commit_argv_envp(exec_arg_stage_t *stage) {
    u32 start_page = stage->utop & ~(PAGE_SIZE - 1);
    for (u32 page = start_page; page < USER_STACK_TOP; page += PAGE_SIZE) {
        err_t err = link_page(page);
        if (err < 0)
            return err;
    }
    memcpy((void *)stage->utop, stage->ktop, stage->len);
    return EOK;
}

static void exec_reset_signals(task_t *task) {
    // POSIX: caught signal handlers point into the old image and must be reset
    // to SIG_DFL; SIG_IGN, SIG_DFL, blocked mask, and pending signals persist.
    for (size_t i = 0; i < MAXSIG; i++) {
        sigaction_t *act = &task->actions[i];
        if (act->handler != SIG_DFL && act->handler != SIG_IGN) {
            act->handler = SIG_DFL;
            act->flags = 0;
            act->mask = 0;
            act->restorer = NULL;
        }
    }
}

int sys_execve(char *filename, char *argv[], char *envp[]) {
    task_t *task = running_task();
    // Only PID 1's initial boot transition calls sys_execve from kernel space.
    bool from_kernel = (task->pid == 1 && task->iexec == NULL);

    char kfilename[MAX_PATH_LEN];
    err_t ret = copy_cstr_checked(kfilename, filename, MAX_PATH_LEN, from_kernel, NULL);
    if (ret < 0)
        return ret;

    LOGK("execve enter %s\n", kfilename);
    inode_t *inode = namei(kfilename);
    if (!inode)
        return -ENOENT;

    u32 hdr_page = 0;
    exec_arg_stage_t stage;
    memset(&stage, 0, sizeof(stage));

    if (!ISFILE(inode->mode) || !inode->op->permission(inode, P_EXEC)) {
        ret = -EPERM;
        goto rollback;
    }

    // 1. Pre-validate ELF header + all PT_LOAD segments before modifying task state.
    ret = elf_precheck_load_hdr(inode, &hdr_page);
    if (ret < 0)
        goto rollback;

    // 2. Stage argv/envp into kernel memory without touching the live user stack.
    ret = stage_argv_envp(argv, envp, from_kernel, &stage);
    if (ret < 0)
        goto rollback;

    // 3. Point of no return: tear down old user address space (code, heap, mmap, stack).
    clear_user_space();
    task->text = USER_EXEC_ADDR;
    task->data = USER_EXEC_ADDR;
    task->end = USER_EXEC_ADDR;
    task->brk = USER_EXEC_ADDR;

    u32 entry = 0;
    ret = load_elf_from_hdr(inode, hdr_page, &entry);
    free_kpage(hdr_page, 1);
    hdr_page = 0;
    if (ret < 0)
        goto fatal;

    ret = commit_argv_envp(&stage);
    free_kpage(stage.pages, 4);
    stage.pages = 0;
    if (ret < 0)
        goto fatal;

    task->brk = task->end;
    exec_reset_signals(task);
    task_release_fpu(task);
    strlcpy(task->name, kfilename, TASK_NAME_LEN);

    inode_t *old_iexec = task->iexec;
    task->iexec = inode;
    if (old_iexec)
        iput(old_iexec);

    LOGK("execve jump user %s eip=%p esp=%p\n", kfilename, entry, stage.utop);

    // 栈顶预留 intr_frame_t（不能整块 memset，避免覆盖当前内核栈帧）。
    intr_frame_t *iframe = (intr_frame_t *)((u32)task + PAGE_SIZE - sizeof(intr_frame_t));

    iframe->vector = 0;
    iframe->edi = 0;
    iframe->esi = 0;
    iframe->ebp = 0;
    iframe->esp_dummy = 0;
    iframe->ebx = 0;
    iframe->edx = 0;
    iframe->ecx = 0;
    iframe->eax = 0;
    iframe->gs = USER_DATA_SELECTOR | 3;
    iframe->fs = USER_DATA_SELECTOR | 3;
    iframe->es = USER_DATA_SELECTOR | 3;
    iframe->ds = USER_DATA_SELECTOR | 3;
    iframe->vector0 = 0;
    iframe->error = 0;
    iframe->eip = entry;
    iframe->cs = USER_CODE_SELECTOR | 3;
    iframe->eflags = (0x200 | 0x2); // IF=1 (开中断), IOPL=0
    iframe->esp = stage.utop;
    iframe->ss = USER_DATA_SELECTOR | 3;

    asm volatile (
        "movl %0, %%esp \n"
        "jmp interrupt_exit\n"
        :: "r"(iframe) : "memory");

fatal:
    // Old user image has already been torn down; never return to a broken address space.
    if (hdr_page)
        free_kpage(hdr_page, 1);
    if (stage.pages)
        free_kpage(stage.pages, 4);
    iput(inode);
    task_exit(SIGMASK(SIGKILL));
    return ret;

rollback:
    if (hdr_page)
        free_kpage(hdr_page, 1);
    if (stage.pages)
        free_kpage(stage.pages, 4);
    iput(inode);
    return ret;
}
