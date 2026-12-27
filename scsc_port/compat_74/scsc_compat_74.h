#ifndef _SCSC_COMPAT_74_H
#define _SCSC_COMPAT_74_H
#include <linux/version.h>
#include <linux/string.h>
#include <linux/io.h>
#include <linux/vmalloc.h>
#include <linux/umh.h>
#include <linux/time64.h>
#include <linux/ktime.h>
#include <linux/proc_fs.h>
#include <linux/bitmap.h>
#include <linux/timer.h>
#include <linux/if_arp.h>
#ifndef ktime_to_timespec
#define timespec timespec64
#define ktime_to_timespec ktime_to_timespec64
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif

#include <linux/arm-smccc.h>

#ifndef SMC_CMD_CONN_IF
#define SMC_CMD_CONN_IF      (0x82000710UL)
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
#ifndef EXYNOS_SET_CONN_TZPC
#define EXYNOS_SET_CONN_TZPC (0UL)
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
static inline unsigned long exynos_smc(unsigned long cmd, unsigned long a1, unsigned long a2, unsigned long a3) {
    struct arm_smccc_res res;
    arm_smccc_smc(cmd, a1, a2, a3, 0, 0, 0, 0, &res);
    return res.a0;
}

#ifndef from_timer
#define from_timer(var, callback_timer, timer_fieldname) \
    timer_container_of(var, callback_timer, timer_fieldname)
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
#ifndef del_timer_sync
#define del_timer_sync(t) timer_delete_sync(t)
#define del_timer(t) timer_delete(t)
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
#ifndef SLSI_IS_VIF_INDEX_MHS_DUALSTA
#define SLSI_IS_VIF_INDEX_MHS_DUALSTA(...) (0)
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
#ifndef CONFIG_SCSC_CORE_FW_LOCATION
#define CONFIG_SCSC_CORE_FW_LOCATION "/lib/firmware"
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
#ifndef CONFIG_SCSC_CORE_TOOL_LOCATION
#define CONFIG_SCSC_CORE_TOOL_LOCATION "/lib/firmware"
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
#ifndef strlcpy
#define strlcpy strscpy
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
#ifndef ioremap_nocache
#define ioremap_nocache ioremap
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
#ifndef devm_ioremap_nocache
#define devm_ioremap_nocache devm_ioremap
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
#ifndef PDE_DATA
#define PDE_DATA(inode) pde_data(inode)
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
#ifndef netif_rx_ni
#define netif_rx_ni netif_rx
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
#ifndef _SCSC_TIMEVAL_DEFINED
#define _SCSC_TIMEVAL_DEFINED
struct scsc_timeval { long tv_sec; long tv_usec; };
#define timeval scsc_timeval
static inline struct scsc_timeval ns_to_timeval(const s64 nsec) {
    struct timespec64 ts = ns_to_timespec64(nsec);
    struct scsc_timeval tv = { .tv_sec = (long)ts.tv_sec, .tv_usec = (long)(ts.tv_nsec / 1000) };
    return tv;
}
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
static inline char *scsc_compat_strncpy(char *dest, const char *src, size_t count) {
    size_t i = 0;
    for (; i < count && src[i]; i++) dest[i] = src[i];
    for (; i < count; i++) dest[i] = '\0';
    return dest;
}
#undef strncpy
#define strncpy scsc_compat_strncpy
static inline void scsc_bitmap_copy_le(void *dst, const unsigned long *src, unsigned int nbits) {
    memcpy(dst, src, BITS_TO_LONGS(nbits) * sizeof(unsigned long));
}
#define bitmap_copy_le scsc_bitmap_copy_le
#include <linux/hardirq.h>
#ifndef in_irq
#define in_irq() in_hardirq()
#endif
#endif
