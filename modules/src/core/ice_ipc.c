#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kallsyms.h>
#include <linux/kprobes.h>
#include <linux/cred.h>
#include <linux/string.h>
#include <linux/in.h>
#include <net/sock.h>
#include <net/protocol.h>

#include "ice_compat.h"
#include "ice_device.h"
#include "ice_ioctl.h"
#include "ice_sym.h"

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
#else
#define ice_sym(name) ((unsigned long)kallsyms_lookup_name(name))
#endif

unsigned long ice_sym_lookup(const char *name)
{
    return ice_sym(name);
}

static struct inet_protosw *g_ipw;
static const struct proto_ops *g_orig_ops;
static struct proto_ops *g_new_ops;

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
    else
        ret = -ENOIOCTLCMD;

    module_put(THIS_MODULE);
    return ret;
}

static int ice_hook_udp(void)
{
    struct list_head *head;
    struct inet_protosw *ipw;
    const struct proto_ops *ops;

    head = (void *)ice_sym("inetsw");
    ops  = (void *)ice_sym("inet_dgram_ops");
    if (!head || !ops)
        return -1;

    head = &head[SOCK_DGRAM];

    list_for_each_entry(ipw, head, list) {
        if (ipw->protocol != IPPROTO_UDP)
            continue;

        g_new_ops = kmemdup(ops, sizeof(*g_new_ops), GFP_KERNEL);
        if (!g_new_ops)
            return -1;

        g_new_ops->ioctl        = ice_chain_ioctl;
        g_new_ops->compat_ioctl = ice_chain_ioctl;

        g_orig_ops = ipw->ops;
        g_ipw      = ipw;
        ipw->ops   = g_new_ops;

        pr_info("[IceDriver] channel ready\n");
        return 0;
    }

    return -1;
}

int ice_ipc_init(void)
{
    if (ice_hook_udp() < 0) {
        pr_info("[IceDriver] channel hook failed\n");
        return -1;
    }
    return 0;
}

void ice_ipc_exit(void)
{
    if (!g_ipw)
        return;

    if (g_new_ops) {
        g_new_ops->ioctl        = g_orig_ops->ioctl;
        g_new_ops->compat_ioctl = g_orig_ops->compat_ioctl;
    }

    g_ipw->ops = g_orig_ops;
    g_ipw = NULL;
    pr_info("[IceDriver] channel restored\n");
}
