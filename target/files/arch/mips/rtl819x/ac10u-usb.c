// SPDX-License-Identifier: GPL-2.0-only
/* RTL8197F on AC10U v1.1. PHY and clock settings from the board's 40 MHz
 * boot trace and the register sequence used by this board. KSEG1 MMIO.
 * The host controllers themselves use the generic EHCI/OHCI drivers.
 */
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/of.h>

#define SYS(r) ((void __iomem *)(0xb8000000UL + (r)))
#define UTMI(r) SYS(0x140200 + (r))
#define PHY_CTL SYS(0x210a4)

static void __init change(void __iomem *reg, u32 clear, u32 set)
{
	writel((readl(reg) & ~clear) | set, reg);
	readl(reg);
}

static void __init strobe(u32 val)
{
	writel(val, PHY_CTL);
	msleep(10);
}

static void __init phy_write(unsigned int port, u8 addr, u8 value)
{
	u32 select = port ? 0x4000 : 0x2000;
	unsigned int i;

	writel(0x00340000 | ((u32)value << (port * 8)), UTMI(0x0c));
	for (i = 0; i < 2; i++) {
		u32 cmd = select | (((addr >> (i * 4)) & 15) << 8);

		strobe(cmd | BIT(12));
		strobe(cmd);
		strobe(cmd | BIT(12));
	}
}

static int __init ac10u_usb_init(void)
{
	static const u8 params[][2] = {
		{0xf4, 0x9b}, {0xe2, 0x33}, {0xe4, 0xc9}, {0xe6, 0xc1},
		{0xf4, 0xbb}, {0xe6, 0x00}, {0xe7, 0x00}, {0xf4, 0x9b},
	};
	unsigned int port, i;
	u32 strap;

	if (!of_machine_is_compatible("tenda,ac10u-v1.1"))
		return 0;

	strap = readl(SYS(8));
	pr_info("AC10U USB: strap=%08x clk=%08x clk2=%08x\n",
		strap, readl(SYS(0x10)), readl(SYS(0x14)));
	change(SYS(0x14), 0, BIT(3));
	msleep(50);
	change(UTMI(0x10), BIT(9) | BIT(25), 0);
	writel(0, SYS(0x180));
	change(SYS(0x180), 0, BIT(17));
	change(SYS(0x180), 0, BIT(18));
	writel(BIT(25), UTMI(8));
	change(SYS(0x160), 0, BIT(0));
	for (port = 0; port < 2; port++) {
		unsigned int shift = port ? 19 : 8;
		unsigned int sel = port * 16;

		change(SYS(0x16c), 0, BIT(shift));
		change(SYS(0x16c), 0, BIT(shift + 1));
		change(SYS(0x16c), BIT(shift + 1), 0);
		change(SYS(0x16c), 0, BIT(shift + 2));
		change(UTMI(0x10), 0, BIT(7 + sel));
		change(UTMI(0x10), BIT(5 + sel), 0);
	}
	change(SYS(0x14), 0, BIT(3));
	msleep(100);
	pr_info("AC10U USB: phy=%08x host=%08x EHCI=%08x OHCI=%08x\n",
		readl(SYS(0x16c)), readl(UTMI(0x10)),
		readl(SYS(0x21000)), readl(SYS(0x20000)));
	if (strap & BIT(24)) {
		for (port = 0; port < 2; port++)
			for (i = 0; i < ARRAY_SIZE(params); i++)
				phy_write(port, params[i][0], params[i][1]);
	} else {
		pr_warn("AC10U USB: unexpected reference clock, retaining default PHY trim\n");
	}
	/* ICTL input 13 (legacy IRQ 8+13), the sole source on IP2 here.
	 * The two host drivers share that CPU interrupt. Leave IP4/IP7 alone. */
	change(SYS(0x300c), 0xf << 20, 2 << 20);
	change(SYS(0x3000), 0, BIT(13));
	pr_info("AC10U USB: GIMR=%08x IRR1=%08x\n",
		readl(SYS(0x3000)), readl(SYS(0x300c)));
	return 0;
}
arch_initcall(ac10u_usb_init);
