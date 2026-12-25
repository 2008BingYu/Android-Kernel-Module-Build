#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>

#include "ice_compat.h"
#include "ice_ioctl.h"
#include "ice_device.h"
#include "ice_mem.h"
#include "ice_regs.h"
#include "ice_sym.h"
#include "ice_touch.h"

static int __init ice_init(void)
{
    int ret;

    ret = ice_sym_init();
    if (ret < 0) {
        pr_info("[IceDriver] symbol init failed %d\n", ret);
        return ret;
    }

    ret = ice_mem_init();
    if (ret < 0) {
        pr_info("[IceDriver] memory init failed %d\n", ret);
        ice_sym_exit();
        return ret;
    }

    ret = ice_touch_init();
    if (ret < 0)
        pr_info("[IceDriver] input init failed %d, disabled\n", ret);

    ice_regs_init();

    ret = ice_ipc_init();
    if (ret < 0) {
        pr_info("[IceDriver] ipc init failed %d\n", ret);
        ice_touch_exit();
        ice_mem_exit();
        ice_sym_exit();
        return ret;
    }

    pr_info("[IceDriver] loaded\n");
    return 0;
}

static void __exit ice_exit(void)
{
    ice_ipc_exit();
    ice_regs_exit();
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
