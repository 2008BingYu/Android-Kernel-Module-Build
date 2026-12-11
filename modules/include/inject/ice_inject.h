#ifndef ICE_INJECT_H
#define ICE_INJECT_H

#include "ice_ioctl.h"

int  ice_inject_init(void);
void ice_inject_exit(void);
long ice_inject_so(INJECT_SO *is);

#endif
