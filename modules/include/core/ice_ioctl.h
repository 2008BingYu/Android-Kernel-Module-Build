#ifndef ICE_IOCTL_H
#define ICE_IOCTL_H

#include <linux/types.h>
#include <linux/ioctl.h>

#define ICE_OP_TABLE(X)          \
    X(OP_INIT_KEY,     0x800)    \
    X(OP_GET_PID,      0x801)    \
    X(OP_GET_TID,      0x802)    \
    X(OP_MODULE_BASE,  0x803)    \
    X(OP_READ_MEM,     0x804)    \
    X(OP_WRITE_MEM,    0x805)    \
    X(OP_TOUCH,        0x806)    \
    X(OP_GET_REGS,     0x807)    \
    X(OP_SET_REGS,     0x808)    \
    X(OP_WAIT,         0x809)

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

typedef struct _GET_TID {
    pid_t     pid;
    char     *name;
    pid_t     tid;
} GET_TID;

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

typedef struct _REGS_IO {
    int32_t   pid;
    int32_t   tid;
    int32_t   timeout_ms;
    int32_t   flags;
    uint64_t  pc;
    uint64_t  sp;
    uint64_t  pstate;
    uint64_t  x[31];
    uint64_t  v[64];
    uint32_t  fpsr;
    uint32_t  fpcr;
    uint32_t  pad[2];
} REGS_IO;

#define WAIT_TIMEOUT 0
#define WAIT_MATCHED 1
#define WAIT_EXITED  2

typedef struct _WAIT_IO {
    int32_t   pid;
    int32_t   tid;
    int32_t   timeout_ms;
    int32_t   status;
    uint64_t  expect_pc;
    uint64_t  pc;
    uint64_t  x0;
} WAIT_IO;

#define REGS_FLAG_CALL    0x1
#define REGS_FLAG_SYSCALL 0x2

typedef struct _ICE_FILE_CTX {
    bool authorized;
    bool touch_owner;
} ICE_FILE_CTX;
#endif
