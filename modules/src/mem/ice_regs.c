#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/refcount.h>
#include <linux/delay.h>
#include <linux/pid.h>
#include <linux/uaccess.h>
#include <linux/task_work.h>
#include <linux/thread_info.h>
#include <linux/version.h>
#include <asm/ptrace.h>
#include <asm/thread_info.h>

#include "ice_compat.h"
#include "ice_ioctl.h"
#include "ice_regs.h"
#include "ice_sym.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
typedef int (*ice_twa_fn)(struct task_struct *, struct callback_head *,
                          enum task_work_notify_mode);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 9, 0)
#define ICE_TWA_FLAG TWA_SIGNAL
#else
#define ICE_TWA_FLAG TWA_RESUME
#endif
#else
typedef bool (*ice_twa_fn)(struct task_struct *, struct callback_head *, bool);
#define ICE_TWA_FLAG true
#endif

typedef void (*ice_fpsimd_fn)(void);
typedef void (*ice_fpsimd_update_fn)(const struct user_fpsimd_state *);

static ice_twa_fn           g_task_work_add;
static ice_fpsimd_fn        g_fpsimd_preserve;
static ice_fpsimd_update_fn g_fpsimd_update;

static struct task_struct *ice_get_task(pid_t pid, pid_t tid)
{
    struct task_struct *t;
    pid_t id = tid ? tid : pid;

    if (pid <= 0 || id <= 0)
        return NULL;

    rcu_read_lock();
    t = pid_task(find_vpid(id), PIDTYPE_PID);
    if (t && t->tgid != pid)
        t = NULL;
    if (t)
        get_task_struct(t);
    rcu_read_unlock();

    return t;
}

static void ice_fpsimd_save(REGS_IO *ri, struct task_struct *t)
{
    struct user_fpsimd_state *st = &t->thread.uw.fpsimd_state;

    if (t == current && g_fpsimd_preserve)
        g_fpsimd_preserve();

    memcpy(ri->v, st->vregs, sizeof(ri->v));
    ri->fpsr = st->fpsr;
    ri->fpcr = st->fpcr;
}

static void ice_fpsimd_load(const REGS_IO *ri, struct task_struct *t)
{
    struct user_fpsimd_state *st = &t->thread.uw.fpsimd_state;

    if (t == current && g_fpsimd_preserve)
        g_fpsimd_preserve();

    memcpy(st->vregs, ri->v, sizeof(ri->v));
    st->fpsr = ri->fpsr;
    st->fpcr = ri->fpcr;

    if (t == current && g_fpsimd_update)
        g_fpsimd_update(st);
    else
        set_tsk_thread_flag(t, TIF_FOREIGN_FPSTATE);
}

static void ice_regs_save(REGS_IO *ri, const struct pt_regs *r, struct task_struct *t)
{
    int i;

    ri->pc     = r->pc;
    ri->sp     = r->sp;
    ri->pstate = r->pstate;
    for (i = 0; i < 31; i++)
        ri->x[i] = r->regs[i];

    ice_fpsimd_save(ri, t);
}

static void ice_regs_load(const REGS_IO *ri, struct pt_regs *r, struct task_struct *t)
{
    int i;

    r->pc = ri->pc;
    r->sp = ri->sp;
    if (ri->pstate)
        r->pstate = ri->pstate;
    for (i = 0; i < 31; i++)
        r->regs[i] = ri->x[i];

    ice_fpsimd_load(ri, t);
}

struct ice_regs_req {
    struct callback_head work;
    struct completion done;
    refcount_t refs;
    REGS_IO ri;
    bool write;
    bool expired;
    int status;
};

static void ice_regs_req_put(struct ice_regs_req *req)
{
    if (refcount_dec_and_test(&req->refs)) {
        kfree(req);
        module_put(THIS_MODULE);
    }
}

static ICE_NOCFI void ice_regs_apply(struct callback_head *work)
{
    struct ice_regs_req *req = container_of(work, struct ice_regs_req, work);

    if (!READ_ONCE(req->expired)) {
        struct pt_regs *r;

        if (current->flags & PF_EXITING) {
            req->status = -ESRCH;
            complete(&req->done);
        } else if (!(r = task_pt_regs(current))) {
            req->status = -EFAULT;
            complete(&req->done);
        } else {
            if (req->write)
                ice_regs_load(&req->ri, r, current);
            else
                ice_regs_save(&req->ri, r, current);
            req->status = 0;
            complete(&req->done);
        }
    }

    ice_regs_req_put(req);
}

static int ice_regs_request(REGS_IO *ri, bool write)
{
    struct task_struct *t;
    struct ice_regs_req *req;
    unsigned int timeout;
    long left;
    int ret;

    if (!ri || ri->pid <= 0)
        return -EINVAL;
    if (!g_task_work_add)
        return -ENOSYS;

    t = ice_get_task(ri->pid, ri->tid);
    if (!t)
        return -ESRCH;
    if (READ_ONCE(t->exit_state)) {
        put_task_struct(t);
        return -ESRCH;
    }

    req = kzalloc(sizeof(*req), GFP_KERNEL);
    if (!req) {
        put_task_struct(t);
        return -ENOMEM;
    }

    if (!try_module_get(THIS_MODULE)) {
        kfree(req);
        put_task_struct(t);
        return -ENODEV;
    }

    req->ri = *ri;
    req->write = write;
    req->status = -EAGAIN;
    init_completion(&req->done);
    refcount_set(&req->refs, 2);
    init_task_work(&req->work, ice_regs_apply);

    if (g_task_work_add(t, &req->work, ICE_TWA_FLAG)) {
        kfree(req);
        module_put(THIS_MODULE);
        put_task_struct(t);
        return -EINVAL;
    }
    put_task_struct(t);

    timeout = ri->timeout_ms > 0 ? (unsigned int)ri->timeout_ms : 1000;
    left = wait_for_completion_interruptible_timeout(&req->done,
                                                     msecs_to_jiffies(timeout));

    if (left > 0) {
        ret = req->status;
        if (ret == 0 && !write)
            *ri = req->ri;
    } else if (left == 0) {
        WRITE_ONCE(req->expired, true);
        ret = -ETIMEDOUT;
    } else {
        WRITE_ONCE(req->expired, true);
        ret = -ERESTARTSYS;
    }

    ice_regs_req_put(req);
    return ret;
}

int ice_get_regs(REGS_IO *ri)
{
    return ice_regs_request(ri, false);
}

ICE_NOCFI int ice_set_regs(REGS_IO *ri)
{
    return ice_regs_request(ri, true);
}

ICE_NOCFI int ice_wait_remote(WAIT_IO *wi)
{
    unsigned long deadline;
    int ret;

    if (!wi || wi->pid <= 0)
        return -EINVAL;

    wi->status = WAIT_TIMEOUT;
    wi->pc     = 0;
    wi->x0     = 0;

    deadline = jiffies + msecs_to_jiffies(wi->timeout_ms > 0 ? (unsigned int)wi->timeout_ms : 1000);

    for (;;) {
        struct task_struct *t;
        REGS_IO ri;
        long remain_ms;
        int slice;

        t = ice_get_task(wi->pid, wi->tid);
        if (!t) {
            wi->status = WAIT_EXITED;
            return 0;
        }
        if (READ_ONCE(t->exit_state)) {
            put_task_struct(t);
            wi->status = WAIT_EXITED;
            return 0;
        }
        put_task_struct(t);

        if (time_after_eq(jiffies, deadline))
            remain_ms = 0;
        else
            remain_ms = (long)jiffies_to_msecs(deadline - jiffies);
        slice = remain_ms > 50 ? 50 : (int)remain_ms;
        if (slice < 1)
            slice = 1;

        memset(&ri, 0, sizeof(ri));
        ri.pid = wi->pid;
        ri.tid = wi->tid;
        ri.timeout_ms = slice;

        ret = ice_get_regs(&ri);
        if (ret == -ESRCH) {
            wi->status = WAIT_EXITED;
            return 0;
        }
        if (ret == -ERESTARTSYS)
            return ret;

        if (ret == 0) {
            wi->pc = ri.pc;
            wi->x0 = ri.x[0];
            if (ri.pc == wi->expect_pc) {
                wi->status = WAIT_MATCHED;
                return 0;
            }
        }

        if (time_after_eq(jiffies, deadline)) {
            wi->status = WAIT_TIMEOUT;
            return 0;
        }
        if (signal_pending(current))
            return -ERESTARTSYS;

        msleep_interruptible(2);
    }
}

int ice_regs_init(void)
{
    g_task_work_add   = (ice_twa_fn)ice_sym_lookup("task_work_add");
    g_fpsimd_preserve = (ice_fpsimd_fn)ice_sym_lookup("fpsimd_preserve_current_state");
    g_fpsimd_update   = (ice_fpsimd_update_fn)ice_sym_lookup("fpsimd_update_current_state");

    pr_info("[IceDriver] regs: task_work_add=%s fpsimd=%s/%s\n",
            g_task_work_add ? "ok" : "missing",
            g_fpsimd_preserve ? "ok" : "missing",
            g_fpsimd_update ? "ok" : "missing");

    return 0;
}

void ice_regs_exit(void)
{
    g_task_work_add   = NULL;
    g_fpsimd_preserve = NULL;
    g_fpsimd_update   = NULL;
}
