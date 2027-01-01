// SPDX-License-Identifier: GPL-2.0-only
/*
 * LED trigger "wifi-on": lit while at least one Wi-Fi network is running, on
 * either radio. The mac80211 radio triggers do not cover the 2.4 GHz driver.
 * It is the default of the front WIFI LED, LuCI can select another trigger.
 */
#include <linux/init.h>
#include <linux/leds.h>
#include <linux/netdevice.h>
#include <linux/of.h>

static struct led_trigger *ac10u_wifi_on;

static int ac10u_wifi_led_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct net_device *changed = netdev_notifier_info_to_dev(ptr), *dev;
	bool on = false;

	switch (event) {
	case NETDEV_UP:
	case NETDEV_DOWN:
	case NETDEV_CHANGE:
	case NETDEV_UNREGISTER:
		break;
	default:
		return NOTIFY_DONE;
	}
	/* cfg80211 gives this device type to every wireless interface. */
	if (!changed->dev.type || !changed->dev.type->name || strcmp(changed->dev.type->name, "wlan"))
		return NOTIFY_DONE;
	for_each_netdev(&init_net, dev)
		if (dev->dev.type && dev->dev.type->name && !strcmp(dev->dev.type->name, "wlan") &&
		    netif_running(dev) && netif_carrier_ok(dev) &&
		    !(dev == changed && event != NETDEV_UP && event != NETDEV_CHANGE)) {
			on = true;
			break;
		}
	led_trigger_event(ac10u_wifi_on, on ? LED_FULL : LED_OFF);
	return NOTIFY_DONE;
}

static struct notifier_block ac10u_wifi_led_nb = { .notifier_call = ac10u_wifi_led_event };

static int __init ac10u_wifi_led_init(void)
{
	if (!of_machine_is_compatible("tenda,ac10u-v1.1"))
		return 0;
	led_trigger_register_simple("wifi-on", &ac10u_wifi_on);
	return register_netdevice_notifier(&ac10u_wifi_led_nb);
}
device_initcall(ac10u_wifi_led_init);
