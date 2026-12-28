// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/err.h>
#include <linux/irq.h>
#include "tca9538_p0_sync.h"

#define MINICARD_REBOOT_PATH "/sys/devices/platform/misc-adv-gpio/minicard_reboot"
#define MINICARD_REBOOT_VAL  "1"
extern int misc_adv_trigger_minicard_reboot(void);
extern bool misc_adv_gpio_is_ready(void);

struct tca9538_sync_data {
	struct device *dev;
	struct gpio_desc *trigger_gpio; /* AC22: SAI2_TXD0 */
	struct gpio_desc *p0_gpio;      /* SAI1_RXD6 -> GPIO4_IO8: SIM Channel Selection */
	u32 debounce_ms;
	u32 init_delay_ms;
	int irq;
	struct mutex lock;
	struct miscdevice miscdev;
};

/*
 * 向 /sys/devices/platform/misc-adv-gpio/minicard_reboot 写入 "1" 触发 4G 模组重启脉冲
 */
static int trigger_minicard_reboot_sysfs(struct tca9538_sync_data *data)
{
       int ret;

	dev_info(data->dev, "[REBOOT] Calling misc_adv_trigger_minicard_reboot() to reboot 4G...\n");
	ret = misc_adv_trigger_minicard_reboot();
	if (ret < 0) {
		dev_err(data->dev, "[REBOOT] Failed to trigger 4G reboot (err=%d)\n", ret);
		return ret;
	}

	dev_info(data->dev, "[REBOOT] Triggered 4G reboot successfully!\n");
	return 0;
}

/*
 * 公共 Set 接口（供 中断、Sysfs、IOCTL 三方共用）：
 * 1. 若当前状态与目标状态一致 -> 不操作，返回 -EALREADY 提醒
 * 2. 若状态不一致 -> 先改变 SIM_SEL(GPIO4_IO8) 电平，再立即触发 minicard_reboot 重启 4G 模组
 */
static int tca9538_set_p0_common(struct tca9538_sync_data *data, int target_val, const char *caller)
{
	int cur_val, ret;

	if (target_val != 0 && target_val != 1) {
		dev_err(data->dev, "[%s-SET] Invalid value %d (must be 0 or 1)\n",
			caller, target_val);
		return -EINVAL;
	}

	mutex_lock(&data->lock);

	cur_val = gpiod_get_value_cansleep(data->p0_gpio);
	if (cur_val < 0) {
		mutex_unlock(&data->lock);
		dev_err(data->dev, "[%s-SET] Failed to read current SIM_SEL(GPIO4_IO8): %d\n",
			caller, cur_val);
		return cur_val;
	}

	if (cur_val == target_val) {
		mutex_unlock(&data->lock);
		dev_warn(data->dev, "[%s-SET] Rejected: SIM_SEL(GPIO4_IO8) is already %d! Returning -EALREADY.\n",
			 caller, cur_val);
		return -EALREADY;
	}

	/* Step 1: 切换 SIM_SEL(GPIO4_IO8) (SIM 通道切换脚) 电平 */
	gpiod_set_value_cansleep(data->p0_gpio, target_val);
	dev_info(data->dev, "[%s-SET] Step 1: Changed SIM_SEL(GPIO4_IO8): %d -> %d (readback=%d)\n",
		 caller, cur_val, target_val, gpiod_get_value_cansleep(data->p0_gpio));

	/* Step 2: 立即触发 minicard_reboot 重启 4G 模组使新 SIM 生效 */
	dev_info(data->dev, "[%s-SET] Step 2: Triggering 4G reboot via minicard_reboot...\n",
		 caller);
	ret = trigger_minicard_reboot_sysfs(data);
	if (ret < 0)
		dev_err(data->dev, "[%s-SET] Failed to trigger minicard_reboot (%d)!\n",
			caller, ret);

	dev_info(data->dev, "[%s-SET] SIM switch & 4G reboot completed!\n", caller);

	mutex_unlock(&data->lock);
	return 0;
}

/*
 * 运行时双边沿中断下半部：
 * 防抖后读取 SAI2_TXD0，直接调用公共接口同步 P0 并触发 4G 重启
 */
static irqreturn_t tca9538_sync_irq_thread(int irq, void *dev_id)
{
	struct tca9538_sync_data *data = dev_id;
	int trig_val, ret;

	dev_info(data->dev, "[IRQ] SAI2_TXD0 edge detected! Debouncing %u ms...\n",
		 data->debounce_ms);

	if (data->debounce_ms > 0)
		msleep(data->debounce_ms);

	trig_val = gpiod_get_value_cansleep(data->trigger_gpio);
	if (trig_val < 0) {
		dev_err(data->dev, "[IRQ] Failed to read SAI2_TXD0: %d\n", trig_val);
		return IRQ_HANDLED;
	}

	dev_info(data->dev, "[IRQ] SAI2_TXD0 state = %d, requesting SIM switch...\n", trig_val);

	/* 直接复用公共设置逻辑：状态一致会自动忽略，不一致则切 P0 + 重启 4G */
	ret = tca9538_set_p0_common(data, trig_val, "IRQ");
	if (ret == -EALREADY)
		dev_info(data->dev, "[IRQ] SIM_SEL(GPIO4_IO8) already matches SAI2_TXD0 (%d), no reboot needed.\n",
			 trig_val);

	return IRQ_HANDLED;
}

/* ================= 方式一：Sysfs 节点操作 ================= */

static ssize_t p0_state_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct tca9538_sync_data *data = dev_get_drvdata(dev);
	int val;

	mutex_lock(&data->lock);
	val = gpiod_get_value_cansleep(data->p0_gpio);
	mutex_unlock(&data->lock);

	if (val < 0) {
		dev_err(dev, "[SYSFS-GET] Read SIM_SEL(GPIO4_IO8) failed: %d\n", val);
		return val;
	}

	dev_info(dev, "[SYSFS-GET] SIM_SEL(GPIO4_IO8) = %d\n", val);
	return sysfs_emit(buf, "%d\n", val);
}

static ssize_t p0_state_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct tca9538_sync_data *data = dev_get_drvdata(dev);
	unsigned int val;
	int ret;

	ret = kstrtouint(buf, 10, &val);
	if (ret < 0) {
		dev_err(dev, "[SYSFS-SET] Parse error: %s\n", buf);
		return ret;
	}

	ret = tca9538_set_p0_common(data, (int)val, "SYSFS");
	if (ret < 0)
		return ret;

	return count;
}

static DEVICE_ATTR_RW(p0_state);

static struct attribute *tca9538_sync_attrs[] = {
	&dev_attr_p0_state.attr,
	NULL,
};
ATTRIBUTE_GROUPS(tca9538_sync);

/* ================= 方式二：Char Device IOCTL 接口 ================= */

static long tca9538_sync_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct miscdevice *misc = file->private_data;
	struct tca9538_sync_data *data = container_of(misc, struct tca9538_sync_data, miscdev);
	int val;

	switch (cmd) {
	case SYNC_IOC_GET_P0:
		mutex_lock(&data->lock);
		val = gpiod_get_value_cansleep(data->p0_gpio);
		mutex_unlock(&data->lock);

		if (val < 0) {
			dev_err(data->dev, "[IOCTL-GET] Read SIM_SEL(GPIO4_IO8) failed: %d\n", val);
			return val;
		}

		dev_info(data->dev, "[IOCTL-GET] SIM_SEL(GPIO4_IO8) = %d\n", val);
		if (copy_to_user((int __user *)arg, &val, sizeof(val)))
			return -EFAULT;
		return 0;

	case SYNC_IOC_SET_P0:
		if (copy_from_user(&val, (int __user *)arg, sizeof(val)))
			return -EFAULT;

		return tca9538_set_p0_common(data, val, "IOCTL");

	default:
		dev_warn(data->dev, "[IOCTL] Unknown cmd: 0x%x\n", cmd);
		return -ENOTTY;
	}
}

static const struct file_operations tca9538_sync_fops = {
	.owner          = THIS_MODULE,
	.unlocked_ioctl = tca9538_sync_ioctl,
	.compat_ioctl   = compat_ptr_ioctl,
};

/* ================= Platform Driver Probe / Remove ================= */

static int tca9538_sync_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct tca9538_sync_data *data;
	int ret, init_trig, init_p0;
	unsigned long irq_flags;

	dev_info(dev, "[BOOT-INIT] Probing advantech,tca9538-p0-sync BEFORE 4G USB enumeration...\n");
	
	if (!misc_adv_gpio_is_ready()) {
	    dev_info(dev, "[BOOT-INIT] misc-adv-gpio not ready yet, deferring probe...\n");
	    return -EPROBE_DEFER;
        }

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->dev = dev;
	mutex_init(&data->lock);
	platform_set_drvdata(pdev, data);

	/* 1. 读取防抖与上电稳定延时参数 */
	if (of_property_read_u32(dev->of_node, "debounce-ms", &data->debounce_ms))
		data->debounce_ms = 20;

	if (of_property_read_u32(dev->of_node, "init-delay-ms", &data->init_delay_ms))
		data->init_delay_ms = 100;

	/* 2. 获取 AC22 (SAI2_TXD0) 为输入 */
	data->trigger_gpio = devm_gpiod_get(dev, "trigger", GPIOD_IN);
	if (IS_ERR(data->trigger_gpio))
		return dev_err_probe(dev, PTR_ERR(data->trigger_gpio),
				     "[BOOT-INIT] Failed to get SAI2_TXD0 (trigger-gpios)\n");

	/* 3. 获取 SAI1_RXD6 / GPIO4_IO8，使用 GPIOD_ASIS 保留硬件上电默认电平 */
	data->p0_gpio = devm_gpiod_get(dev, "p0", GPIOD_ASIS);
	if (IS_ERR(data->p0_gpio))
		return dev_err_probe(dev, PTR_ERR(data->p0_gpio),
				     "[BOOT-INIT] Failed to get SIM_SEL(GPIO4_IO8) (p0-gpios), deferring...\n");

	/* 确保 SIM_SEL(GPIO4_IO8) 方向为输出，同时读取当前硬件上电默认电平 */
	init_p0 = gpiod_get_value_cansleep(data->p0_gpio);
	if (init_p0 < 0) {
		dev_err(dev, "[BOOT-INIT] Failed to read SIM_SEL initial level: %d (no guessing)\n", init_p0);
		return init_p0;
	}
	gpiod_direction_output(data->p0_gpio, init_p0);

	/* 4. 上电初始化逻辑：读取 AC22 (SAI2_TXD0)，高则不动，低则立即把 P0 拉低 */
	init_trig = gpiod_get_value_cansleep(data->trigger_gpio);
	dev_info(dev, "[BOOT-INIT] Hardware initial state -> AC22(SAI2_TXD0)=%d, SIM_SEL(current)=%d\n",
		 init_trig, init_p0);

	if (init_trig == 0) {
		if (init_p0 == 0) {
			/* U-Boot 已提前拉低成功，状态已对齐，无需重启 4G 模组 */
			dev_info(dev, "[BOOT-INIT] SIM_SEL(GPIO4_IO8) is already LOW (synced by U-Boot), no reboot needed.\n");
		} else {
			/* 兜底逻辑：U-Boot 未能提前对齐（SIM_SEL(GPIO4_IO8) 仍为 1），立即拉低并重启一次 4G 模组 */
			dev_warn(dev, "[BOOT-INIT] SIM_SEL(GPIO4_IO8) is still HIGH (%d)! Pulling LOW and triggering fallback 4G reboot...\n",
				 init_p0);
			gpiod_set_value_cansleep(data->p0_gpio, 0);
			dev_info(dev, "[BOOT-INIT] SIM_SEL(GPIO4_IO8) pulled LOW (readback=%d), triggering minicard_reboot...\n",
				 gpiod_get_value_cansleep(data->p0_gpio));
			trigger_minicard_reboot_sysfs(data);
		}
	} else if (init_trig > 0) {
		dev_info(dev, "[BOOT-INIT] SAI2_TXD0 is HIGH! Keeping SIM_SEL(GPIO4_IO8) state (%d) untouched.\n",
			 init_p0);
	} else {
		dev_err(dev, "[BOOT-INIT] Failed to read SAI2_TXD0 initial value: %d\n", init_trig);
	}

	/* 5. 注册双边沿中断 */
	data->irq = platform_get_irq(pdev, 0);
	if (data->irq == -EPROBE_DEFER)
		return dev_err_probe(dev, data->irq,
				     "[BOOT-INIT] DTS IRQ not ready, deferring...\n");
	if (data->irq < 0) {

		dev_info(dev, "[BOOT-INIT] No DTS interrupts, fallback to gpiod_to_irq()\n");
		data->irq = gpiod_to_irq(data->trigger_gpio);
	}
	if (data->irq < 0) {
		dev_err(dev, "[BOOT-INIT] Failed to get IRQ from SAI2_TXD0: %d\n", data->irq);
		return data->irq;
	}

	irq_flags = irq_get_trigger_type(data->irq);
	if (irq_flags == IRQ_TYPE_NONE)
		irq_flags = IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING;
	irq_flags |= IRQF_ONESHOT;

	ret = devm_request_threaded_irq(dev, data->irq,
					NULL, tca9538_sync_irq_thread,
					irq_flags,
					"tca9538-p0-sync", data);
	if (ret) {
		dev_err(dev, "[BOOT-INIT] Failed to request IRQ %d: %d\n", data->irq, ret);
		return ret;
	}

	/* 6. 注册字符设备 /dev/tca9538_p0_sync */
	data->miscdev.minor = MISC_DYNAMIC_MINOR;
	data->miscdev.name  = "tca9538_p0_sync";
	data->miscdev.fops  = &tca9538_sync_fops;
	data->miscdev.mode  = 0666;

	ret = misc_register(&data->miscdev);
	if (ret) {
		dev_err(dev, "[BOOT-INIT] Failed to register miscdevice: %d\n", ret);
		return ret;
	}

	dev_info(dev, "[BOOT-INIT] Driver ready! IRQ=%d trigger=0x%lx | Dev=%s | Sysfs=/sys/devices/platform/tca9538-p0-sync/p0_state\n",
            data->irq, irq_flags & IRQF_TRIGGER_MASK, SYNC_DEV_PATH);
	return 0;
}

static void tca9538_sync_remove(struct platform_device *pdev)
{
	struct tca9538_sync_data *data = platform_get_drvdata(pdev);

	misc_deregister(&data->miscdev);
	dev_info(&pdev->dev, "tca9538-p0-sync driver removed.\n");
}

static const struct of_device_id tca9538_sync_of_match[] = {
	{ .compatible = "advantech,tca9538-p0-sync" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, tca9538_sync_of_match);

static struct platform_driver tca9538_sync_driver = {
	.probe  = tca9538_sync_probe,
	.remove = tca9538_sync_remove,
	.driver = {
		.name           = "tca9538-p0-sync",
		.of_match_table = tca9538_sync_of_match,
		.dev_groups     = tca9538_sync_groups,
	},
};

/*
 * 使用 subsys_initcall_sync 确保在 I2C/PCA9545/PCA9538 就绪后立即加载，
 * 且严格早于 device_initcall 阶段的 EC21/EC25 USB 控制器与驱动枚举！
 */
static int __init tca9538_sync_init(void)
{
	return platform_driver_register(&tca9538_sync_driver);
}
subsys_initcall_sync(tca9538_sync_init);

static void __exit tca9538_sync_exit(void)
{
	platform_driver_unregister(&tca9538_sync_driver);
}
module_exit(tca9538_sync_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Advantech");
MODULE_DESCRIPTION("i.MX8MM SAI2_TXD0 IRQ -> SAI1_RXD6(GPIO4_IO8) SIM select sync");

