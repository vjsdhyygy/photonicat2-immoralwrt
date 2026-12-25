#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/init.h>
#include <linux/timer.h>
#include <linux/usb.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/workqueue.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>

#define PCAT_USB_WATCHDOG_SCAN_INTERVAL_DEFAULT		15000
#define PCAT_USB_WATCHDOG_BOOT_CHECK_MS_DEFAULT		8500
#define PCAT_USB_WATCHDOG_BOOT_RESET_DELAY_MS_DEFAULT	500
#define PCAT_USB_WATCHDOG_RESET_MS_DEFAULT		100
#define PCAT_USB_WATCHDOG_VBUS_OFF_MS_DEFAULT		2000
#define PCAT_USB_WATCHDOG_VBUS_DELAY_MS_DEFAULT		400

struct pcat_usb_watchdog_data {
	struct device *dev;
	int target_vid;
	int target_pid;
	int ss_target_pid;
	u32 scan_interval;
	u32 boot_check_ms;
	u32 boot_reset_delay_ms;
	u32 reset_ms;
	u32 vbus_off_ms;
	u32 vbus_delay_ms;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *vbus_gpio;
	unsigned long vbus_low_since;
	bool vbus_enabled;
	bool target_live;
	bool ss_target_live;
	struct timer_list watchdog_timer;
	struct delayed_work gpio_work;
	struct delayed_work vbus_work;
	struct notifier_block usb_nb;
};

static void pcat_usb_watchdog_vbus_off(struct pcat_usb_watchdog_data *data)
{
	if (!data->vbus_gpio)
		return;

	cancel_delayed_work(&data->vbus_work);
	gpiod_set_value_cansleep(data->vbus_gpio, 0);
	data->vbus_enabled = false;
	data->vbus_low_since = jiffies;
}

static void pcat_usb_watchdog_schedule_vbus_on(
	struct pcat_usb_watchdog_data *data, u32 settle_ms)
{
	unsigned long elapsed_ms;
	u32 rem_off_ms = 0;
	u32 delay_ms;

	if (!data->vbus_gpio || data->vbus_enabled)
		return;

	elapsed_ms = jiffies_to_msecs(jiffies - data->vbus_low_since);
	if (elapsed_ms < data->vbus_off_ms)
		rem_off_ms = data->vbus_off_ms - (u32)elapsed_ms;

	delay_ms = max(settle_ms, rem_off_ms);
	mod_delayed_work(system_wq, &data->vbus_work,
			 msecs_to_jiffies(delay_ms));
}

static void pcat_usb_watchdog_vbus_work(struct work_struct *work)
{
	struct pcat_usb_watchdog_data *data = container_of(to_delayed_work(work),
		struct pcat_usb_watchdog_data, vbus_work);

	if (!data->vbus_gpio || data->vbus_enabled)
		return;

	gpiod_set_value_cansleep(data->vbus_gpio, 1);
	data->vbus_enabled = true;
	dev_info(data->dev, "External USB VBUS enabled after hub ready.\n");
}

static void pcat_usb_watchdog_reset_pulse(
	struct pcat_usb_watchdog_data *data)
{
	gpiod_set_value_cansleep(data->reset_gpio, 1);
	msleep(data->reset_ms);
	gpiod_set_value_cansleep(data->reset_gpio, 0);
}

static void pcat_usb_watchdog_gpio_work(struct work_struct *work)
{
	struct pcat_usb_watchdog_data *data = container_of(to_delayed_work(work),
		struct pcat_usb_watchdog_data, gpio_work);

	if (data->vbus_enabled)
		pcat_usb_watchdog_vbus_off(data);
	pcat_usb_watchdog_reset_pulse(data);
}

static ssize_t vbus_cycle_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct pcat_usb_watchdog_data *data = dev_get_drvdata(dev);
	u32 off_ms = max(data->vbus_off_ms, 2000U);
	u32 val;

	if (!data->vbus_gpio)
		return -ENODEV;

	if (!kstrtou32(buf, 10, &val) && val >= 100 && val <= 15000)
		off_ms = val;

	dev_info(dev, "Cycling external USB VBUS off for %ums...\n", off_ms);
	pcat_usb_watchdog_vbus_off(data);
	mod_delayed_work(system_wq, &data->vbus_work,
			 msecs_to_jiffies(off_ms));

	return count;
}
static DEVICE_ATTR_WO(vbus_cycle);

static struct attribute *pcat_usb_watchdog_attrs[] = {
	&dev_attr_vbus_cycle.attr,
	NULL,
};
ATTRIBUTE_GROUPS(pcat_usb_watchdog);

static int pcat_usb_watchdog_usb_notify(struct notifier_block *self,
	unsigned long action, void *dev)
{
	struct pcat_usb_watchdog_data *data = container_of(self,
		struct pcat_usb_watchdog_data, usb_nb);
	struct usb_device *udev = (struct usb_device *)dev;
	u16 vid, pid;

	if (!udev)
		return NOTIFY_OK;

	vid = le16_to_cpu(udev->descriptor.idVendor);
	pid = le16_to_cpu(udev->descriptor.idProduct);

	if (vid == data->target_vid && pid == data->target_pid) {
		switch (action) {
		case USB_DEVICE_ADD:
			data->target_live = true;
			dev_info(data->dev, "Target USB2 hub added.\n");
			/* Fallback schedule in case USB3 hub takes longer or is absent */
			if (!data->ss_target_live)
				pcat_usb_watchdog_schedule_vbus_on(
					data, max(1500U, data->vbus_delay_ms));
			break;
		case USB_DEVICE_REMOVE:
			data->target_live = false;
			dev_info(data->dev, "Target USB2 hub removed!\n");
			break;
		}
	} else if (data->ss_target_pid > 0 &&
		   vid == data->target_vid && pid == data->ss_target_pid) {
		switch (action) {
		case USB_DEVICE_ADD:
			data->ss_target_live = true;
			dev_info(data->dev, "Target SuperSpeed USB3 hub added.\n");
			pcat_usb_watchdog_schedule_vbus_on(data, data->vbus_delay_ms);
			break;
		case USB_DEVICE_REMOVE:
			data->ss_target_live = false;
			dev_info(data->dev, "Target SuperSpeed USB3 hub removed!\n");
			break;
		}
	}

	return NOTIFY_OK;
}

static void pcat_usb_watchdog_timer_callback(struct timer_list *timer)
{
	struct pcat_usb_watchdog_data *data = container_of(timer,
		struct pcat_usb_watchdog_data, watchdog_timer);

	if (!data->target_live) {
		dev_warn(data->dev, "Target device is not live, triggering reset!\n");
		schedule_delayed_work(&data->gpio_work, 0);
	} else if (!data->vbus_enabled && data->vbus_gpio) {
		pcat_usb_watchdog_schedule_vbus_on(data, data->vbus_delay_ms);
	}

	mod_timer(&data->watchdog_timer,
		jiffies + msecs_to_jiffies(data->scan_interval));
}

static const struct of_device_id pcat_usb_watchdog_of_match[] = {
	{ .compatible = "pcat-usb-watchdog" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, pcat_usb_watchdog_of_match);

static int pcat_usb_watchdog_probe(struct platform_device *pdev)
{
	struct pcat_usb_watchdog_data *wdt_data;
	struct device *dev = &pdev->dev;
	u32 vid, pid, ss_pid;
	int ret;

	wdt_data = devm_kzalloc(dev, sizeof(*wdt_data), GFP_KERNEL);
	if (!wdt_data)
		return -ENOMEM;

	wdt_data->dev = dev;
	platform_set_drvdata(pdev, wdt_data);

	if (!of_property_read_u32(dev->of_node, "target-vid", &vid)) {
		wdt_data->target_vid = vid;
	} else {
		dev_err(dev, "No valid USB target-vid configured!\n");
		return -EINVAL;
	}

	if (!of_property_read_u32(dev->of_node, "target-pid", &pid)) {
		wdt_data->target_pid = pid;
	} else {
		dev_err(dev, "No valid USB target-pid configured!\n");
		return -EINVAL;
	}

	if (!of_property_read_u32(dev->of_node, "ss-target-pid", &ss_pid))
		wdt_data->ss_target_pid = ss_pid;
	else
		wdt_data->ss_target_pid = 0x0620;

	if (of_property_read_u32(dev->of_node, "scan-interval",
		&wdt_data->scan_interval))
		wdt_data->scan_interval = PCAT_USB_WATCHDOG_SCAN_INTERVAL_DEFAULT;

	if (of_property_read_u32(dev->of_node, "boot-check-ms",
		&wdt_data->boot_check_ms))
		wdt_data->boot_check_ms = PCAT_USB_WATCHDOG_BOOT_CHECK_MS_DEFAULT;

	if (of_property_read_u32(dev->of_node, "boot-reset-delay-ms",
		&wdt_data->boot_reset_delay_ms))
		wdt_data->boot_reset_delay_ms = PCAT_USB_WATCHDOG_BOOT_RESET_DELAY_MS_DEFAULT;

	if (of_property_read_u32(dev->of_node, "reset-ms",
		&wdt_data->reset_ms))
		wdt_data->reset_ms = PCAT_USB_WATCHDOG_RESET_MS_DEFAULT;

	if (of_property_read_u32(dev->of_node, "vbus-off-ms",
		&wdt_data->vbus_off_ms))
		wdt_data->vbus_off_ms = PCAT_USB_WATCHDOG_VBUS_OFF_MS_DEFAULT;

	if (of_property_read_u32(dev->of_node, "vbus-delay-ms",
		&wdt_data->vbus_delay_ms))
		wdt_data->vbus_delay_ms = PCAT_USB_WATCHDOG_VBUS_DELAY_MS_DEFAULT;

	if (wdt_data->scan_interval < 100)
		wdt_data->scan_interval = PCAT_USB_WATCHDOG_SCAN_INTERVAL_DEFAULT;

	if (wdt_data->reset_ms < 1 || wdt_data->reset_ms > 10000)
		wdt_data->reset_ms = PCAT_USB_WATCHDOG_RESET_MS_DEFAULT;

	/*
	 * Drive external USB VBUS actively LOW (0V) right away and keep the
	 * onboard GL3523 hub held in reset until deferred probes (RK806 PMIC,
	 * onboard-usb-dev vcc_3v3_s3) and xHCI root hub init have settled.
	 */
	wdt_data->vbus_gpio = devm_gpiod_get_optional(dev, "vbus", GPIOD_OUT_LOW);
	if (IS_ERR(wdt_data->vbus_gpio)) {
		ret = PTR_ERR(wdt_data->vbus_gpio);
		dev_err(dev, "Failed to get vbus GPIO: %d\n", ret);
		return ret;
	}
	wdt_data->vbus_low_since = jiffies;
	wdt_data->vbus_enabled = false;

	wdt_data->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(wdt_data->reset_gpio)) {
		ret = PTR_ERR(wdt_data->reset_gpio);
		dev_err(dev, "Failed to get reset GPIO: %d\n", ret);
		return ret;
	}

	INIT_DELAYED_WORK(&wdt_data->gpio_work, pcat_usb_watchdog_gpio_work);
	INIT_DELAYED_WORK(&wdt_data->vbus_work, pcat_usb_watchdog_vbus_work);

	wdt_data->usb_nb.notifier_call = pcat_usb_watchdog_usb_notify;
	usb_register_notify(&wdt_data->usb_nb);

	timer_setup(&wdt_data->watchdog_timer, pcat_usb_watchdog_timer_callback, 0);

	/*
	 * Release GL3523 reset asynchronously after boot_reset_delay_ms (500ms)
	 * so deferred_probe_initcall (onboard-usb-dev) and root hubs are fully
	 * active, and run the first liveness check at boot_reset_delay_ms +
	 * boot_check_ms (~9s instead of 30s).
	 */
	schedule_delayed_work(&wdt_data->gpio_work,
			      msecs_to_jiffies(wdt_data->boot_reset_delay_ms));
	mod_timer(&wdt_data->watchdog_timer,
		  jiffies + msecs_to_jiffies(wdt_data->boot_reset_delay_ms +
					     wdt_data->boot_check_ms));

	dev_info(dev,
		 "photonicat USB watchdog v1.3 initialized (boot-reset +%ums/%ums, vbus-off %ums, vbus-delay %ums, first-check %ums).\n",
		 wdt_data->boot_reset_delay_ms, wdt_data->reset_ms,
		 wdt_data->vbus_off_ms, wdt_data->vbus_delay_ms,
		 wdt_data->boot_reset_delay_ms + wdt_data->boot_check_ms);

	return 0;
}

static void pcat_usb_watchdog_remove(struct platform_device *pdev)
{
	struct pcat_usb_watchdog_data *wdt_data = platform_get_drvdata(pdev);

	usb_unregister_notify(&wdt_data->usb_nb);

	del_timer_sync(&wdt_data->watchdog_timer);
	cancel_delayed_work_sync(&wdt_data->gpio_work);
	cancel_delayed_work_sync(&wdt_data->vbus_work);

	wdt_data->reset_gpio = NULL;
	wdt_data->vbus_gpio = NULL;
	wdt_data->target_live = false;
	wdt_data->ss_target_live = false;
}

static struct platform_driver pcat_usb_watchdog_driver = {
	.probe = pcat_usb_watchdog_probe,
	.remove = pcat_usb_watchdog_remove,
	.driver = {
		.name = "pcat-usb-watchdog",
		.of_match_table = pcat_usb_watchdog_of_match,
		.dev_groups = pcat_usb_watchdog_groups,
	},
};

static int __init pcat_usb_watchdog_init(void)
{
	printk(KERN_INFO "usb_watchdog: Loading USB watchdog driver\n");
	return platform_driver_register(&pcat_usb_watchdog_driver);
}

static void __exit pcat_usb_watchdog_exit(void)
{
	platform_driver_unregister(&pcat_usb_watchdog_driver);
}

#ifdef MODULE
module_init(pcat_usb_watchdog_init);
#else
late_initcall(pcat_usb_watchdog_init);
#endif
module_exit(pcat_usb_watchdog_exit);

MODULE_AUTHOR("Kyosuke Nekoyashiki <supercatexpert@gmail.com>");
MODULE_DESCRIPTION("photonicat USB device watchdog with fast sequenced external VBUS");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("1.3");
