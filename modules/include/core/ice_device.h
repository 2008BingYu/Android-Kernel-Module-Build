#ifndef ICE_DEVICE_H
#define ICE_DEVICE_H

#include "ice_ioctl.h"

long ice_local_ioctl(unsigned int cmd, unsigned long arg);
void ice_ioctl_touch_owner_clear(ICE_FILE_CTX *ctx);

int  ice_ipc_init(void);
void ice_ipc_exit(void);

#endif
