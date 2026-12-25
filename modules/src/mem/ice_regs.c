#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/completion.h>
#include <linux/workqueue.h>
#include <linux/pid.h>
#include <linux/uaccess.h>
#include <linux/task_work.h>
#include <linux/mman.h>
#include <linux/thread_info.h>
#include <linux/version.h>
#include <asm/ptrace.h>

#include "ice_compat.h"
#include "ice_ioctl.h"
#include "ice_regs.h"
#include "ice_sym.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 8, 0)
typedef int (*ice_twa_fn)(struct task_struct *, struct callback_head *,
                          enum task_work_notify_mode);
#define ICE_TWA_RESUME TWA_RESUME
#else
typedef bool (*ice_twa_fn)(struct task_struct *, struct callback_head *, bool);
#define ICE_TWA_RESUME true
#endif

typedef void (*ice_mm_fn)(struct mm_struct *);

static ice_twa_fn  g_task_work_add;
static ice_mm_fn   g_kthread_use_mm;
static ice_mm_fn   g_kthread_unuse_mm;

static inline struct pt_regs *ice_task_pt_regs(struct task_struct *t)
{
    unsigned long end;
    unsigned long d;
    void *stack = task_stack_page(t);

    if (!stack)
        return NULL;

    end = (unsigned long)stack + THREAD_SIZE - 16;

    for (d = 0x100; d <= 0x1C0; d += 8) {
        struct pt_regs *r = (struct pt_regs *)(end - d);
        u64 ps = r->pstate;
        u64 pc = r->pc;
        u64 sp = r->sp;
        u64 lr = r->regs[30];

        if ((ps & 0x1F) != 0)
            continue;
        if (pc < 0x1000 || pc >= (1ULL << 48) || (pc & 3) != 0)
            continue;
        if (sp >= (1ULL << 48) || (sp & 0xF) != 0)
            continue;
        if (lr >= (1ULL << 48) || (lr & 3) != 0)
            continue;

        return r;
    }

    return NULL;
}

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

static void ice_regs_save(REGS_IO *ri, const struct pt_regs *r)
{
    int i;

    ri->pc     = r->pc;
    ri->sp     = r->sp;
    ri->lr     = r->regs[30];
    ri->pstate = r->pstate;
    for (i = 0; i < 8; i++)
        ri->x[i] = r->regs[i];
}

static void ice_regs_load(const REGS_IO *ri, struct pt_regs *r)
{
    int i;

    r->pc       = ri->pc;
    r->sp       = ri->sp;
    r->regs[30] = ri->lr;
    if (ri->pstate)
        r->pstate = ri->pstate;
    for (i = 0; i < 8; i++)
        r->regs[i] = ri->x[i];
}

int ice_get_regs(REGS_IO *ri)
{
    struct task_struct *t;
    struct pt_regs *r;
    int ret = 0;

    if (!ri)
        return -EINVAL;

    t = ice_get_task(ri->pid, ri->tid);
    if (!t)
        return -ESRCH;

    r = ice_task_pt_regs(t);
    if (!r) {
        ret = -EFAULT;
    } else {
        ice_regs_save(ri, r);
    }

    put_task_struct(t);
    return ret;
}

struct ice_regs_req {
    struct callback_head work;
    REGS_IO ri;
};

static ICE_NOCFI void ice_regs_apply(struct callback_head *work)
{
    struct ice_regs_req *req = container_of(work, struct ice_regs_req, work);
    struct pt_regs *r = ice_task_pt_regs(current);

    if (r)
        ice_regs_load(&req->ri, r);

    kfree(req);
    module_put(THIS_MODULE);
}

ICE_NOCFI int ice_set_regs(REGS_IO *ri)
{
    struct task_struct *t;
    struct ice_regs_req *req;
    int ret = 0;

    if (!ri)
        return -EINVAL;
    if (!g_task_work_add)
        return -ENOSYS;

    t = ice_get_task(ri->pid, ri->tid);
    if (!t)
        return -ESRCH;

    if (!try_module_get(THIS_MODULE)) {
        ret = -ENODEV;
        goto out;
    }

    req = kzalloc(sizeof(*req), GFP_KERNEL);
    if (!req) {
        module_put(THIS_MODULE);
        ret = -ENOMEM;
        goto out;
    }

    memcpy(&req->ri, ri, sizeof(req->ri));
    init_task_work(&req->work, ice_regs_apply);

    if (g_task_work_add(t, &req->work, ICE_TWA_RESUME)) {
        kfree(req);
        module_put(THIS_MODULE);
        ret = -EINVAL;
    }

out:
    put_task_struct(t);
    return ret;
}

struct ice_mmap_req {
    struct work_struct work;
    struct completion done;
    struct mm_struct *mm;
    unsigned long len;
    unsigned long prot;
    unsigned long addr;
    int ret;
};

typedef pgprot_t (*ice_vm_prot_fn)(unsigned long);

static ice_vm_prot_fn g_vm_get_page_prot;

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

static ICE_NOCFI void ice_mmap_apply(struct work_struct *work)
{
    struct ice_mmap_req *req = container_of(work, struct ice_mmap_req, work);
    unsigned long prot = req->prot & (PROT_READ | PROT_WRITE);
    unsigned long addr;

    if (g_kthread_use_mm)
        g_kthread_use_mm(req->mm);

    if (!prot)
        prot = PROT_READ;

    addr = vm_mmap(NULL, 0, req->len, prot,
                   MAP_PRIVATE | MAP_ANONYMOUS, 0);

    if (IS_ERR_VALUE(addr)) {
        req->ret = (int)addr;
        req->addr = 0;
    } else {
        if (req->prot & PROT_EXEC)
            ice_vma_enable_exec(req->mm, addr, req->len);
        req->ret = 0;
        req->addr = addr;
    }

    if (g_kthread_unuse_mm)
        g_kthread_unuse_mm(req->mm);

    complete(&req->done);
}

ICE_NOCFI int ice_mmap_remote(MMAP_IO *mi)
{
    struct ice_mmap_req *req;
    struct mm_struct *mm;
    int ret;

    if (!mi || mi->len == 0)
        return -EINVAL;
    if (!g_kthread_use_mm || !g_kthread_unuse_mm)
        return -ENOSYS;
    if (mi->prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC))
        return -EINVAL;
    if (mi->len > (1ULL << 30))
        return -EINVAL;

    mm = ice_get_mm(mi->pid);
    if (!mm)
        return -ESRCH;

    if (!try_module_get(THIS_MODULE)) {
        mmput(mm);
        return -ENODEV;
    }

    req = kzalloc(sizeof(*req), GFP_KERNEL);
    if (!req) {
        module_put(THIS_MODULE);
        mmput(mm);
        return -ENOMEM;
    }

    req->mm   = mm;
    req->len  = (unsigned long)mi->len;
    req->prot = (unsigned long)mi->prot;
    init_completion(&req->done);
    INIT_WORK(&req->work, ice_mmap_apply);

    if (!queue_work_on(WORK_CPU_UNBOUND, system_wq, &req->work)) {
        kfree(req);
        module_put(THIS_MODULE);
        mmput(mm);
        return -EBUSY;
    }

    wait_for_completion(&req->done);

    ret = req->ret;
    if (!ret)
        mi->addr = req->addr;

    kfree(req);
    module_put(THIS_MODULE);
    mmput(mm);
    return ret;
}

int ice_regs_init(void)
{
    g_task_work_add    = (ice_twa_fn)ice_sym_lookup("task_work_add");
    g_kthread_use_mm   = (ice_mm_fn)ice_sym_lookup("kthread_use_mm");
    g_kthread_unuse_mm = (ice_mm_fn)ice_sym_lookup("kthread_unuse_mm");
    g_vm_get_page_prot = (ice_vm_prot_fn)ice_sym_lookup("vm_get_page_prot");

    pr_info("[IceDriver] regs: task_work_add=%s use_mm=%s exec=%s\n",
            g_task_work_add ? "ok" : "missing",
            (g_kthread_use_mm && g_kthread_unuse_mm) ? "ok" : "missing",
            g_vm_get_page_prot ? "ok" : "missing");

    return 0;
}

void ice_regs_exit(void)
{
    g_task_work_add    = NULL;
    g_kthread_use_mm   = NULL;
    g_kthread_unuse_mm = NULL;
    g_vm_get_page_prot = NULL;
}
