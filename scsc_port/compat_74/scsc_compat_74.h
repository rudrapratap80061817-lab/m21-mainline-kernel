#ifndef _SCSC_COMPAT_74_H
#define _SCSC_COMPAT_74_H
#include <linux/version.h>
#include <linux/string.h>
#include <linux/time64.h>
#include <linux/ktime.h>
#include <linux/proc_fs.h>
#include <linux/bitmap.h>
#ifndef PDE_DATA
#define PDE_DATA(inode) pde_data(inode)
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
#endif
