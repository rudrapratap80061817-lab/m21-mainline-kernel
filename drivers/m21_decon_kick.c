// SPDX-License-Identifier: GPL-2.0
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kthread.h>
#include <linux/of.h>
#include <linux/printk.h>

#define DECON_F_BASE		0x148b0000
#define DECON_GLOBAL_CONTROL	0x0000
#define DECON_SHADOW_UPD_REQ	0x0060
#define DECON_HW_SW_TRIG_CTRL	0x0070

static void __iomem *decon_base;

static int m21_decon_kick_thread(void *data)
{
	while (!kthread_should_stop()) {
		u32 r = readl(decon_base + DECON_SHADOW_UPD_REQ);
		writel(r | BIT(31), decon_base + DECON_SHADOW_UPD_REQ);

		u32 t = readl(decon_base + DECON_HW_SW_TRIG_CTRL);
		t &= ~(BIT(0) | BIT(4));
		t |= BIT(8);
		writel(t, decon_base + DECON_HW_SW_TRIG_CTRL);

		usleep_range(16000, 16666);
	}
	return 0;
}

static int __init m21_decon_kick_init(void)
{
	u32 gctl, trig;
	struct task_struct *t;

	if (!of_machine_is_compatible("samsung,m21"))
		return 0;

	{
		void __iomem *w0 = ioremap(0x10050000, 0x100);
		void __iomem *w1 = ioremap(0x10060000, 0x100);
		u32 c0 = w0 ? readl(w0) : 0xffffffff;
		u32 c1 = w1 ? readl(w1) : 0xffffffff;
		if (w0) { writel(0, w0); iounmap(w0); }
		if (w1) { writel(0, w1); iounmap(w1); }
		pr_info("m21_wdt: disarmed cl0@10050000=0x%08x cl1@10060000=0x%08x\n", c0, c1);
	}

	decon_base = ioremap(DECON_F_BASE, 0x100);
	if (!decon_base)
		return -ENOMEM;

	gctl = readl(decon_base + DECON_GLOBAL_CONTROL);
	trig = readl(decon_base + DECON_HW_SW_TRIG_CTRL);
	pr_info("m21_decon_kick: GLOBAL_CONTROL=0x%08x TRIG=0x%08x\n", gctl, trig);

	if (!(gctl & (BIT(0) | BIT(1)))) {
		pr_warn("m21_decon_kick: DECON not enabled by bootloader, skipping\n");
		return 0;
	}

	t = kthread_run(m21_decon_kick_thread, NULL, "m21_decon_kick");
	if (IS_ERR(t))
		return PTR_ERR(t);

	pr_info("m21_decon_kick: 60Hz AMOLED SW_TRIG refresh started\n");
	return 0;
}
late_initcall(m21_decon_kick_init);
