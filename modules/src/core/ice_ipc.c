#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kallsyms.h>
#include <linux/kprobes.h>
#include <linux/cred.h>
#include <linux/string.h>
#include <linux/in.h>
#include <linux/net.h>
#include <net/sock.h>
#include <net/protocol.h>

#include "ice_compat.h"
#include "ice_device.h"
#include "ice_ioctl.h"
#include "ice_sym.h"
#include "ice_mem.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 7, 0)
static unsigned long (*g_kln)(const char *);
static struct kprobe g_kp = { .symbol_name = "kallsyms_lookup_name" };

static ICE_NOCFI unsigned long ice_sym(const char *name)
{
    if (!g_kln) {
        if (register_kprobe(&g_kp))
            return 0;
        g_kln = (unsigned long (*)(const char *))g_kp.addr;
        unregister_kprobe(&g_kp);
    }
    return g_kln ? g_kln(name) : 0;
}

unsigned long ice_sym_lookup(const char *name)
{
    return ice_sym(name);
}
#else
#define ice_sym(name) ((unsigned long)kallsyms_lookup_name(name))

unsigned long ice_sym_lookup(const char *name)
{
    return ice_sym(name);
}
#endif

static struct inet_protosw *g_ipw;
static const struct proto_ops *g_orig_ops;
static struct proto_ops *g_new_ops;

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 7, 0)
extern const struct proto_ops inet_dgram_ops;

static const struct proto_ops *g_ro_ops;
static int (*g_ro_ioctl)(struct socket *, unsigned int, unsigned long);
#ifdef CONFIG_COMPAT
static int (*g_ro_compat_ioctl)(struct socket *, unsigned int, unsigned long);
#endif
#endif

static int ice_chain_ioctl(struct socket *sock, unsigned int cmd, unsigned long arg)
{
    int ret;

    if (!try_module_get(THIS_MODULE))
        return -ENOIOCTLCMD;

    if (ice_is_our_cmd(cmd) &&
        uid_eq(current_uid(), GLOBAL_ROOT_UID))
        ret = (int)ice_local_ioctl(cmd, arg);
    else if (g_orig_ops && g_orig_ops->ioctl)
        ret = g_orig_ops->ioctl(sock, cmd, arg);
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 7, 0)
    else if (g_ro_ops)
        ret = g_ro_ioctl ? g_ro_ioctl(sock, cmd, arg) : -ENOIOCTLCMD;
#endif
    else
        ret = -ENOIOCTLCMD;

    module_put(THIS_MODULE);
    return ret;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 7, 0)
static int ice_hook_udp_ro(void)
{
    const struct proto_ops *ops = &inet_dgram_ops;
    int (*new_ioctl)(struct socket *, unsigned int, unsigned long) = ice_chain_ioctl;
    int ret;

    if (ops->ioctl == ice_chain_ioctl)
        return 0;

    g_ro_ioctl = ops->ioctl;
#ifdef CONFIG_COMPAT
    g_ro_compat_ioctl = ops->compat_ioctl;
#endif
    g_ro_ops = ops;

    smp_mb();

    ret = ice_write_kernel_ro((void *)&ops->ioctl, &new_ioctl, sizeof(new_ioctl));
    if (ret) {
        g_ro_ops = NULL;
        return ret;
    }

#ifdef CONFIG_COMPAT
    ret = ice_write_kernel_ro((void *)&ops->compat_ioctl,
                              &new_ioctl, sizeof(new_ioctl));
    if (ret) {
        ice_write_kernel_ro((void *)&ops->ioctl, &g_ro_ioctl, sizeof(g_ro_ioctl));
        g_ro_ops = NULL;
        return ret;
    }
#endif

    pr_info("[IceDriver] channel ready (direct)\n");
    return 0;
}
#endif

static int ice_hook_udp(void)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 7, 0)
    return ice_hook_udp_ro();
#else
    struct list_head *head;
    struct inet_protosw *ipw;
    const struct proto_ops *ops;

    head = (void *)ice_sym("inetsw");
    ops  = (void *)ice_sym("inet_dgram_ops");
    if (!head || !ops)
        return -ENOENT;

    head = &head[SOCK_DGRAM];

    list_for_each_entry(ipw, head, list) {
        if (ipw->protocol != IPPROTO_UDP)
            continue;

        g_new_ops = kmemdup(ops, sizeof(*g_new_ops), GFP_KERNEL);
        if (!g_new_ops)
            return -ENOMEM;

        g_new_ops->ioctl = ice_chain_ioctl;
#ifdef CONFIG_COMPAT
        g_new_ops->compat_ioctl = ice_chain_ioctl;
#endif

        g_orig_ops = ipw->ops;
        g_ipw      = ipw;
        ipw->ops   = g_new_ops;

        pr_info("[IceDriver] channel ready\n");
        return 0;
    }

    return -ENOENT;
#endif
}

int ice_ipc_init(void)
{
    int ret = ice_hook_udp();

    if (ret < 0)
        pr_info("[IceDriver] channel hook failed %d\n", ret);

    return ret;
}

void ice_ipc_exit(void)
{
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 7, 0)
    if (g_ro_ops) {
        ice_write_kernel_ro((void *)&g_ro_ops->ioctl,
                            &g_ro_ioctl, sizeof(g_ro_ioctl));
#ifdef CONFIG_COMPAT
        ice_write_kernel_ro((void *)&g_ro_ops->compat_ioctl,
                            &g_ro_compat_ioctl, sizeof(g_ro_compat_ioctl));
#endif
        g_ro_ops = NULL;
        pr_info("[IceDriver] channel restored (direct)\n");
    }
#endif

    if (!g_ipw)
        return;

    if (g_new_ops) {
        g_new_ops->ioctl = g_orig_ops->ioctl;
#ifdef CONFIG_COMPAT
        g_new_ops->compat_ioctl = g_orig_ops->compat_ioctl;
#endif
    }

    g_ipw->ops = g_orig_ops;
    g_ipw = NULL;
    pr_info("[IceDriver] channel restored\n");
}
