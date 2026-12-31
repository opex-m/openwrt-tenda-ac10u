// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hardware watchdog of the RTL8197F.
 *
 * The counter runs from a 200 MHz clock through the divider in CDBR and
 * resets the chip after 2^24 ticks. The boot monitor leaves a divider of 14,
 * which is only 1.2 s, so a larger one is programmed here. Nothing else in
 * this kernel uses that divider: the system timer is the CP0 counter.
 */
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/watchdog.h>

#define CDBR			0x00
#define   CDBR_DIV_SHIFT	16
#define WDTCNR			0x04
#define   WDT_STOP		0xa5000000
#define   WDT_CLEAR		BIT(23)
#define   WDT_2_24_TICKS	(BIT(21) | BIT(18))

#define WDT_CLOCK_KHZ		200000
#define WDT_DIV			190
#define WDT_HW_MS		(BIT(24) / (WDT_CLOCK_KHZ / WDT_DIV))

struct ac10u_wdt {
	struct watchdog_device wdd;
	void __iomem *base;
};

static int ac10u_wdt_start(struct watchdog_device *wdd)
{
	struct ac10u_wdt *w = watchdog_get_drvdata(wdd);

	writel(WDT_STOP, w->base + WDTCNR);
	writel(WDT_DIV << CDBR_DIV_SHIFT, w->base + CDBR);
	writel(WDT_2_24_TICKS | WDT_CLEAR, w->base + WDTCNR);
	return 0;
}

static int ac10u_wdt_stop(struct watchdog_device *wdd)
{
	struct ac10u_wdt *w = watchdog_get_drvdata(wdd);

	writel(WDT_STOP, w->base + WDTCNR);
	return 0;
}

static int ac10u_wdt_ping(struct watchdog_device *wdd)
{
	struct ac10u_wdt *w = watchdog_get_drvdata(wdd);

	writel(WDT_2_24_TICKS | WDT_CLEAR, w->base + WDTCNR);
	return 0;
}

static const struct watchdog_info ac10u_wdt_info = {
	.options = WDIOF_KEEPALIVEPING | WDIOF_SETTIMEOUT | WDIOF_MAGICCLOSE,
	.identity = "RTL8197F watchdog",
};

static const struct watchdog_ops ac10u_wdt_ops = {
	.owner = THIS_MODULE,
	.start = ac10u_wdt_start,
	.stop = ac10u_wdt_stop,
	.ping = ac10u_wdt_ping,
};

static int ac10u_wdt_probe(struct platform_device *pdev)
{
	struct ac10u_wdt *w;
	int ret;

	w = devm_kzalloc(&pdev->dev, sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;
	w->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(w->base))
		return PTR_ERR(w->base);

	w->wdd.info = &ac10u_wdt_info;
	w->wdd.ops = &ac10u_wdt_ops;
	w->wdd.parent = &pdev->dev;
	w->wdd.timeout = 30;
	w->wdd.min_timeout = 1;
	/* The core feeds the chip in between when user space asks for more. */
	w->wdd.max_hw_heartbeat_ms = WDT_HW_MS;
	watchdog_set_drvdata(&w->wdd, w);
	ret = devm_watchdog_register_device(&pdev->dev, &w->wdd);
	if (!ret)
		dev_info(&pdev->dev, "hardware limit %u ms\n", (u32)WDT_HW_MS);
	return ret;
}

static const struct of_device_id ac10u_wdt_match[] = {
	{ .compatible = "realtek,rtl8197f-wdt" },
	{ }
};

static struct platform_driver ac10u_wdt_driver = {
	.probe = ac10u_wdt_probe,
	.driver = {
		.name = "rtl8197f-wdt",
		.of_match_table = ac10u_wdt_match,
	},
};
builtin_platform_driver(ac10u_wdt_driver);
