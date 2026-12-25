#ifndef ICE_IOCTL_H
#define ICE_IOCTL_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define ICE_OP_TABLE(X)          \
    X(OP_INIT_KEY,     0x800)    \
    X(OP_GET_PID,      0x801)    \
    X(OP_MODULE_BASE,  0x802)    \
    X(OP_READ_MEM,     0x803)    \
    X(OP_WRITE_MEM,    0x804)    \
    X(OP_TOUCH,        0x805)    \
    X(OP_GET_REGS,     0x806)    \
    X(OP_SET_REGS,     0x807)    \
    X(OP_MMAP_REMOTE,  0x808)

enum ice_ops {
#define ICE_OP_ENUM(name, val) name = val,
    ICE_OP_TABLE(ICE_OP_ENUM)
#undef ICE_OP_ENUM
};

static inline bool ice_is_our_cmd(unsigned int cmd)
{
    static const unsigned int tbl[] = {
#define ICE_OP_VAL(name, val) val,
        ICE_OP_TABLE(ICE_OP_VAL)
#undef ICE_OP_VAL
    };
    int i;

    for (i = 0; i < (int)(sizeof(tbl) / sizeof(tbl[0])); i++)
        if (tbl[i] == cmd)
            return true;

    return false;
}

#define TOUCH_MODE_EVENT    0
#define TOUCH_MODE_GEOM     1

#define TOUCH_ACTION_DOWN   0
#define TOUCH_ACTION_MOVE   1
#define TOUCH_ACTION_UP     2
#define TOUCH_ACTION_CANCEL 3

typedef struct _COPY_MEMORY {
    pid_t     pid;
    uintptr_t addr;
    void     *buffer;
    size_t    size;
} COPY_MEMORY;

typedef struct _GET_PID {
    char     *name;
    pid_t     pid;
} GET_PID;

typedef struct _MODULE_BASE {
    pid_t     pid;
    char     *name;
    char      perm[8];
    int       index;
    uintptr_t base;
} MODULE_BASE;

typedef struct _TOUCH_IO {
    int       mode;
    int       action;
    int       slot;
    int       x;
    int       y;
    int       x_max;
    int       y_max;
} TOUCH_IO;

/* x0..x7 + pc/sp/lr/pstate，全部固定宽度，避免 32/64 位填充差异 */
typedef struct _REGS_IO {
    int32_t   pid;
    int32_t   tid;
    uint64_t  pc;
    uint64_t  sp;
    uint64_t  lr;
    uint64_t  pstate;
    uint64_t  x[8];
} REGS_IO;

typedef struct _MMAP_IO {
    int32_t   pid;
    int32_t   prot;
    uint64_t  len;
    uint64_t  addr;
} MMAP_IO;

typedef struct _ICE_FILE_CTX {
    bool authorized;
    bool touch_owner;
} ICE_FILE_CTX;
#endif
