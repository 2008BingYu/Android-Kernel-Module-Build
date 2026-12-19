#ifndef ICE_COMPAT_H
#define ICE_COMPAT_H

#include <linux/version.h>
#include <linux/mm.h>

#if defined(__clang__)
#define ICE_NOCFI __attribute__((no_sanitize("cfi"), noinline))
#else
#define ICE_NOCFI __attribute__((noinline))
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
    #define ICE_HAS_P4D 1
#else
    #define ICE_HAS_P4D 0
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
    #define ICE_PAGE_KADDR(p)  kmap_local_page(p)
    #define ICE_PAGE_KUNMAP(a) kunmap_local(a)
#else
    #define ICE_PAGE_KADDR(p)  page_address(p)
    #define ICE_PAGE_KUNMAP(a) do { } while (0)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 0, 0)
    #define ICE_PMD_LEAF(pmd)  pmd_leaf(pmd)
    #define ICE_PUD_LEAF(pud)  pud_leaf(pud)
#else
    #define ICE_PMD_LEAF(pmd)  pmd_sect(pmd)
    #define ICE_PUD_LEAF(pud)  pud_sect(pud)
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
