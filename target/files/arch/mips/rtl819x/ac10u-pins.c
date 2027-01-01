// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tenda AC10U: switch the pins of the front LEDs and of the Wi-Fi button to GPIO.
 * Values as in rtl819x_gpio_mux() of the stock kernel. The boot code already does
 * this for the reset button (54) and the switch reset (58, never touch it).
 */
#include <linux/bits.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/sizes.h>

#define AC10U_SYSC	0x18000000
#define AC10U_CNR_EFGH	0x351c	/* bit clear: GPIO, pins 32-63 */

static const struct {
	u8 pin;
	u16 reg;
	u32 mask;
	u32 val;
} ac10u_pins[] __initconst = {
	{ 57, 0x834, 0x000f0000, 0x00020000 },	/* SYS LED */
	{ 33, 0x844, 0xf0000000, 0x10000000 },	/* Wi-Fi LED, "WPS" in the stock kernel */
	{ 56, 0x834, 0x00f00000, 0x00300000 },	/* Wi-Fi button */
};

static int __init ac10u_pins_init(void)
{
	void __iomem *sysc;
	int i;

	if (!of_machine_is_compatible("tenda,ac10u-v1.1"))
		return 0;
	sysc = ioremap(AC10U_SYSC, SZ_16K);
	if (!sysc)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(ac10u_pins); i++) {
		u32 v = readl(sysc + ac10u_pins[i].reg);

		writel((v & ~ac10u_pins[i].mask) | ac10u_pins[i].val,
		       sysc + ac10u_pins[i].reg);
		v = readl(sysc + AC10U_CNR_EFGH);
		writel(v & ~BIT(ac10u_pins[i].pin - 32), sysc + AC10U_CNR_EFGH);
	}
	iounmap(sysc);
	pr_info("AC10U: LED and Wi-Fi button pins set to GPIO\n");
	return 0;
}
arch_initcall(ac10u_pins_init);
