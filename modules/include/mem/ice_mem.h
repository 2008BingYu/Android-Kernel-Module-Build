#ifndef ICE_MEM_H
#define ICE_MEM_H

#include "ice_ioctl.h"

int  ice_mem_init(void);
void ice_mem_exit(void);

int ice_read_mem(COPY_MEMORY *cm);
int ice_write_mem(COPY_MEMORY *cm);
int ice_module_base(MODULE_BASE *mb);

int ice_write_kernel_ro(void *addr, const void *buf, size_t size);

struct mm_struct;
int ice_write_remote(struct mm_struct *mm, unsigned long addr,
                     const void *buf, size_t size);
#endif
