#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/sched/signal.h>
#include <linux/ptrace.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/uaccess.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/task_work.h>
#include <linux/err.h>

#include "ice_compat.h"
#include "ice_ioctl.h"
#include "ice_inject.h"
#include "ice_sym.h"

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
    return 0;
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

struct ice_inject_ctx {
    struct task_struct  *task;
    struct completion    done;
    struct pt_regs       saved;
    struct callback_head tw;
    struct perf_event   *bp;
    uintptr_t            dlopen;
    uintptr_t            scratch;
    uintptr_t            handle;
    int                  state;
};

static struct ice_inject_ctx g_inj;

typedef void (*ice_bp_handler_t)(struct perf_event *, struct perf_sample_data *, struct pt_regs *);

static struct perf_event *(*ice_bp_register)(struct perf_event_attr *, ice_bp_handler_t,
                                             void *, struct task_struct *);
static int (*ice_bp_unregister)(struct perf_event *);
static void (*ice_perf_disable)(struct perf_event *);
static unsigned long (*ice_vm_mmap)(struct mm_struct *, unsigned long, unsigned long,
                                    unsigned long, unsigned long, unsigned long);
static int (*ice_vm_munmap)(struct mm_struct *, unsigned long, unsigned long);
static int (*ice_task_work_add)(struct task_struct *, struct callback_head *, int);

static void ice_inject_ret_hit(struct perf_event *bp, struct perf_sample_data *data,
                               struct pt_regs *regs)
{
    struct pt_regs *r = task_pt_regs(current);

    (void)data;
    if (g_inj.state != 1 || regs->pc != 0) {
        ice_perf_disable(bp);
        return;
    }

    g_inj.handle = r->regs[0];
    *r = g_inj.saved;
    ice_perf_disable(bp);
    g_inj.state = 2;
    complete(&g_inj.done);
}

static void ice_inject_work(struct callback_head *tw)
{
    struct pt_regs *r = task_pt_regs(current);

    (void)tw;
    if (g_inj.state != 1)
        return;

    g_inj.saved = *r;
    r->regs[0]  = g_inj.scratch;
    r->regs[1]  = 2;
    r->regs[30] = 0;
    r->pc       = g_inj.dlopen;
}

static void ice_inject_release(void)
{
    if (g_inj.bp) {
        ice_bp_unregister(g_inj.bp);
        g_inj.bp = NULL;
    }
    if (g_inj.task) {
        put_task_struct(g_inj.task);
        g_inj.task = NULL;
    }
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
    if (!ice_vm_mmap)
        ice_vm_mmap = (void *)ice_sym_lookup("vm_mmap");
    if (!ice_vm_munmap)
        ice_vm_munmap = (void *)ice_sym_lookup("vm_munmap");
    if (!ice_task_work_add)
        ice_task_work_add = (void *)ice_sym_lookup("task_work_add");
    if (!ice_bp_register)
        ice_bp_register = (void *)ice_sym_lookup("register_user_hw_breakpoint");
    if (!ice_bp_unregister)
        ice_bp_unregister = (void *)ice_sym_lookup("unregister_hw_breakpoint");
    if (!ice_perf_disable)
        ice_perf_disable = (void *)ice_sym_lookup("perf_event_disable");

    if (!ice_vm_mmap || !ice_task_work_add || !ice_bp_register ||
        !ice_bp_unregister || !ice_perf_disable) {
        pr_info("[IceDriver] inject symbol missing\n");
        return -1;
    }

    memset(&g_inj, 0, sizeof(g_inj));
    pr_info("[IceDriver] inject ready\n");
    return 0;
}

void ice_inject_exit(void)
{
    ice_inject_release();
}

long ice_inject_so(INJECT_SO *is)
{
    struct perf_event_attr at;
    struct task_struct *t;
    struct mm_struct *mm;
    char kpath[256];
    unsigned long addr, timeout;
    size_t lim;
    int len, ret;

    if (!is || !is->path || !is->dlopen)
        return -EINVAL;
    if (g_inj.state == 1)
        return -EBUSY;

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

    memset(&g_inj, 0, sizeof(g_inj));
    g_inj.task   = t;
    g_inj.dlopen = is->dlopen;
    init_completion(&g_inj.done);

    addr = ice_vm_mmap(mm, 0, PAGE_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, 0);
    if (IS_ERR_VALUE(addr)) {
        ret = -ENOMEM;
        is->state = ret;
        goto fail;
    }
    g_inj.scratch = addr;

    if (access_process_vm(t, addr, kpath, len, FOLL_WRITE) != len) {
        ret = -EFAULT;
        is->state = ret;
        goto fail_unmap;
    }

    memset(&at, 0, sizeof(at));
    at.type    = PERF_TYPE_BREAKPOINT;
    at.size    = sizeof(at);
    at.bp_type = HW_BREAKPOINT_X;
    at.bp_addr = 0;
    at.bp_len  = HW_BREAKPOINT_LEN_4;

    g_inj.bp = ice_bp_register ? ice_bp_register(&at, ice_inject_ret_hit, NULL, t) : NULL;
    if (!g_inj.bp) {
        ret = -EINVAL;
        is->state = ret;
        goto fail_unmap;
    }

    g_inj.state = 1;
    init_task_work(&g_inj.tw, ice_inject_work);
    ice_task_work_add(t, &g_inj.tw, TWA_RESUME);

    timeout = msecs_to_jiffies(is->timeout_ms > 0 ? is->timeout_ms
                                                 : ICE_INJECT_TIMEOUT);
    if (!wait_for_completion_timeout(&g_inj.done, timeout)) {
        g_inj.state = 3;
        ret = -ETIMEDOUT;
        is->state = ret;
        ice_inject_release();
        mmput(mm);
        return ret;
    }

    is->ret   = g_inj.handle;
    is->state = g_inj.handle ? 0 : -EIO;
    ret       = g_inj.handle ? 0 : -EIO;

    if (ice_vm_munmap)
        ice_vm_munmap(mm, g_inj.scratch, PAGE_SIZE);

    ice_inject_release();
    mmput(mm);
    return ret;

fail_unmap:
    if (ice_vm_munmap)
        ice_vm_munmap(mm, addr, PAGE_SIZE);
fail:
    ice_inject_release();
    mmput(mm);
    return ret;
}

#endif
