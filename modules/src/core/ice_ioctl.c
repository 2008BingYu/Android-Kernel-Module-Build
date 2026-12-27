#include <linux/module.h>
#include <linux/version.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/sched.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
#include <linux/sched/signal.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/refcount.h>
#endif
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include <linux/cred.h>
#include <linux/pid.h>

#include "ice_compat.h"
#include "ice_ioctl.h"
#include "ice_device.h"
#include "ice_mem.h"
#include "ice_regs.h"
#include "ice_touch.h"

static const char g_secret_key[] = "ICEDRIVER-2026-12-27";

static ICE_FILE_CTX  g_ctx;
static ICE_FILE_CTX *g_touch_owner;

void ice_ioctl_touch_owner_clear(ICE_FILE_CTX *ctx)
{
    if (ctx && g_touch_owner == ctx) {
        g_touch_owner = NULL;
        ctx->touch_owner = false;
    }
}

static bool ice_ready(ICE_FILE_CTX *ctx)
{
    return ctx && ctx->authorized;
}

static inline struct task_struct *ice_try_get_task_struct(struct task_struct *t)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 1, 0)
    return atomic_inc_not_zero(&t->usage) ? t : NULL;
#else
    return refcount_inc_not_zero(&t->usage) ? t : NULL;
#endif
}

static pid_t ice_get_pid_by_name(const char *name)
{
    struct task_struct *t;
    pid_t ret = -ESRCH;
    char *buf;
    size_t name_len, read_len;

    name_len = strlen(name);
    if (name_len == 0 || name_len >= 0xFF)
        return -EINVAL;
    read_len = name_len + 1;

    buf = kzalloc(read_len + 1, GFP_KERNEL);
    if (!buf)
        return -ENOMEM;

    rcu_read_lock();
    for_each_process(t) {
        struct mm_struct *mm;
        unsigned long arg_start, arg_end;
        int len, got;

        if (name_len < TASK_COMM_LEN &&
            strncmp(t->comm, name, TASK_COMM_LEN - 1) != 0)
            continue;

        if (!ice_try_get_task_struct(t))
            continue;
        rcu_read_unlock();

        mm = get_task_mm(t);
        if (mm) {
            arg_start = mm->arg_start;
            arg_end   = mm->arg_end;

            if (arg_start && arg_end > arg_start) {
                len = (int)(arg_end - arg_start);
                if (len > (int)read_len)
                    len = (int)read_len;

                got = access_process_vm(t, arg_start, buf, len, FOLL_FORCE);
                if (got > 0) {
                    buf[got] = '\0';
                    if (strcmp(buf, name) == 0)
                        ret = task_tgid_vnr(t);
                }
            }

            mmput(mm);
        }

        put_task_struct(t);

        if (ret >= 0) {
            kfree(buf);
            return ret;
        }

        rcu_read_lock();
    }
    rcu_read_unlock();

    kfree(buf);
    return ret;
}


static pid_t ice_get_tid_by_name(pid_t pid, const char *name)
{
    struct task_struct *leader, *t;
    pid_t ret = -ESRCH;
    size_t n;

    if (pid <= 0 || !name)
        return -EINVAL;
    n = strlen(name);
    if (n == 0 || n >= TASK_COMM_LEN)
        return -EINVAL;

    rcu_read_lock();
    leader = pid_task(find_vpid(pid), PIDTYPE_TGID);
    if (leader && leader->signal) {
        for_each_thread(leader, t) {
            if (strncmp(t->comm, name, TASK_COMM_LEN - 1) == 0) {
                ret = task_pid_vnr(t);
                break;
            }
        }
    }
    rcu_read_unlock();
    return ret;
}

long ice_local_ioctl(unsigned int cmd, unsigned long arg)
{
    ICE_FILE_CTX *ctx = &g_ctx;
    COPY_MEMORY  cm;
    GET_PID      gp;
    GET_TID      gt;
    MODULE_BASE  mb;
    TOUCH_IO     touch;
    REGS_IO      ri;
    WAIT_IO      wi;
    char         name_buf[256];
    char         user_key[0x100];
    unsigned long user_name;
    int ret;

    if (cmd != OP_INIT_KEY && !ice_ready(ctx))
        return -ENOTTY;

    switch (cmd) {
    case OP_INIT_KEY:
        memset(user_key, 0, sizeof(user_key));

        if (strncpy_from_user(user_key, (void __user *)arg,
                              sizeof(user_key) - 1) < 0)
            return -EFAULT;

        if (strcmp(user_key, g_secret_key) == 0) {
            ctx->authorized = true;
            pr_info("[IceDriver] auth ok\n");
            return 0;
        }

        pr_info("[IceDriver] auth failed\n");
        return -ENOTTY;

    case OP_GET_PID:
        memset(name_buf, 0, sizeof(name_buf));

        if (copy_from_user(&gp, (void __user *)arg, sizeof(gp)))
            return -EFAULT;

        user_name = (unsigned long)gp.name;
        if (!user_name)
            return -EINVAL;

        if (strncpy_from_user(name_buf, (void __user *)user_name,
                              sizeof(name_buf) - 1) < 0)
            return -EFAULT;

        ret = ice_get_pid_by_name(name_buf);
        if (ret < 0)
            return ret;

        if (copy_to_user(&((GET_PID __user *)arg)->pid,
                         &ret, sizeof(ret)))
            return -EFAULT;

        return 0;

    case OP_GET_TID:
        memset(name_buf, 0, sizeof(name_buf));

        if (copy_from_user(&gt, (void __user *)arg, sizeof(gt)))
            return -EFAULT;

        if (gt.pid <= 0)
            return -EINVAL;

        user_name = (unsigned long)gt.name;
        if (!user_name)
            return -EINVAL;

        if (strncpy_from_user(name_buf, (void __user *)user_name,
                              sizeof(name_buf) - 1) < 0)
            return -EFAULT;

        ret = ice_get_tid_by_name(gt.pid, name_buf);
        if (ret < 0)
            return ret;

        if (copy_to_user(&((GET_TID __user *)arg)->tid,
                         &ret, sizeof(ret)))
            return -EFAULT;

        return 0;

    case OP_MODULE_BASE:
        memset(name_buf, 0, sizeof(name_buf));

        if (copy_from_user(&mb, (void __user *)arg, sizeof(mb)))
            return -EFAULT;

        user_name = (unsigned long)mb.name;
        if (!user_name)
            return -EINVAL;

        if (strncpy_from_user(name_buf, (void __user *)user_name,
                              sizeof(name_buf) - 1) < 0)
            return -EFAULT;

        mb.name = name_buf;

        ret = ice_module_base(&mb);
        if (ret < 0)
            return ret;

        if (copy_to_user(&((MODULE_BASE __user *)arg)->base,
                         &mb.base, sizeof(mb.base)))
            return -EFAULT;

        return 0;

    case OP_READ_MEM:
        if (copy_from_user(&cm, (void __user *)arg, sizeof(cm)))
            return -EFAULT;
        return ice_read_mem(&cm);

    case OP_WRITE_MEM:
        if (copy_from_user(&cm, (void __user *)arg, sizeof(cm)))
            return -EFAULT;
        return ice_write_mem(&cm);

    case OP_GET_REGS:
        if (copy_from_user(&ri, (void __user *)arg, sizeof(ri)))
            return -EFAULT;
        ret = ice_get_regs(&ri);
        if (ret)
            return ret;
        if (copy_to_user((void __user *)arg, &ri, sizeof(ri)))
            return -EFAULT;
        return 0;

    case OP_SET_REGS:
        if (copy_from_user(&ri, (void __user *)arg, sizeof(ri)))
            return -EFAULT;
        ret = ice_set_regs(&ri);
        if (ret)
            return ret;
        if (copy_to_user((void __user *)arg, &ri, sizeof(ri)))
            return -EFAULT;
        return 0;

    case OP_WAIT:
        if (copy_from_user(&wi, (void __user *)arg, sizeof(wi)))
            return -EFAULT;
        ret = ice_wait_remote(&wi);
        if (ret)
            return ret;
        if (copy_to_user((void __user *)arg, &wi, sizeof(wi)))
            return -EFAULT;
        return 0;

    case OP_TOUCH:
        if (copy_from_user(&touch, (void __user *)arg, sizeof(touch)))
            return -EFAULT;

        if (!g_touch_owner) {
            g_touch_owner = ctx;
            ctx->touch_owner = true;
        }
        if (g_touch_owner != ctx)
            return -EBUSY;

        if (touch.mode == TOUCH_MODE_GEOM) {
            ret = ice_touch_geom(&touch);
            if (ret == 0 &&
                copy_to_user(&((TOUCH_IO __user *)arg)->x_max,
                             &touch.x_max, sizeof(int) * 2))
                return -EFAULT;
            return ret;
        }

        if (touch.mode == TOUCH_MODE_EVENT)
            return ice_touch_event(&touch);

        return -EINVAL;

    default:
        return -ENOTTY;
    }
}
