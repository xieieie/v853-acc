// SPDX-License-Identifier: GPL-2.0
/* V853S ignition monitor. /dev/acc returns '1' for ON, '0' for OFF.
 * The first read gives current state. Subsequent reads wait for change.
 * Userspace owns the grace period and suspend policy.
 */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of_gpio.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/workqueue.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/slab.h>
#include <linux/pm_wakeup.h>
#include <linux/of_platform.h>
#include <linux/mfd/sunxi_pmc.h>
#include <linux/arisc/arisc.h>

#define DRV_NAME "sunxi-acc"

struct sunxi_acc {
	struct device *dev;
	int gpio;
	int irq;
	u32 nmi_spi;
	bool pmc_armed;
	u32 off_level;
	u32 debounce_ms;
	int state;
	struct delayed_work debounce_work;
	wait_queue_head_t wq;
	struct miscdevice mdev;
};

struct acc_file {
	struct sunxi_acc *acc;
	int last;
};

static bool acc_is_on(struct sunxi_acc *acc)
{
	return gpio_get_value_cansleep(acc->gpio) != acc->off_level;
}

static void acc_update_state(struct sunxi_acc *acc)
{
	int state = acc_is_on(acc);

	if (state != READ_ONCE(acc->state)) {
		WRITE_ONCE(acc->state, state);
		dev_info(acc->dev, "ACC %s\n", state ? "on" : "off");
		wake_up_interruptible(&acc->wq);
	}
}

static void acc_debounce_work(struct work_struct *work)
{
	struct sunxi_acc *acc = container_of(work, struct sunxi_acc,
					     debounce_work.work);

	acc_update_state(acc);
}

static irqreturn_t acc_irq(int irq, void *data)
{
	struct sunxi_acc *acc = data;

	pm_wakeup_event(acc->dev, acc->debounce_ms + 100);
	mod_delayed_work(system_wq, &acc->debounce_work,
			 msecs_to_jiffies(acc->debounce_ms));
	return IRQ_HANDLED;
}

static int acc_open(struct inode *inode, struct file *file)
{
	struct sunxi_acc *acc = container_of(file->private_data,
					     struct sunxi_acc, mdev);
	struct acc_file *ctx;

	if (file->f_mode & FMODE_WRITE)
		return -EACCES;
	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->acc = acc;
	ctx->last = -1;
	file->private_data = ctx;
	return 0;
}

static int acc_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	return 0;
}

static ssize_t acc_read(struct file *file, char __user *buf, size_t count,
			loff_t *ppos)
{
	struct acc_file *ctx = file->private_data;
	struct sunxi_acc *acc = ctx->acc;
	int state, ret;

	if (!count)
		return 0;
	if (file->f_flags & O_NONBLOCK) {
		if (READ_ONCE(acc->state) == ctx->last)
			return -EAGAIN;
	} else {
		ret = wait_event_interruptible(acc->wq,
					       READ_ONCE(acc->state) != ctx->last);
		if (ret)
			return ret;
	}

	state = READ_ONCE(acc->state);
	if (put_user(state ? '1' : '0', buf))
		return -EFAULT;
	ctx->last = state;
	return 1;
}

static unsigned int acc_poll(struct file *file, poll_table *wait)
{
	struct acc_file *ctx = file->private_data;

	poll_wait(file, &ctx->acc->wq, wait);
	return READ_ONCE(ctx->acc->state) != ctx->last ? POLLIN | POLLRDNORM : 0;
}

static const struct file_operations acc_fops = {
	.owner = THIS_MODULE,
	.open = acc_open,
	.release = acc_release,
	.read = acc_read,
	.poll = acc_poll,
	.llseek = no_llseek,
};

/* The V853 monitor admits NMI (SPI 136) in PMC standby. Registering
 * PE5 as a second wake source would keep the main power domain on.
 */
static bool acc_arm_pmc(struct sunxi_acc *acc)
{
#if IS_ENABLED(CONFIG_ARCH_SUN8IW21P1) && IS_REACHABLE(CONFIG_SUNXI_ARISC_INF)
	struct device_node *np;
	struct platform_device *pdev;
	struct regmap *map;
	u32 mode, ctrl, seq;
	int ret = -ENODEV;

	if (!acc->nmi_spi)
		return false;
	np = of_parse_phandle(acc->dev->of_node, "allwinner,acc-pmc", 0);
	if (!np)
		return false;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		goto fallback;

	map = dev_get_regmap(&pdev->dev, NULL);
	if (map)
		ret = regmap_read(map, PMC_BYP_ST_REG, &mode);
	if (!ret)
		ret = regmap_read(map, PMC_CTRL_EN_REG, &ctrl);
	if (!ret)
		ret = regmap_read(map, SW_CFG_REG, &seq);
	put_device(&pdev->dev);
	if (ret)
		goto fallback;
	if (!(mode & BIT(0)) || (ctrl & 3) != 3 || (seq & GENMASK(11, 9))) {
		dev_warn(acc->dev, "PMC mode=%x ctrl=%x seq=%x, using GPIO wake\n",
			 mode, ctrl, seq);
		return false;
	}
	ret = arisc_set_wakeup_source(SET_ROOT_WAKEUP_SOURCE(acc->nmi_spi));
	if (!ret) {
		dev_info(acc->dev, "ACC wake=AP-NMI spi=%u ctrl=%x\n",
			 acc->nmi_spi, ctrl);
		return true;
	}
fallback:
	dev_warn(acc->dev, "PMC wake unavailable (%d), using GPIO wake\n", ret);
#endif
	return false;
}

static void acc_disarm_wake(struct sunxi_acc *acc)
{
#if IS_ENABLED(CONFIG_ARCH_SUN8IW21P1) && IS_REACHABLE(CONFIG_SUNXI_ARISC_INF)
	if (acc->pmc_armed) {
		if (arisc_clear_wakeup_source(SET_ROOT_WAKEUP_SOURCE(acc->nmi_spi)))
			dev_warn(acc->dev, "cannot clear ACC NMI wake\n");
		acc->pmc_armed = false;
		return;
	}
#endif
	disable_irq_wake(acc->irq);
}

static int __maybe_unused sunxi_acc_suspend(struct device *dev)
{
	struct sunxi_acc *acc = dev_get_drvdata(dev);
	int ret;

	if (!device_may_wakeup(dev))
		return -EOPNOTSUPP;
	acc->pmc_armed = acc_arm_pmc(acc);
	if (!acc->pmc_armed) {
		ret = enable_irq_wake(acc->irq);
		if (ret)
			return ret;
	}
	/* An ignition edge can race userspace freezing or filesystem sync. */
	if (acc_is_on(acc)) {
		acc_disarm_wake(acc);
		mod_delayed_work(system_wq, &acc->debounce_work, 0);
		return -EBUSY;
	}
	return 0;
}

static int __maybe_unused sunxi_acc_resume(struct device *dev)
{
	struct sunxi_acc *acc = dev_get_drvdata(dev);

	acc_disarm_wake(acc);
	cancel_delayed_work_sync(&acc->debounce_work);
	acc_update_state(acc);
	dev_info(dev, "ACC resume state=%d\n", READ_ONCE(acc->state));
	return 0;
}

static int __maybe_unused sunxi_acc_suspend_noirq(struct device *dev)
{
	struct sunxi_acc *acc = dev_get_drvdata(dev);

	/* PE5 IRQ is masked by now. Catch ignition during device suspend. */
	if (acc->pmc_armed && gpio_get_value(acc->gpio) != acc->off_level)
		return -EBUSY;
	return 0;
}

static const struct dev_pm_ops sunxi_acc_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(sunxi_acc_suspend, sunxi_acc_resume)
	.suspend_noirq = sunxi_acc_suspend_noirq,
};

static int sunxi_acc_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node, *nmi;
	struct sunxi_acc *acc;
	int ret;

	acc = devm_kzalloc(&pdev->dev, sizeof(*acc), GFP_KERNEL);
	if (!acc)
		return -ENOMEM;
	acc->dev = &pdev->dev;
	acc->gpio = of_get_named_gpio(np, "acc-gpios", 0);
	if (acc->gpio < 0)
		return acc->gpio;
	ret = devm_gpio_request_one(acc->dev, acc->gpio, GPIOF_IN, DRV_NAME);
	if (ret)
		return ret;
	nmi = of_parse_phandle(np, "allwinner,acc-nmi", 0);
	if (nmi) {
		u32 spi;

		if (!gpio_cansleep(acc->gpio) &&
		    !of_property_read_u32_index(nmi, "interrupts", 1, &spi) &&
		    spi == 136)
			acc->nmi_spi = spi;
		of_node_put(nmi);
	}
	acc->irq = gpio_to_irq(acc->gpio);
	if (acc->irq < 0)
		return acc->irq;

	acc->off_level = 1;
	of_property_read_u32(np, "acc-off-level", &acc->off_level);
	acc->debounce_ms = 50;
	of_property_read_u32(np, "debounce-ms", &acc->debounce_ms);
	init_waitqueue_head(&acc->wq);
	INIT_DELAYED_WORK(&acc->debounce_work, acc_debounce_work);
	platform_set_drvdata(pdev, acc);
	ret = device_init_wakeup(acc->dev, of_property_read_bool(np, "wakeup-source"));
	if (ret)
		return ret;
	acc->state = acc_is_on(acc);
	ret = devm_request_threaded_irq(acc->dev, acc->irq, NULL, acc_irq,
					IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING |
					IRQF_ONESHOT, DRV_NAME, acc);
	if (ret)
		goto err_wakeup;

	acc->mdev.minor = MISC_DYNAMIC_MINOR;
	acc->mdev.name = "acc";
	acc->mdev.fops = &acc_fops;
	acc->mdev.parent = acc->dev;
	ret = misc_register(&acc->mdev);
	if (ret) {
		devm_free_irq(acc->dev, acc->irq, acc);
		cancel_delayed_work_sync(&acc->debounce_work);
		goto err_wakeup;
	}
	mod_delayed_work(system_wq, &acc->debounce_work,
			 msecs_to_jiffies(acc->debounce_ms));
	dev_info(acc->dev, "ACC monitor gpio=%d irq=%d wake=%d state=%d\n",
		 acc->gpio, acc->irq, device_may_wakeup(acc->dev), acc->state);
	return 0;

err_wakeup:
	device_init_wakeup(acc->dev, false);
	return ret;
}

static int sunxi_acc_remove(struct platform_device *pdev)
{
	struct sunxi_acc *acc = platform_get_drvdata(pdev);

	misc_deregister(&acc->mdev);
	devm_free_irq(acc->dev, acc->irq, acc);
	cancel_delayed_work_sync(&acc->debounce_work);
	device_init_wakeup(acc->dev, false);
	return 0;
}

static const struct of_device_id sunxi_acc_of_match[] = {
	{ .compatible = "allwinner,sunxi-acc" },
	{ }
};
MODULE_DEVICE_TABLE(of, sunxi_acc_of_match);

static struct platform_driver sunxi_acc_driver = {
	.probe = sunxi_acc_probe,
	.remove = sunxi_acc_remove,
	.driver = {
		.name = DRV_NAME,
		.of_match_table = sunxi_acc_of_match,
		.pm = &sunxi_acc_pm_ops,
	},
};
module_platform_driver(sunxi_acc_driver);

MODULE_DESCRIPTION("Allwinner ACC ignition monitor and wake source");
MODULE_LICENSE("GPL v2");
