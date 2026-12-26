#ifndef ICE_REGS_H
#define ICE_REGS_H

#include "ice_ioctl.h"

int  ice_regs_init(void);
void ice_regs_exit(void);

int ice_get_regs(REGS_IO *ri);
int ice_set_regs(REGS_IO *ri);
int ice_wait_remote(WAIT_IO *wi);

#endif
