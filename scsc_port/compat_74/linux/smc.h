#ifndef _COMPAT_SMC_H
#define _COMPAT_SMC_H
#include <linux/arm-smccc.h>
#define SMC_CMD_CONN_IF      (0x82000710UL)
#define EXYNOS_WLBT          (1UL)
#define EXYNOS_SET_CONN_TZPC (0UL)
static inline unsigned long exynos_smc(unsigned long cmd, unsigned long a1, unsigned long a2, unsigned long a3) {
    struct arm_smccc_res res;
    arm_smccc_smc(cmd, a1, a2, a3, 0, 0, 0, 0, &res);
    return res.a0;
}
#endif
