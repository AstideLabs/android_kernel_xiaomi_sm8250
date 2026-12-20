/*
 * Copyright (c) 2016 Samsung Electronics Co., Ltd.
 * Copyright (C) 2021 XiaoMi, Inc.
 * Author: Andi Shyti <andi.shyti@samsung.it>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * Xiaomi SPI driven IR LED device driver (/dev/ir_spi)
 */
#include <linux/init.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/list.h>
#include <linux/errno.h>
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/types.h>
#ifdef CONFIG_OF
#include <linux/of_device.h>
#include <linux/of.h>
#endif
#include <linux/gpio.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_gpio.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <uapi/linux/lirc.h>

#define IR_SPI_DRIVER_NAME "ir-spi-mi"

#define IR_SPI_DEFAULT_FREQUENCY 1920000
#define IR_SPI_BIT_PER_WORD 32
#define IR_SPI_DATA_BUFFER 150000
#define IR_SPI_MAX_DATA_BUFFER (1024 * 1024)

struct ir_spi_data {
	u16 nusers;
	int power_gpio;
	size_t buffer_size;

	u8 *buffer;

	dev_t devt;
	struct spi_device *spi;
	struct spi_transfer xfer;
	struct mutex mutex;
	struct regulator *regulator;
};

static struct ir_spi_data *ir_spi_data_g;

static ssize_t ir_spi_chardev_write(struct file *file,
				    const char __user *buffer, size_t length,
				    loff_t *offset)
{
	struct ir_spi_data *idata = file->private_data;
	struct spi_transfer xfer;
	u8 *tx_buf;
	bool please_free = false;
	int ret = 0;

	if (!length || length > IR_SPI_MAX_DATA_BUFFER)
		return -EINVAL;

	mutex_lock(&idata->mutex);

	if (idata->xfer.len) {
		if (idata->xfer.len != length) {
			ret = -EINVAL;
			goto out_unlock;
		}
		if (!idata->buffer || length > idata->buffer_size) {
			ret = -ENOMEM;
			goto out_unlock;
		}
		tx_buf = idata->buffer;
	} else if (idata->buffer && length <= idata->buffer_size) {
		tx_buf = idata->buffer;
	} else {
		tx_buf = kmalloc(length, GFP_KERNEL | GFP_DMA);
		if (!tx_buf) {
			ret = -ENOMEM;
			goto out_unlock;
		}
		please_free = true;
	}

	if (copy_from_user(tx_buf, buffer, length)) {
		ret = -EFAULT;
		goto out_free;
	}

	xfer = idata->xfer;
	xfer.tx_buf = tx_buf;
	xfer.len = length;

	dev_dbg(&idata->spi->dev, "xfer.len=%u buffer_size=%zu\n",
		xfer.len, idata->buffer_size);

	ret = spi_sync_transfer(idata->spi, &xfer, 1);
	if (ret)
		dev_err(&idata->spi->dev, "unable to deliver the signal\n");

out_free:
	if (please_free)
		kfree(tx_buf);

out_unlock:
	mutex_unlock(&idata->mutex);

	return ret ? ret : length;
}

static int ir_spi_chardev_open(struct inode *inode, struct file *file)
{
	struct ir_spi_data *idata = ir_spi_data_g;

	if (!idata)
		return -ENODEV;

	mutex_lock(&idata->mutex);
	if (unlikely(idata->nusers >= SHRT_MAX)) {
		mutex_unlock(&idata->mutex);
		dev_err(&idata->spi->dev, "device busy\n");
		return -EBUSY;
	}
	idata->nusers++;
	file->private_data = idata;
	mutex_unlock(&idata->mutex);

	return 0;
}

static int ir_spi_chardev_close(struct inode *inode, struct file *file)
{
	struct ir_spi_data *idata = file->private_data;

	if (!idata)
		return 0;

	mutex_lock(&idata->mutex);
	if (idata->nusers)
		idata->nusers--;

	/*
	 * Check if someone else is using the driver; if not, reset
	 * length and frequency values to defaults.
	 */
	if (!idata->nusers) {
		idata->xfer.len = 0;
		idata->xfer.speed_hz = IR_SPI_DEFAULT_FREQUENCY;
	}
	mutex_unlock(&idata->mutex);

	return 0;
}

static long ir_spi_chardev_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	struct ir_spi_data *idata = file->private_data;
	__u32 p;
	s32 ret;

	switch (cmd) {
	case LIRC_SET_SEND_MODE: {
		void *new;

		ret = get_user(p, (__u32 __user *)arg);
		if (ret)
			return ret;

		if (p > IR_SPI_MAX_DATA_BUFFER)
			return -EINVAL;

		mutex_lock(&idata->mutex);

		/*
		 * The user is trying to set the same length as the
		 * current value.
		 */
		if (idata->xfer.len == p) {
			mutex_unlock(&idata->mutex);
			return 0;
		}

		/*
		 * Multiple users must use the driver with the same
		 * data length; otherwise return -EPERM.
		 */
		if (idata->nusers > 1) {
			mutex_unlock(&idata->mutex);
			return -EPERM;
		}

		if (p == 0) {
			idata->xfer.len = 0;
			mutex_unlock(&idata->mutex);
			return 0;
		}

		if (p > idata->buffer_size || !idata->buffer) {
			new = kmalloc(p, GFP_KERNEL | GFP_DMA);
			if (!new) {
				mutex_unlock(&idata->mutex);
				return -ENOMEM;
			}
			dev_dbg(&idata->spi->dev,
				"realloc buffer: %zu -> %u\n",
				idata->buffer_size, p);
			kfree(idata->buffer);
			idata->buffer = new;
			idata->buffer_size = p;
		}

		idata->xfer.len = p;
		mutex_unlock(&idata->mutex);

		return 0;
	}
	}

	return -EINVAL;
}

static const struct file_operations ir_spi_fops = {
	.owner = THIS_MODULE,
	.write = ir_spi_chardev_write,
	.open = ir_spi_chardev_open,
	.release = ir_spi_chardev_close,
	.llseek = noop_llseek,
	.unlocked_ioctl = ir_spi_chardev_ioctl,
	.compat_ioctl = ir_spi_chardev_ioctl,
};

static struct miscdevice ir_spi_dev_drv = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ir_spi",
	.fops = &ir_spi_fops,
	.nodename = "ir_spi",
	.mode = 0666,
};

static int ir_spi_probe(struct spi_device *spi)
{
	struct ir_spi_data *idata;
	u8 *buffer;
	int ret;

	idata = devm_kzalloc(&spi->dev, sizeof(*idata), GFP_KERNEL);
	if (!idata)
		return -ENOMEM;

	mutex_init(&idata->mutex);

	idata->spi = spi;
	spi_set_drvdata(spi, idata);

	idata->xfer.bits_per_word = IR_SPI_BIT_PER_WORD;
	idata->xfer.speed_hz = IR_SPI_DEFAULT_FREQUENCY;
	buffer = kmalloc(IR_SPI_DATA_BUFFER, GFP_KERNEL | GFP_DMA);
	if (!buffer)
		return -ENOMEM;

	idata->buffer = buffer;
	idata->buffer_size = IR_SPI_DATA_BUFFER;
	ir_spi_data_g = idata;

	ret = misc_register(&ir_spi_dev_drv);
	if (ret) {
		ir_spi_data_g = NULL;
		kfree(idata->buffer);
		idata->buffer = NULL;
		idata->buffer_size = 0;
		return ret;
	}

	return 0;
}

static int ir_spi_remove(struct spi_device *spi)
{
	struct ir_spi_data *idata = spi_get_drvdata(spi);

	misc_deregister(&ir_spi_dev_drv);

	mutex_lock(&idata->mutex);
	ir_spi_data_g = NULL;
	kfree(idata->buffer);
	idata->buffer = NULL;
	idata->buffer_size = 0;
	mutex_unlock(&idata->mutex);

	return 0;
}

static const struct of_device_id ir_spi_of_match[] = {
	{ .compatible = "ir-spi" },
	{},
};
MODULE_DEVICE_TABLE(of, ir_spi_of_match);

static struct spi_driver ir_spi_driver = {
	.probe = ir_spi_probe,
	.remove = ir_spi_remove,
	.driver = {
		.name = IR_SPI_DRIVER_NAME,
		.of_match_table = ir_spi_of_match,
	},
};

module_spi_driver(ir_spi_driver);

MODULE_AUTHOR("Andi Shyti <andi.shyti@samsung.com>");
MODULE_DESCRIPTION("Xiaomi SPI IR LED");
MODULE_LICENSE("GPL v2");
