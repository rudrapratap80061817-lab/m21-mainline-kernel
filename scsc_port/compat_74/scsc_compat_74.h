#ifndef _SCSC_COMPAT_74_H
#define _SCSC_COMPAT_74_H
#include <linux/string.h>
#include <linux/io.h>
#include <linux/version.h>
#include <linux/proc_fs.h>
#include <linux/bitmap.h>
#include <linux/math64.h>
#ifndef strlcpy
#define strlcpy strscpy
#endif
#ifndef strncpy
#define strncpy(d, s, n) ({ char *_d = (d); size_t _n = (n); strscpy(_d, (s), _n); _d; })
#endif
#ifndef ioremap_nocache
#define ioremap_nocache ioremap
#endif
#ifndef PDE_DATA
#define PDE_DATA pde_data
#endif
#ifndef CONFIG_SCSC_CORE_FW_LOCATION
#define CONFIG_SCSC_CORE_FW_LOCATION "/lib/firmware"
#endif
#ifndef CONFIG_SCSC_CORE_TOOL_LOCATION
#define CONFIG_SCSC_CORE_TOOL_LOCATION "/lib/firmware"
#endif
typedef int mm_segment_t;
#define KERNEL_DS 0
static inline mm_segment_t get_fs(void) { return 0; }
static inline void set_fs(mm_segment_t fs) {}
struct timeval { long tv_sec; long tv_usec; };
static inline struct timeval ns_to_timeval(const s64 nsec) {
    struct timeval tv; s32 rem;
    tv.tv_sec = div_s64_rem(nsec, 1000000000L, &rem);
    tv.tv_usec = rem / 1000;
    return tv;
}
static inline void bitmap_copy_le(void *dst, const unsigned long *src, unsigned int nbits) {
    bitmap_copy((unsigned long *)dst, src, nbits);
}
struct exynos_soc_info_compat { unsigned int product_id; unsigned int revision; };
static const struct exynos_soc_info_compat exynos_soc_info = { 0xE9611000, 0 };
#endif
