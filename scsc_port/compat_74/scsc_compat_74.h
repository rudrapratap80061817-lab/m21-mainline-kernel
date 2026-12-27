#ifndef _SCSC_COMPAT_74_H
#define _SCSC_COMPAT_74_H
#include <linux/string.h>
#include <linux/io.h>
#include <linux/version.h>
#ifndef strlcpy
#define strlcpy strscpy
#endif
#ifndef ioremap_nocache
#define ioremap_nocache ioremap
#endif
struct exynos_soc_info_compat { unsigned int product_id; unsigned int revision; };
static const struct exynos_soc_info_compat exynos_soc_info = { 0xE9611000, 0 };
#endif
