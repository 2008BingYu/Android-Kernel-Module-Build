#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>
#include <linux/ptrace.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/task_work.h>
#include <linux/err.h>

#include "ice_compat.h"
#include "ice_ioctl.h"
#include "ice_inject.h"
#include "ice_mem.h"
#include "ice_sym.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 9, 0)
#define ICE_TWA_ARG  enum task_work_notify_mode
#define ICE_TWA_MODE TWA_SIGNAL
#else
#define ICE_TWA_ARG  bool
#define ICE_TWA_MODE true
#endif

static int (*ice_task_work_add)(struct task_struct *, struct callback_head *, ICE_TWA_ARG);

static struct {
    struct task_struct  *task;
    struct mm_struct    *mm;
    struct pt_regs       saved;
    struct callback_head tw;
    uintptr_t            cave;
    uintptr_t            dlopen;
    uintptr_t            handle;
    int                  state;
    bool                 work_pending;
    bool                 ready;
} g_inj;

static inline uint32_t ice_e_stp(int rt, int rt2, int rn, int off)
{ return 0xA9000000u | (((off / 8) & 0x7F) << 15) | (rt2 << 10) | (rn << 5) | rt; }

static inline uint32_t ice_e_ldp(int rt, int rt2, int rn, int off)
{ return 0xA9400000u | (((off / 8) & 0x7F) << 15) | (rt2 << 10) | (rn << 5) | rt; }

static inline uint32_t ice_e_str(int rt, int rn, int off)
{ return 0xF9000000u | ((off / 8) << 10) | (rn << 5) | rt; }

static inline uint32_t ice_e_ldr(int rt, int rn, int off)
{ return 0xF9400000u | ((off / 8) << 10) | (rn << 5) | rt; }

static inline uint32_t ice_e_ldrlit(int rt, int insn_off, int lit_off)
{ return 0x58000000u | ((((lit_off - insn_off) >> 2) & 0x7FFFF) << 5) | rt; }

static inline uint32_t ice_e_subsp(int imm) { return 0xD1000000u | (imm << 10) | (31 << 5) | 31; }
static inline uint32_t ice_e_addsp(int imm) { return 0x91000000u | (imm << 10) | (31 << 5) | 31; }
static inline uint32_t ice_e_movz(int rd, int imm) { return 0x52800000u | (imm << 5) | rd; }
static inline uint32_t ice_e_blr(int rn) { return 0xD63F0000u | (rn << 5); }
static inline uint32_t ice_e_br(int rn) { return 0xD61F0000u | (rn << 5); }

static int ice_inject_build_stub(uint8_t *out, uintptr_t cave, uintptr_t dlopen,
                                 const char *path, size_t path_len)
{
    const int lit_dlopen = 0x78;
    const int lit_path   = 0x80;
    const int path_at    = 0x88;
    uint32_t c[40];
    int n = 0;

    c[n++] = ice_e_subsp(0xC0);
    c[n++] = ice_e_stp(0, 1, 31, 0x00);
    c[n++] = ice_e_stp(2, 3, 31, 0x10);
    c[n++] = ice_e_stp(4, 5, 31, 0x20);
    c[n++] = ice_e_stp(6, 7, 31, 0x30);
    c[n++] = ice_e_stp(8, 9, 31, 0x40);
    c[n++] = ice_e_stp(10, 11, 31, 0x50);
    c[n++] = ice_e_stp(12, 13, 31, 0x60);
    c[n++] = ice_e_stp(14, 15, 31, 0x70);
    c[n++] = ice_e_stp(16, 17, 31, 0x80);
    c[n++] = ice_e_str(18, 31, 0x90);
    c[n++] = ice_e_str(30, 31, 0x98);
    c[n] = ice_e_ldrlit(0, n * 4, lit_path); n++;
    c[n++] = ice_e_movz(1, 2);
    c[n] = ice_e_ldrlit(16, n * 4, lit_dlopen); n++;
    c[n++] = ice_e_blr(16);
    c[n++] = ice_e_ldp(0, 1, 31, 0x00);
    c[n++] = ice_e_ldp(2, 3, 31, 0x10);
    c[n++] = ice_e_ldp(4, 5, 31, 0x20);
    c[n++] = ice_e_ldp(6, 7, 31, 0x30);
    c[n++] = ice_e_ldp(8, 9, 31, 0x40);
    c[n++] = ice_e_ldp(10, 11, 31, 0x50);
    c[n++] = ice_e_ldp(12, 13, 31, 0x60);
    c[n++] = ice_e_ldp(14, 15, 31, 0x70);
    c[n++] = ice_e_ldp(16, 17, 31, 0x80);
    c[n++] = ice_e_ldr(18, 31, 0x90);
    c[n++] = ice_e_ldr(30, 31, 0x98);
    c[n++] = ice_e_addsp(0xC0);
    c[n++] = ice_e_br(19);

    if (path_at + path_len + 1 > 0x100)
        return -ENAMETOOLONG;

    memset(out, 0, 0x100);
    for (int i = 0; i < n; i++)
        memcpy(out + i * 4, &c[i], 4);

    uint64_t lit[2];
    lit[0] = dlopen;
    lit[1] = cave + path_at;
    memcpy(out + lit_dlopen, &lit[0], 8);
    memcpy(out + lit_path, &lit[1], 8);
    memcpy(out + path_at, path, path_len);
    out[path_at + path_len] = 0;
    return 0;
}

static void ice_inject_work(struct callback_head *tw)
{
    struct pt_regs *r = task_pt_regs(current);

    (void)tw;
    g_inj.work_pending = false;

    if (g_inj.state != 1)
        return;

    g_inj.saved = *r;
    r->regs[19] = g_inj.saved.pc;
    r->pc       = g_inj.cave;
}

static void ice_inject_reap(void)
{
    if (g_inj.work_pending)
        return;
    if (g_inj.task) {
        put_task_struct(g_inj.task);
        g_inj.task = NULL;
    }
    if (g_inj.mm) {
        mmput(g_inj.mm);
        g_inj.mm = NULL;
        module_put(THIS_MODULE);
    }
    g_inj.state = 0;
}

static struct task_struct *ice_inject_task(pid_t pid)
{
    struct task_struct *t;

    rcu_read_lock();
    t = pid_task(find_vpid(pid), PIDTYPE_PID);
    if (t)
        get_task_struct(t);
    rcu_read_unlock();

    return t;
}

int ice_inject_init(void)
{
    if (!ice_task_work_add)
        ice_task_work_add = (void *)ice_sym_lookup("task_work_add");

    if (!ice_task_work_add) {
        pr_info("[IceDriver] inject symbol missing\n");
        return -1;
    }

    memset(&g_inj, 0, sizeof(g_inj));
    g_inj.ready = true;
    pr_info("[IceDriver] inject ready\n");
    return 0;
}

void ice_inject_exit(void)
{
    ice_inject_reap();
}

long ice_inject_so(INJECT_SO *is)
{
    struct task_struct *t;
    struct mm_struct *mm;
    COPY_MEMORY cm;
    uint8_t stub[0x100];
    char kpath[256];
    size_t lim;
    int len, ret = -EINVAL;

    if (!g_inj.ready)
        return -ENOSYS;

    ice_inject_reap();
    if (g_inj.task || g_inj.work_pending)
        return -EBUSY;

    if (!is || !is->path || !is->dlopen || !is->cave || !is->stub)
        return -EINVAL;

    memset(kpath, 0, sizeof(kpath));
    lim = sizeof(kpath) - 1;
    if (strncpy_from_user(kpath, (void __user *)is->path, lim) < 0)
        return -EFAULT;
    len = (int)strlen(kpath);

    ret = ice_inject_build_stub(stub, is->cave, is->dlopen, kpath, (size_t)len);
    if (ret)
        goto fail;

    t = ice_inject_task(is->pid);
    if (!t) {
        ret = -ESRCH;
        goto fail;
    }

    mm = get_task_mm(t);
    if (!mm) {
        put_task_struct(t);
        return -ESRCH;
    }

    if (!try_module_get(THIS_MODULE)) {
        put_task_struct(t);
        mmput(mm);
        return -ENODEV;
    }

    memset(&g_inj, 0, sizeof(g_inj));
    g_inj.ready   = true;
    g_inj.task    = t;
    g_inj.mm      = mm;
    g_inj.cave    = is->cave;
    g_inj.dlopen  = is->dlopen;

    if (copy_to_user((void __user *)is->stub, stub, sizeof(stub))) {
        ret = -EFAULT;
        goto fail;
    }

    memset(&cm, 0, sizeof(cm));
    cm.pid    = is->pid;
    cm.addr   = (uintptr_t)is->cave;
    cm.buffer = (void *)is->stub;
    cm.size   = sizeof(stub);
    if (ice_write_mem(&cm) <= 0) {
        ret = -EFAULT;
        goto fail;
    }

    g_inj.state = 1;
    g_inj.work_pending = true;
    init_task_work(&g_inj.tw, ice_inject_work);
    if (ice_task_work_add(t, &g_inj.tw, ICE_TWA_MODE)) {
        ret = -EAGAIN;
        goto fail;
    }

    is->state = 1;
    return 0;

fail:
    pr_info("[IceDriver] inject fail ret=%d\n", ret);
    g_inj.state = 3;
    is->state = ret;
    ice_inject_reap();
    return ret;
}
