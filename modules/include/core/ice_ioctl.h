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
    X(OP_INJECT,       0x806)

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

typedef struct _INJECT_SO {
    pid_t     pid;
    char     *path;
    uintptr_t dlopen;
    uintptr_t scratch;
    uintptr_t cave;
    uintptr_t stub;
    uint32_t  flags;
    int       timeout_ms;
    int       state;
    uintptr_t ret;
} INJECT_SO;

typedef struct _ICE_FILE_CTX {
    bool authorized;
    bool touch_owner;
} ICE_FILE_CTX;

#endif
