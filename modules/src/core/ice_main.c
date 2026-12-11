#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>

#include "ice_compat.h"
#include "ice_ioctl.h"
#include "ice_device.h"
#include "ice_mem.h"
#include "ice_sym.h"
#include "ice_touch.h"
#include "ice_inject.h"

static int __init ice_init(void)
{
    if (ice_sym_init() < 0) {
        pr_info("[IceDriver] symbol init failed\n");
        return -1;
    }

    if (ice_mem_init() < 0) {
        pr_info("[IceDriver] memory init failed\n");
        ice_sym_exit();
        return -1;
    }

    if (ice_touch_init() < 0)
        pr_info("[IceDriver] input init failed, disabled\n");

    if (ice_inject_init() < 0)
        pr_info("[IceDriver] inject disabled\n");

    if (ice_ipc_init() < 0) {
        pr_info("[IceDriver] ipc init failed\n");
        ice_touch_exit();
        ice_mem_exit();
        ice_sym_exit();
        return -1;
    }

    pr_info("[IceDriver] loaded\n");
    return 0;
}

static void __exit ice_exit(void)
{
    ice_ipc_exit();
    ice_inject_exit();
    ice_touch_exit();
    ice_mem_exit();
    ice_sym_exit();

    pr_info("[IceDriver] unloaded\n");
}

module_init(ice_init);
module_exit(ice_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("by.function");
MODULE_DESCRIPTION("IceDriver");
