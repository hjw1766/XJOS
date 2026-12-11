#include <fs/fs.h>
#include <fs/buffer.h>
#include <fs/stat.h>
#include <xjos/string.h>
#include <xjos/task.h>
#include <xjos/assert.h>
#include <xjos/debug.h>


#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

extern time_t sys_time();

/**
 * 哈希相关
 */

bool match_name(const char *name, const char *entry_name, char **next) {
    char *lhs = (char *)name;
    char *rhs = (char *)entry_name;
    while (*lhs == *rhs && *lhs != EOS && *rhs != EOS)
    {
        lhs++;
        rhs++;
    }
    if (*rhs)
        return false;
    if (*lhs && !IS_SEPARATOR(*lhs))
        return false;
    if (IS_SEPARATOR(*lhs))
        lhs++;
    *next = lhs;
    return true;
}


// name length
static int minix_name_len(const char * name) {
    int len = 0;
    while (len < MAXNAMELEN && name[len] != EOS) {
        len++;
    }
    return len;
}



// get pathname parent dir inode
inode_t *named(char *pathname, char **next) {
    inode_t *dir = NULL;
    task_t *task = running_task();
    char *name = pathname;
    if (IS_SEPARATOR(name[0])) {
        dir = task->iroot;
        dir->count++;
        name++; // skip '/'
    } else if (name[0]) {
        dir = task->ipwd;
        dir->count++;
    }
    else
        return NULL;

    assert(dir->dev > 0);

    if (!*name)     // "/" or "."
    {
        *next = name;
        return dir;
    }

    char *right = strrsep(name);
    if (!right || right < name) {
        *next = name;
        return dir;  // single component (/home) 
    }

    right++; // skip separator
    
    // [CHANGE] 移除这里的 dentry_t 和 buffer_t 定义，因为 dir_lookup 不返回这些
    // dentry_t *entry = NULL;
    // buffer_t *buf = NULL;

    inode_t *inode = NULL;
    int ret = EOK;

    while (true) {
        if (match_name(name, "..", next) &&
            dir == dir->super->iroot &&
            dir->super->imount) {
            super_t *super = dir->super;
            inode = super->imount;
            inode->count++;
            iput(dir);
            dir = inode;

            char *dummy = NULL;
            ret = dir->op->namei(dir, "..", &dummy, &inode);
            if (ret < EOK)
                goto rollback;

            iput(dir);
            dir = inode;

            if (right == *next) {
                return dir;
            }
            name = *next;
            continue;
        }

        ret = dir->op->namei(dir, name, next, &inode);
        if (ret < EOK)
            goto rollback;

        iput(dir);
        dir = inode;

        if (!ISDIR(dir->mode) || !dir->op->permission(dir, P_EXEC))
            goto rollback;

        if (right == *next) {
            return dir;
        }
        name = *next;
    }

rollback:
    iput(dir);
    return NULL;
}


inode_t *namei(char *pathname) {
    char *next = NULL;
    inode_t *dir = named(pathname, &next);
    if (!dir)
        return NULL;

    if (!(*next))
        return dir;

    char *name = next;
    inode_t *inode = NULL;

    if (match_name(name, "..", &next) &&
        dir == dir->super->iroot &&
        dir->super->imount) {
        super_t *super = dir->super;
        inode = super->imount;
        inode->count++;
        iput(dir);
        dir = inode;

        char *dummy = NULL;
        int ret = dir->op->namei(dir, "..", &dummy, &inode);
        iput(dir);
        if (ret < EOK)
            return NULL;
        return inode;
    }

    int ret = dir->op->namei(dir, name, &next, &inode);

    iput(dir);
    return inode;
}
