#ifndef _COMPAT_EXYNOS_SOC_H
#define _COMPAT_EXYNOS_SOC_H
struct exynos_soc_info_t {
    unsigned int product_id;
    unsigned int main_rev;
    unsigned int sub_rev;
    unsigned int revision;
    unsigned long unique_id;
};
static struct exynos_soc_info_t exynos_soc_info __maybe_unused = {
    .product_id = 0xE9610000, .revision = 0x10, .unique_id = 0x001122334455ULL
};
#endif
