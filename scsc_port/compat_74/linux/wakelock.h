#ifndef _COMPAT_WAKELOCK_H
#define _COMPAT_WAKELOCK_H
#include <linux/device.h>
struct wake_lock { int dummy; };
#define WAKE_LOCK_SUSPEND 0
static inline void wake_lock_init(struct wake_lock *l, int t, const char *n) {}
static inline void wake_lock_destroy(struct wake_lock *l) {}
static inline void wake_lock(struct wake_lock *l) {}
static inline void wake_lock_timeout(struct wake_lock *l, long t) {}
static inline void wake_unlock(struct wake_lock *l) {}
static inline int wake_lock_active(struct wake_lock *l) { return 0; }
#endif
