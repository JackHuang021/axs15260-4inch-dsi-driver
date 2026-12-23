// SPDX-License-Identifier: GPL-2.0
/*
 * AXS panel MCU (PY32F002A, I2C 0x45) backlight and reset controller.
 *
 * Plain 32-byte I2C reads return the register window starting at 0x00;
 * writes are 2-byte frames [reg, val].
 *
 *   0x00  BRIGHTNESS  (0..100%)
 *   0x01  LCD_RST     (0: hold reset, 1: 20ms pulse & release)
 *   0x02  TP_RST      (0: hold reset, 1: 20ms pulse & release)
 *   0x10  DEVICE_ID   (0x50)
 */

#include <linux/backlight.h>
#include <linux/err.h>
#include <linux/fb.h>
#include <linux/gpio/driver.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/version.h>

#define AXS_MCU_REG_BRIGHTNESS	0x00
#define AXS_MCU_REG_LCD_RST	0x01
#define AXS_MCU_REG_TP_RST	0x02
#define AXS_MCU_REG_RESET_ALL	0x03
#define AXS_MCU_REG_DEVICE_ID	0x10
#define AXS_MCU_REG_FW_VERSION	0x11
#define AXS_MCU_REG_STATUS	0x12

#define AXS_MCU_RX_WINDOW	32
#define AXS_MCU_NUM_GPIOS	2

struct axs_panel_mcu {
	struct i2c_client *client;
	struct mutex lock;
	struct gpio_chip gc;
	struct backlight_device *bl;
};

static int axs_mcu_write(struct axs_panel_mcu *mcu, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	int ret;

	mutex_lock(&mcu->lock);
	ret = i2c_master_send(mcu->client, buf, sizeof(buf));
	mutex_unlock(&mcu->lock);

	if (ret < 0)
		return ret;
	return ret == sizeof(buf) ? 0 : -EIO;
}

static int axs_mcu_read(struct axs_panel_mcu *mcu, u8 reg, u8 *val)
{
	struct i2c_client *client = mcu->client;
	u8 buf[AXS_MCU_RX_WINDOW];
	int ret;

	if (reg >= AXS_MCU_RX_WINDOW)
		return -EINVAL;

	/* Plain read of full register window from 0x00 (no register-pointer write). */
	mutex_lock(&mcu->lock);
	ret = i2c_master_recv(client, buf, sizeof(buf));
	mutex_unlock(&mcu->lock);

	if (ret < 0)
		return ret;
	if (ret != sizeof(buf))
		return -EIO;

	*val = buf[reg];
	return 0;
}

static const u8 axs_mcu_reset_reg[AXS_MCU_NUM_GPIOS] = {
	AXS_MCU_REG_LCD_RST,
	AXS_MCU_REG_TP_RST,
};

static int axs_mcu_gpio_get(struct gpio_chip *gc, unsigned int offset)
{
	struct axs_panel_mcu *mcu = gpiochip_get_data(gc);
	u8 val;
	int ret;

	if (offset >= AXS_MCU_NUM_GPIOS)
		return -EINVAL;

	ret = axs_mcu_read(mcu, axs_mcu_reset_reg[offset], &val);
	if (ret)
		return ret;

	return !!(val & 1);
}

static int axs_mcu_gpio_set_val(struct gpio_chip *gc, unsigned int offset,
				int value)
{
	struct axs_panel_mcu *mcu = gpiochip_get_data(gc);

	if (offset >= AXS_MCU_NUM_GPIOS)
		return -EINVAL;

	return axs_mcu_write(mcu, axs_mcu_reset_reg[offset], !!value);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
static int axs_mcu_gpio_set(struct gpio_chip *gc, unsigned int offset,
			    int value)
{
	return axs_mcu_gpio_set_val(gc, offset, value);
}
#else
static void axs_mcu_gpio_set(struct gpio_chip *gc, unsigned int offset,
			     int value)
{
	axs_mcu_gpio_set_val(gc, offset, value);
}
#endif

static int axs_mcu_gpio_direction_output(struct gpio_chip *gc,
					 unsigned int offset, int value)
{
	return axs_mcu_gpio_set_val(gc, offset, value);
}

static int axs_mcu_gpio_get_direction(struct gpio_chip *gc,
				      unsigned int offset)
{
	return GPIO_LINE_DIRECTION_OUT;
}

static int axs_mcu_backlight_update_status(struct backlight_device *bl)
{
	struct axs_panel_mcu *mcu = bl_get_data(bl);
	int brightness = backlight_get_brightness(bl);

	if (brightness < 0)
		brightness = 0;
	if (brightness > 100)
		brightness = 100;

	return axs_mcu_write(mcu, AXS_MCU_REG_BRIGHTNESS, brightness);
}

static const struct backlight_ops axs_mcu_backlight_ops = {
	.update_status = axs_mcu_backlight_update_status,
};

static int axs_panel_mcu_probe(struct i2c_client *client)
{
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = 100,
		.brightness = 100,
	};
	struct axs_panel_mcu *mcu;
	struct backlight_device *bl;
	u8 id;
	int ret;

	mcu = devm_kzalloc(&client->dev, sizeof(*mcu), GFP_KERNEL);
	if (!mcu)
		return -ENOMEM;

	mcu->client = client;
	mutex_init(&mcu->lock);
	i2c_set_clientdata(client, mcu);

	ret = axs_mcu_read(mcu, AXS_MCU_REG_DEVICE_ID, &id);
	if (ret)
		return dev_err_probe(&client->dev, ret,
				     "failed to read MCU device ID\n");
	dev_info(&client->dev, "AXS panel MCU ID 0x%02x\n", id);

	mcu->gc.parent = &client->dev;
	mcu->gc.label = "axs-panel-mcu";
	mcu->gc.owner = THIS_MODULE;
	mcu->gc.base = -1;
	mcu->gc.ngpio = AXS_MCU_NUM_GPIOS;
	mcu->gc.get = axs_mcu_gpio_get;
	mcu->gc.set = axs_mcu_gpio_set;
	mcu->gc.direction_output = axs_mcu_gpio_direction_output;
	mcu->gc.get_direction = axs_mcu_gpio_get_direction;
	mcu->gc.can_sleep = true;

	ret = devm_gpiochip_add_data(&client->dev, &mcu->gc, mcu);
	if (ret)
		return dev_err_probe(&client->dev, ret,
				     "failed to register gpiochip\n");

	bl = devm_backlight_device_register(&client->dev, "axs-panel-bl",
					    &client->dev, mcu,
					    &axs_mcu_backlight_ops, &props);
	if (IS_ERR(bl))
		return dev_err_probe(&client->dev, PTR_ERR(bl),
				     "failed to register backlight\n");

	mcu->bl = bl;
	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
static void axs_panel_mcu_remove(struct i2c_client *client)
#else
static int axs_panel_mcu_remove(struct i2c_client *client)
#endif
{
	struct axs_panel_mcu *mcu = i2c_get_clientdata(client);

	mutex_destroy(&mcu->lock);
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
	return 0;
#endif
}

static void axs_panel_mcu_shutdown(struct i2c_client *client)
{
	struct axs_panel_mcu *mcu = i2c_get_clientdata(client);

	axs_mcu_write(mcu, AXS_MCU_REG_BRIGHTNESS, 0);
}

static const struct i2c_device_id axs_panel_mcu_id[] = {
	{ "axs-panel-mcu", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, axs_panel_mcu_id);

static const struct of_device_id axs_panel_mcu_of_match[] = {
	{ .compatible = "axs,panel-mcu" },
	{ }
};
MODULE_DEVICE_TABLE(of, axs_panel_mcu_of_match);

static struct i2c_driver axs_panel_mcu_driver = {
	.driver = {
		.name = "axs-panel-mcu",
		.of_match_table = axs_panel_mcu_of_match,
	},
	/*
	 * Kernels older than 6.3 use the two-argument .probe callback and
	 * the one-argument .probe_new variant instead.
	 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	.probe = axs_panel_mcu_probe,
#else
	.probe_new = axs_panel_mcu_probe,
#endif
	.remove = axs_panel_mcu_remove,
	.shutdown = axs_panel_mcu_shutdown,
	.id_table = axs_panel_mcu_id,
};
module_i2c_driver(axs_panel_mcu_driver);

MODULE_DESCRIPTION("AXS panel MCU backlight and reset controller");
MODULE_LICENSE("GPL");
