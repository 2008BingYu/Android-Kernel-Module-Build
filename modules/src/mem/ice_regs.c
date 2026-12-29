#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/sched/mm.h>
#include <linux/mman.h>
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/refcount.h>
#include <linux/delay.h>
#include <linux/pid.h>
#include <linux/uaccess.h>
#include <linux/task_work.h>
#include <linux/kprobes.h>
#include <linux/thread_info.h>
#include <linux/version.h>
#include <asm/ptrace.h>
#include <asm/thread_info.h>

#include "ice_compat.h"
#include "ice_ioctl.h"
#include "ice_regs.h"
#include "ice_sym.h"
#include "ice_mem.h"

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

typedef void (*ice_mm_fn)(struct mm_struct *);
typedef pgprot_t (*ice_vm_prot_fn)(unsigned long);
typedef int (*ice_munmap_fn)(unsigned long, size_t);

static ice_mm_fn      g_kthread_use_mm;
static ice_mm_fn      g_kthread_unuse_mm;
static ice_vm_prot_fn g_vm_get_page_prot;
static ice_munmap_fn  g_vm_munmap;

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

static struct mm_struct *ice_get_mm(pid_t pid)
{
    struct task_struct *t;
    struct mm_struct *mm;

    t = ice_get_task(pid, 0);
    if (!t)
        return NULL;

    mm = get_task_mm(t);
    put_task_struct(t);
    return mm;
}

static ICE_NOCFI void ice_fpsimd_save(REGS_IO *ri, struct task_struct *t)
{
    struct user_fpsimd_state *st = &t->thread.uw.fpsimd_state;

    if (t == current && g_fpsimd_preserve)
        g_fpsimd_preserve();

    memcpy(ri->v, st->vregs, sizeof(ri->v));
    ri->fpsr = st->fpsr;
    ri->fpcr = st->fpcr;
}

static ICE_NOCFI void ice_fpsimd_load(const REGS_IO *ri, struct task_struct *t)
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
    bool swap;
    bool expired;
    int status;
    int is_syscall;
    uint64_t entry;
    uint64_t park;
    uint64_t nr;
    uint64_t args[8];
    REGS_IO saved;
    REGS_IO call;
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
        } else if (req->swap) {
            int i;

            ice_regs_save(&req->saved, r, current);
            req->call = req->saved;
            if (req->is_syscall) {
                req->call.x[8] = req->nr;
                for (i = 0; i < 6 && i < 31; i++)
                    req->call.x[i] = req->args[i];
                req->call.pc = req->entry;
            } else {
                for (i = 0; i < 18 && i < 31; i++)
                    req->call.x[i] = req->ri.x[i];
                for (i = 18; i < 30; i++)
                    if (req->ri.x[i])
                        req->call.x[i] = req->ri.x[i];
                if (req->ri.sp)
                    req->call.sp = req->ri.sp;
                if (req->ri.pstate)
                    req->call.pstate = req->ri.pstate;
                memcpy(req->call.v, req->ri.v, sizeof(req->call.v));
                if (req->ri.fpsr)
                    req->call.fpsr = req->ri.fpsr;
                if (req->ri.fpcr)
                    req->call.fpcr = req->ri.fpcr;
                req->call.pc = req->entry;
            }
            req->call.x[30] = req->park;
            ice_regs_load(&req->call, r, current);
            req->status = 0;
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

static int ice_remote_call_internal(REGS_IO *ri);
static ICE_NOCFI int ice_regs_request_raw(REGS_IO *ri, bool write);

static int ice_regs_request(REGS_IO *ri, bool write)
{
    if (!ri || ri->pid <= 0)
        return -EINVAL;
    if (write && (ri->flags & (REGS_FLAG_CALL | REGS_FLAG_SYSCALL)))
        return ice_remote_call_internal(ri);
    return ice_regs_request_raw(ri, write);
}

static ICE_NOCFI int ice_regs_request_raw(REGS_IO *ri, bool write)
{
    struct task_struct *t;
    struct ice_regs_req *req;
    unsigned int timeout;
    long left;
    int ret;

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

static ICE_NOCFI int ice_swap_request(REGS_IO *in, uint64_t entry, uint64_t park,
                            bool is_syscall, REGS_IO *saved_out,
                            unsigned int timeout_ms)
{
    struct task_struct *t;
    struct ice_regs_req *req;
    long left;
    int ret, i;

    if (!in || !g_task_work_add)
        return -ENOSYS;

    t = ice_get_task(in->pid, in->tid);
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

    req->ri = *in;
    req->swap = true;
    req->is_syscall = is_syscall ? 1 : 0;
    req->entry = entry;
    req->park = park;
    req->nr = in->pc;
    for (i = 0; i < 8; i++)
        req->args[i] = in->x[i];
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

    left = wait_for_completion_interruptible_timeout(&req->done,
                                                     msecs_to_jiffies(timeout_ms));

    if (left > 0) {
        ret = req->status;
        if (ret == 0 && saved_out)
            *saved_out = req->saved;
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

struct ice_map_work {
    struct work_struct work;
    struct completion done;
    struct mm_struct *mm;
    unsigned long len;
    unsigned long prot;
    unsigned long addr;
    int ret;
};

static ICE_NOCFI void ice_vma_enable_exec(struct mm_struct *mm, unsigned long addr,
                                          unsigned long len)
{
    struct vm_area_struct *vma;
    unsigned long end = addr + len;

    if (!g_vm_get_page_prot)
        return;

    mmap_write_lock(mm);
    vma = find_vma(mm, addr);
    if (vma && vma->vm_start <= addr && vma->vm_end >= end) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
        vm_flags_set(vma, VM_EXEC | VM_MAYEXEC);
#else
        vma->vm_flags |= VM_EXEC | VM_MAYEXEC;
#endif
        vma->vm_page_prot = g_vm_get_page_prot(vma->vm_flags);
    }
    mmap_write_unlock(mm);
}

static ICE_NOCFI void ice_map_work_fn(struct work_struct *work)
{
    struct ice_map_work *w = container_of(work, struct ice_map_work, work);
    unsigned long prot = w->prot & (PROT_READ | PROT_WRITE);

    if (g_kthread_use_mm)
        g_kthread_use_mm(w->mm);

    if (!prot)
        prot = PROT_READ;

    w->addr = vm_mmap(NULL, 0, w->len, prot,
                      MAP_PRIVATE | MAP_ANONYMOUS, 0);
    if (IS_ERR_VALUE(w->addr)) {
        w->ret = (int)w->addr;
        w->addr = 0;
    } else {
        if (w->prot & PROT_EXEC)
            ice_vma_enable_exec(w->mm, w->addr, w->len);
        w->ret = 0;
    }

    if (g_kthread_unuse_mm)
        g_kthread_unuse_mm(w->mm);

    complete(&w->done);
}

static int ice_do_map(struct mm_struct *mm, unsigned long len,
                      unsigned long prot, unsigned long *out)
{
    struct ice_map_work *w;
    int ret;

    if (!out || !mm || !len)
        return -EINVAL;
    if (!g_kthread_use_mm || !g_kthread_unuse_mm)
        return -ENOSYS;
    if (!try_module_get(THIS_MODULE))
        return -ENODEV;

    *out = 0;
    w = kzalloc(sizeof(*w), GFP_KERNEL);
    if (!w) {
        module_put(THIS_MODULE);
        return -ENOMEM;
    }

    w->mm   = mm;
    w->len  = PAGE_ALIGN(len);
    w->prot = prot;
    init_completion(&w->done);
    INIT_WORK(&w->work, ice_map_work_fn);

    if (!queue_work_on(WORK_CPU_UNBOUND, system_wq, &w->work)) {
        kfree(w);
        module_put(THIS_MODULE);
        return -EBUSY;
    }

    wait_for_completion(&w->done);
    ret = w->ret;
    if (!ret)
        *out = w->addr;

    kfree(w);
    module_put(THIS_MODULE);
    return ret;
}

struct ice_unmap_work {
    struct work_struct work;
    struct completion done;
    struct mm_struct *mm;
    unsigned long addr;
    unsigned long len;
    int ret;
};

static ICE_NOCFI void ice_unmap_work_fn(struct work_struct *work)
{
    struct ice_unmap_work *w = container_of(work, struct ice_unmap_work, work);

    if (g_kthread_use_mm)
        g_kthread_use_mm(w->mm);

    w->ret = g_vm_munmap ? g_vm_munmap(w->addr, w->len) : -ENOSYS;

    if (g_kthread_unuse_mm)
        g_kthread_unuse_mm(w->mm);

    complete(&w->done);
}

static int ice_do_unmap(struct mm_struct *mm, unsigned long addr, unsigned long len)
{
    struct ice_unmap_work *w;
    int ret;

    if (!mm || !addr || !len)
        return -EINVAL;
    if (!g_kthread_use_mm || !g_kthread_unuse_mm)
        return -ENOSYS;
    if (!g_vm_munmap)
        return -ENOSYS;
    if (!try_module_get(THIS_MODULE))
        return -ENODEV;

    w = kzalloc(sizeof(*w), GFP_KERNEL);
    if (!w) {
        module_put(THIS_MODULE);
        return -ENOMEM;
    }

    w->mm   = mm;
    w->addr = addr;
    w->len  = PAGE_ALIGN(len);
    w->ret  = -EINPROGRESS;
    init_completion(&w->done);
    INIT_WORK(&w->work, ice_unmap_work_fn);

    if (!queue_work_on(WORK_CPU_UNBOUND, system_wq, &w->work)) {
        kfree(w);
        module_put(THIS_MODULE);
        return -EBUSY;
    }

    wait_for_completion(&w->done);
    ret = w->ret;
    kfree(w);
    module_put(THIS_MODULE);
    return ret;
}

/*
 * 桩页布局（48 字节）：
 *   0x00 mov x8, #178          ; gettid
 *   0x04 svc #0                ; 进内核触发 kprobe/kretprobe
 *   0x08 b   .                 ; 仅轮询兜底路径会走到
 *   0x0c svc #0                ; 老路径用，保留
 *   0x10 ret                   ; 老路径用，保留
 *   0x14 ldr x0,  [pc, #12]    ; gadget：从 page+0x20 取回原返回值
 *   0x18 ldr x16, [pc, #16]    ; 从 page+0x28 取回原 pc
 *   0x1c br  x16               ; 跳回原代码
 *   0x20 .quad 原 x0
 *   0x28 .quad 原 pc
 */
static const unsigned char ice_stub_code[48] = {
    0x48, 0x16, 0x80, 0xD2,
    0x01, 0x00, 0x00, 0xD4,
    0x00, 0x00, 0x00, 0x14,
    0x01, 0x00, 0x00, 0xD4,
    0xC0, 0x03, 0x5F, 0xD6,
    0x60, 0x00, 0x00, 0x58,
    0x90, 0x00, 0x00, 0x58,
    0x00, 0x02, 0x1F, 0xD6,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

#define ICE_STUB_GADGET   20UL
#define ICE_STUB_X0_OFF   32UL
#define ICE_STUB_PC_OFF   40UL

struct ice_call_ctx {
    struct list_head node;
    struct completion done;
    REGS_IO saved;
    REGS_IO regs;
    pid_t pid;
    pid_t tipid;
    unsigned long notify_ret;
    struct mm_struct *mm;
    unsigned long page;
    bool restored;
};

static LIST_HEAD(g_call_list);
static DEFINE_SPINLOCK(g_call_lock);
static bool g_park_kp_ok;
static int g_park_mode;        /* 0=无, 1=kretprobe, 2=kprobe+gadget */

/* kretprobe 入口：直接恢复全部寄存器并回原代码，返回值由 ret handler 换回 */
static ICE_NOCFI int ice_park_entry(struct kretprobe_instance *ri,
                                    struct pt_regs *regs)
{
    struct ice_call_ctx *ctx;
    struct pt_regs *u;
    unsigned long flags;
    int i, found = 0;

    u = task_pt_regs(current);

    spin_lock_irqsave(&g_call_lock, flags);
    list_for_each_entry(ctx, &g_call_list, node) {
        if (ctx->pid != current->tgid || ctx->tipid != current->pid ||
            u->pc != ctx->notify_ret)
            continue;

        for (i = 0; i < 31; i++)
            ctx->regs.x[i] = u->regs[i];
        ctx->regs.sp = u->sp;
        ctx->regs.pc = u->pc;
        ctx->regs.pstate = u->pstate;
        ice_fpsimd_save(&ctx->regs, current);

        *(u64 *)ri->data = ctx->saved.x[0];
        ice_regs_load(&ctx->saved, u, current);
        ctx->restored = true;
        complete(&ctx->done);
        found = 1;
        break;
    }
    spin_unlock_irqrestore(&g_call_lock, flags);

    return found ? 0 : 1;
}

static ICE_NOCFI int ice_park_ret(struct kretprobe_instance *ri,
                                  struct pt_regs *regs)
{
    regs->regs[0] = *(u64 *)ri->data;
    return 0;
}

static struct kretprobe g_park_krp = {
    .kp.symbol_name = "__arm64_sys_gettid",
    .entry_handler   = ice_park_entry,
    .handler         = ice_park_ret,
    .data_size       = sizeof(u64),
    .maxactive       = 512,
};

/* 无 kretprobe 时的兜底：普通 kprobe + 桩页 gadget */
static ICE_NOCFI int ice_park_pre(struct kprobe *p, struct pt_regs *r)
{
    struct ice_call_ctx *ctx;
    struct pt_regs *u;
    unsigned long flags;
    int i;

    u = task_pt_regs(current);

    spin_lock_irqsave(&g_call_lock, flags);
    list_for_each_entry(ctx, &g_call_list, node) {
        if (ctx->pid != current->tgid || ctx->tipid != current->pid ||
            u->pc != ctx->notify_ret)
            continue;

        for (i = 0; i < 31; i++)
            ctx->regs.x[i] = u->regs[i];
        ctx->regs.sp = u->sp;
        ctx->regs.pc = u->pc;
        ctx->regs.pstate = u->pstate;
        ice_fpsimd_save(&ctx->regs, current);

        if (ctx->mm && ctx->page) {
            REGS_IO tmp = ctx->saved;
            u64 data[2];

            data[0] = ctx->saved.x[0];
            data[1] = ctx->saved.pc;
            ice_write_remote(ctx->mm, ctx->page + ICE_STUB_X0_OFF,
                             data, sizeof(data));
            tmp.pc = ctx->page + ICE_STUB_GADGET;
            ice_regs_load(&tmp, u, current);
            ctx->restored = true;
        }
        complete(&ctx->done);
        break;
    }
    spin_unlock_irqrestore(&g_call_lock, flags);

    return 0;
}

static struct kprobe g_park_kp = {
    .symbol_name = "__arm64_sys_gettid",
    .pre_handler = ice_park_pre,
};

static ICE_NOCFI int ice_remote_call_internal(REGS_IO *ri)
{
    struct ice_call_ctx *ctx;
    struct mm_struct *mm;
    unsigned long page = 0;
    unsigned long park, svc, spin;
    unsigned int timeout;
    unsigned long deadline;
    int ret;
    bool is_syscall;
    bool listed = false;
    bool restored = false;

    if (!ri || ri->pid <= 0 || !ri->pc)
        return -EINVAL;

    is_syscall = (ri->flags & REGS_FLAG_SYSCALL) != 0;

    timeout = ri->timeout_ms > 0 ? (unsigned int)ri->timeout_ms : 500;
    if (timeout > 60000)
        timeout = 60000;

    ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
    if (!ctx)
        return -ENOMEM;

    mm = ice_get_mm(ri->pid);
    if (!mm) {
        kfree(ctx);
        return -ESRCH;
    }

    ret = ice_do_map(mm, PAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, &page);
    if (ret)
        goto out_mm;

    park = page;
    spin = page + 8;
    svc  = page + 12;

    ret = ice_write_remote(mm, page, ice_stub_code, sizeof(ice_stub_code));
    if (ret)
        goto out_unmap;

    init_completion(&ctx->done);
    ctx->pid = ri->pid;
    ctx->tipid = ri->tid ? ri->tid : ri->pid;
    ctx->notify_ret = spin;
    ctx->mm = mm;
    ctx->page = page;

    if (g_park_kp_ok) {
        spin_lock_irq(&g_call_lock);
        list_add(&ctx->node, &g_call_list);
        spin_unlock_irq(&g_call_lock);
        listed = true;
    }

    ret = ice_swap_request(ri, is_syscall ? svc : ri->pc, park,
                           is_syscall, &ctx->saved, timeout);
    if (ret) {
        if (listed) {
            spin_lock_irq(&g_call_lock);
            list_del(&ctx->node);
            spin_unlock_irq(&g_call_lock);
        }
        goto out_unmap;
    }

    ctx->saved.pid = ri->pid;
    ctx->saved.tid = ri->tid;
    ctx->saved.timeout_ms = 1000;

    deadline = jiffies + msecs_to_jiffies(timeout);
    ret = -ETIMEDOUT;

    if (g_park_kp_ok) {
        long left;

        left = wait_for_completion_interruptible_timeout(&ctx->done,
                                                         msecs_to_jiffies(timeout));
        spin_lock_irq(&g_call_lock);
        list_del(&ctx->node);
        restored = ctx->restored;
        spin_unlock_irq(&g_call_lock);

        if (left > 0) {
            int k;
            for (k = 0; k < 31; k++)
                ri->x[k] = ctx->regs.x[k];
            memcpy(ri->v, ctx->regs.v, sizeof(ri->v));
            ri->sp = ctx->regs.sp;
            ri->pstate = ctx->regs.pstate;
            ri->fpsr = ctx->regs.fpsr;
            ri->fpcr = ctx->regs.fpcr;
            ret = 0;
        } else if (left == 0) {
            ret = -ETIMEDOUT;
        } else {
            ret = -ERESTARTSYS;
        }
    } else {
        for (;;) {
            struct task_struct *t;
            long remain_ms;
            int slice;
            int gr;

            t = ice_get_task(ri->pid, ri->tid);
            if (!t) {
                ret = -ESRCH;
                break;
            }
            if (READ_ONCE(t->exit_state)) {
                put_task_struct(t);
                ret = -ESRCH;
                break;
            }
            put_task_struct(t);

            if (time_after_eq(jiffies, deadline))
                remain_ms = 0;
            else
                remain_ms = (long)jiffies_to_msecs(deadline - jiffies);
            slice = remain_ms > 50 ? 50 : (int)remain_ms;
            if (slice < 1)
                slice = 1;

            memset(&ctx->regs, 0, sizeof(ctx->regs));
            ctx->regs.pid = ri->pid;
            ctx->regs.tid = ri->tid;
            ctx->regs.timeout_ms = slice;

            gr = ice_regs_request_raw(&ctx->regs, false);
            if (gr == -ESRCH) {
                ret = -ESRCH;
                break;
            }
            if (gr == 0 && ctx->regs.pc == spin) {
                int k;
                for (k = 0; k < 31; k++)
                    ri->x[k] = ctx->regs.x[k];
                memcpy(ri->v, ctx->regs.v, sizeof(ri->v));
                ri->sp = ctx->regs.sp;
                ri->pstate = ctx->regs.pstate;
                ri->fpsr = ctx->regs.fpsr;
                ri->fpcr = ctx->regs.fpcr;
                ret = 0;
                break;
            }

            if (time_after_eq(jiffies, deadline)) {
                ret = -ETIMEDOUT;
                break;
            }
            if (signal_pending(current)) {
                ret = -ERESTARTSYS;
                break;
            }
            msleep_interruptible(2);
        }
    }

    if (!restored) {
        ctx->saved.timeout_ms = 1000;
        {
            int rr = ice_regs_request_raw(&ctx->saved, true);
            if (ret == 0 && rr)
                ret = rr;
        }
    }

out_unmap:
    {
        int ur = ice_do_unmap(mm, page, PAGE_SIZE);
        if (ret == 0 && ur)
            ret = ur;
    }
out_mm:
    mmput(mm);
    kfree(ctx);
    return ret;
}

int ice_regs_init(void)
{
    g_task_work_add   = (ice_twa_fn)ice_sym_lookup("task_work_add");
    g_fpsimd_preserve = (ice_fpsimd_fn)ice_sym_lookup("fpsimd_preserve_current_state");
    g_fpsimd_update   = (ice_fpsimd_update_fn)ice_sym_lookup("fpsimd_update_current_state");
    g_kthread_use_mm   = (ice_mm_fn)ice_sym_lookup("kthread_use_mm");
    g_kthread_unuse_mm = (ice_mm_fn)ice_sym_lookup("kthread_unuse_mm");
    g_vm_get_page_prot = (ice_vm_prot_fn)ice_sym_lookup("vm_get_page_prot");
    g_vm_munmap        = (ice_munmap_fn)ice_sym_lookup("vm_munmap");

    g_park_mode = 0;
    g_park_kp_ok = false;
    if (register_kretprobe(&g_park_krp) == 0) {
        g_park_mode = 1;
        g_park_kp_ok = true;
    } else if (register_kprobe(&g_park_kp) == 0) {
        g_park_mode = 2;
        g_park_kp_ok = true;
    }

    pr_info("[IceDriver] regs: task_work_add=%s fpsimd=%s/%s use_mm=%s vm_munmap=%s exec=%s park=%s\n",
            g_task_work_add ? "ok" : "missing",
            g_fpsimd_preserve ? "ok" : "missing",
            g_fpsimd_update ? "ok" : "missing",
            (g_kthread_use_mm && g_kthread_unuse_mm) ? "ok" : "missing",
            g_vm_munmap ? "ok" : "missing",
            g_vm_get_page_prot ? "ok" : "missing",
            g_park_mode == 1 ? "kretprobe" :
            g_park_mode == 2 ? "kprobe-gadget" : "fallback-poll");

    return 0;
}

void ice_regs_exit(void)
{
    if (g_park_mode == 1)
        unregister_kretprobe(&g_park_krp);
    else if (g_park_mode == 2)
        unregister_kprobe(&g_park_kp);
    g_park_mode = 0;
    g_park_kp_ok = false;
    g_task_work_add   = NULL;
    g_fpsimd_preserve = NULL;
    g_fpsimd_update   = NULL;
    g_kthread_use_mm   = NULL;
    g_kthread_unuse_mm = NULL;
    g_vm_get_page_prot = NULL;
    g_vm_munmap        = NULL;
}
