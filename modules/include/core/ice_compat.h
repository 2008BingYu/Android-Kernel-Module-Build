#ifndef ICE_COMPAT_H
#define ICE_COMPAT_H

#include <linux/version.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#if defined(__clang__)
#if __has_attribute(no_sanitize) && __clang_major__ >= 10
#define ICE_NOCFI __attribute__((no_sanitize("cfi"))) noinline
#else
#define ICE_NOCFI noinline
#endif
#else
#define ICE_NOCFI noinline
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
    #define ICE_HAS_P4D 1
#else
    #define ICE_HAS_P4D 0
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 19, 0)
    #define PIDTYPE_TGID PIDTYPE_PID
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 11, 0)
    #define kmap_local_page(p) kmap_atomic(p)
    #define kunmap_local(a)    kunmap_atomic(a)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 0, 0)
    #define ICE_PMD_LEAF(pmd)  pmd_leaf(pmd)
    #define ICE_PUD_LEAF(pud)  pud_leaf(pud)
#else
    #define ICE_PMD_LEAF(pmd)  pmd_sect(pmd)
    #define ICE_PUD_LEAF(pud)  pud_sect(pud)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
    #define ICE_IS_LM_ADDR(addr) __is_lm_address((unsigned long)(addr))
#else
    #define ICE_IS_LM_ADDR(addr) _virt_addr_is_linear((unsigned long)(addr))
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 8, 0)
    #define mmap_read_lock(mm)    down_read(&(mm)->mmap_sem)
    #define mmap_read_unlock(mm)  up_read(&(mm)->mmap_sem)
    #define mmap_write_lock(mm)   down_write(&(mm)->mmap_sem)
    #define mmap_write_unlock(mm) up_write(&(mm)->mmap_sem)
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 17, 0) && !defined(__TLBI_VADDR)
    #define __TLBI_VADDR(addr, asid)                                      \
        ({                                                                \
            unsigned long __ta = (unsigned long)(addr) >> 12;             \
            __ta &= GENMASK_ULL(43, 0);                                   \
            __ta |= (unsigned long)(asid) << 48;                          \
            __ta;                                                         \
        })
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 12, 0)
static inline void *ice_kvmalloc(size_t size, gfp_t flags)
{
    if (size <= PAGE_SIZE)
        return kmalloc(size, flags);
    return __vmalloc(size, flags, PAGE_KERNEL);
}

static inline void ice_kvfree(const void *addr)
{
    if (!addr)
        return;
    if (is_vmalloc_addr(addr))
        vfree(addr);
    else
        kfree(addr);
}
#else
    #define ice_kvmalloc(size, flags)  kvmalloc((size), (flags))
    #define ice_kvfree(addr)           kvfree(addr)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
    #include <linux/maple_tree.h>
    #define ICE_FOR_EACH_VMA(vma, mm) \
        { \
            VMA_ITERATOR(vmi, mm, 0); \
            for_each_vma(vmi, vma) {
    #define ICE_FOR_EACH_VMA_END() \
            } \
        }
#else
    #define ICE_FOR_EACH_VMA(vma, mm) \
        for (vma = mm->mmap; vma; vma = vma->vm_next) {
    #define ICE_FOR_EACH_VMA_END() \
        }
#endif
#endif
