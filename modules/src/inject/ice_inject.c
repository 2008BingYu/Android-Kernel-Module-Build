#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>
#include <linux/ptrace.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/task_work.h>
#include <linux/err.h>

#include "ice_compat.h"
#include "ice_ioctl.h"
#include "ice_inject.h"
#include "ice_sym.h"
#include "ice_mem.h"

#if IS_ENABLED(CONFIG_HAVE_HW_BREAKPOINT)
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>
#define ICE_INJECT_OK 1
#else
#define ICE_INJECT_OK 0
#endif

#define ICE_INJECT_TIMEOUT 5000

#ifndef TWA_RESUME
#define TWA_RESUME true
#endif

#if !ICE_INJECT_OK

int ice_inject_init(void)
{
    pr_info("[IceDriver] inject disabled: no hw breakpoint\n");
    return -1;
}

void ice_inject_exit(void)
{
}

long ice_inject_so(INJECT_SO *is)
{
    (void)is;
    return -ENOSYS;
}

#else

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 9, 0)
#define ICE_TWA_ARG  enum task_work_notify_mode
#define ICE_TWA_MODE TWA_SIGNAL
#else
#define ICE_TWA_ARG  bool
#define ICE_TWA_MODE true
#endif

static struct perf_event *(*ice_bp_register)(struct perf_event_attr *, perf_overflow_handler_t,
                                             void *, struct task_struct *);
static void (*ice_bp_unregister)(struct perf_event *);
static void (*ice_perf_disable)(struct perf_event *);
static int (*ice_task_work_add)(struct task_struct *, struct callback_head *, ICE_TWA_ARG);

static struct {
    struct task_struct  *task;
    struct mm_struct    *mm;
    struct completion    done;
    struct pt_regs       saved;
    struct callback_head tw;
    struct perf_event   *bp;
    uintptr_t            scratch;
    uintptr_t            trap;
    uintptr_t            dlopen;
    uintptr_t            handle;
    uint32_t             flags;
    int                  state;
    bool                 work_pending;
    bool                 ready;
} g_inj;

static void ice_inject_reap(void)
{
    if (g_inj.work_pending)
        return;
    if (g_inj.bp) {
        ice_bp_unregister(g_inj.bp);
        g_inj.bp = NULL;
    }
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

static void ice_inject_work(struct callback_head *tw)
{
    struct pt_regs *r = task_pt_regs(current);

    (void)tw;
    g_inj.work_pending = false;
    g_inj.flags |= 1;
    pr_info("[IceDriver] inject work: state=%d\n", g_inj.state);

    if (g_inj.state != 1)
        return;

    g_inj.saved = *r;
    r->regs[0]  = g_inj.scratch;
    r->regs[1]  = 2;
    r->regs[30] = g_inj.trap;
    r->pc       = g_inj.dlopen;
}

static void ice_inject_ret_hit(struct perf_event *bp, struct perf_sample_data *data,
                               struct pt_regs *regs)
{
    struct pt_regs *r = task_pt_regs(current);

    (void)data;
    if (regs->pc != g_inj.trap || (g_inj.state != 1 && g_inj.state != 3)) {
        ice_perf_disable(bp);
        return;
    }

    g_inj.flags |= 2;
    pr_info("[IceDriver] inject ret hit\n");
    g_inj.handle = r->regs[0];
    *r = g_inj.saved;
    ice_perf_disable(bp);

    if (g_inj.state == 1)
        complete(&g_inj.done);
    g_inj.state = 2;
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
    if (!ice_bp_register)
        ice_bp_register = (void *)ice_sym_lookup("register_user_hw_breakpoint");
    if (!ice_bp_unregister)
        ice_bp_unregister = (void *)ice_sym_lookup("unregister_hw_breakpoint");
    if (!ice_perf_disable)
        ice_perf_disable = (void *)ice_sym_lookup("perf_event_disable");

    if (!ice_task_work_add || !ice_bp_register || !ice_bp_unregister || !ice_perf_disable) {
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
    struct perf_event_attr at;
    struct task_struct *t;
    struct mm_struct *mm;
    char   kpath[256];
    unsigned long timeout;
    size_t lim;
    int    len, ret = -EINVAL;

    if (!g_inj.ready)
        return -ENOSYS;

    ice_inject_reap();
    if (g_inj.task || g_inj.bp || g_inj.work_pending)
        return -EBUSY;

    if (!is || !is->path || !is->dlopen || !is->scratch || !is->trap)
        return -EINVAL;

    memset(kpath, 0, sizeof(kpath));
    lim = sizeof(kpath) - 1;
    if (strncpy_from_user(kpath, (void __user *)is->path, lim) < 0)
        return -EFAULT;
    len = (int)strlen(kpath) + 1;

    t = ice_inject_task(is->pid);
    if (!t)
        return -ESRCH;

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
    g_inj.ready    = true;
    g_inj.task     = t;
    g_inj.mm       = mm;
    g_inj.dlopen   = is->dlopen;
    g_inj.scratch  = is->scratch;
    g_inj.trap     = is->trap;
    init_completion(&g_inj.done);

    {
        COPY_MEMORY cm;

        memset(&cm, 0, sizeof(cm));
        cm.pid    = is->pid;
        cm.addr   = (uintptr_t)g_inj.scratch;
        cm.buffer = (void *)is->path;
        cm.size   = (size_t)len;

        if (ice_write_mem(&cm) <= 0) {
            ret = -EFAULT;
            goto fail;
        }
    }

    memset(&at, 0, sizeof(at));
    at.type    = PERF_TYPE_BREAKPOINT;
    at.size    = sizeof(at);
    at.bp_type = HW_BREAKPOINT_X;
    at.bp_addr = g_inj.trap;
    at.bp_len  = HW_BREAKPOINT_LEN_4;

    g_inj.bp = ice_bp_register(&at, ice_inject_ret_hit, NULL, t);
    if (!g_inj.bp) {
        ret = -ENODEV;
        goto fail;
    }

    g_inj.state = 1;
    g_inj.work_pending = true;
    init_task_work(&g_inj.tw, ice_inject_work);
    if (ice_task_work_add(t, &g_inj.tw, ICE_TWA_MODE)) {
        ret = -EAGAIN;
        goto fail;
    }

    timeout = msecs_to_jiffies(is->timeout_ms > 0 ? is->timeout_ms : ICE_INJECT_TIMEOUT);
    if (!wait_for_completion_timeout(&g_inj.done, timeout)) {
        pr_info("[IceDriver] inject timeout\n");
        g_inj.state = 3;
        is->state = -ETIMEDOUT;
        is->flags  = g_inj.flags;
        return -ETIMEDOUT;
    }

    is->ret   = g_inj.handle;
    is->flags = g_inj.flags;
    is->state = g_inj.handle ? 0 : -EIO;
    ret       = g_inj.handle ? 0 : -EIO;

    ice_inject_reap();
    return ret;

fail:
    pr_info("[IceDriver] inject fail ret=%d\n", ret);
    g_inj.state = 3;
    is->state = ret;
    if (g_inj.bp) {
        ice_bp_unregister(g_inj.bp);
        g_inj.bp = NULL;
    }
    put_task_struct(g_inj.task);
    g_inj.task = NULL;
    mmput(g_inj.mm);
    g_inj.mm = NULL;
    module_put(THIS_MODULE);
    return ret;
}

#endif
