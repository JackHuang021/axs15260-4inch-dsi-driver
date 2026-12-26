// SPDX-License-Identifier: GPL-2.0
/*
 * AXS15260 / AXS15260D touchscreen driver
 *
 * The controller sits on TWI12 (address 0x3B) on the Orange Pi Zero 3W.
 * Touch reports are read as a plain 32-byte I2C read, with no register
 * address; the vendor TWI engine mode handles that transfer.
 *
 * When linked to the DSI panel via DT "panel = <&panel>;" (TDDI mode),
 * registers as a DRM panel follower so gesture wakeup (reg 0x10 = 0x01)
 * is armed before display sleep and TP_RST is synced on wake.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
#include <drm/drm_panel.h>
#endif

#define AXS15260_MAX_TOUCH	5
#define AXS15260_POINT_LEN	6
#define AXS15260_BUF_LEN	(2 + AXS15260_MAX_TOUCH * AXS15260_POINT_LEN)

#define AXS15260_REG_VERSION	0x0c
#define AXS15260_REG_GESTURE	0x10

#define AXS15260_DEFAULT_POLL_MS	20

/*
 * Allwinner A733 (sun60iw2) DSI1 register offsets used to send DCS 0x28/0x10
 * while keeping HSTX video / V-Sync alive.  The vendor dsi_dcs_wr() overwrites
 * dsi_inst_jump_sel with DSI_START_LPTX and never restores HSTX, stopping
 * V-Sync before AXS15260D can finish entering low-power touch monitoring.
 */
#define SUNXI_DSI_GCTL			0x000
#define SUNXI_DSI_GCTL_EN		BIT(0)
#define SUNXI_DSI_BASIC_CTL0		0x010
#define SUNXI_DSI_BASIC_CTL0_INST_ST	BIT(0)
#define SUNXI_DSI_BASIC_SIZE0		0x018
#define SUNXI_DSI_BASIC_SIZE1		0x01c
#define SUNXI_DSI_INST_JUMP_SEL		0x048
#define SUNXI_DSI_START_LPTX		0x000f0004
#define SUNXI_DSI_CMD_CTL		0x200
#define SUNXI_DSI_DEBUG_VIDEO0		0x2e0
#define SUNXI_DSI_CMD_TX		0x300
#define SUNXI_DSI_DCS_DISPOFF_PKT	0x06002805	/* DT=0x05, 0x28, ECC=0x06 */
#define SUNXI_DSI_DCS_SLPIN_PKT		0x2c001005	/* DT=0x05, 0x10, ECC=0x2c */

static bool gesture_wakeup = true;
module_param(gesture_wakeup, bool, 0644);
MODULE_PARM_DESC(gesture_wakeup, "Keep TP alive with gesture wakeup during display sleep");

struct axs15260_ts {
	struct i2c_client *client;
	struct input_dev *input;
	struct input_dev *wakeup_input;
	struct gpio_desc *reset;
	void __iomem *dsi_base;
	struct touchscreen_properties prop;
	struct mutex lock;
	struct delayed_work poll_work;
	struct work_struct resume_work;
	unsigned int poll_interval;
	unsigned long active;
	unsigned long wakeup_ready_jiffies;
	unsigned long last_wakeup_jiffies;
	int irq;
	bool irq_enabled;
	bool opened;
	bool suspended;
	bool version_read;
	bool is_panel_follower;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	struct drm_panel_follower panel_follower;
#endif
	u8 buf[AXS15260_BUF_LEN];
};

static void axs15260_irq_enable(struct axs15260_ts *ts)
{
	if (ts->irq > 0 && !ts->irq_enabled) {
		enable_irq(ts->irq);
		ts->irq_enabled = true;
	}
}

static void axs15260_irq_disable(struct axs15260_ts *ts)
{
	if (ts->irq > 0 && ts->irq_enabled) {
		disable_irq(ts->irq);
		ts->irq_enabled = false;
	}
}

static int axs15260_read(struct axs15260_ts *ts, u8 *buf, size_t len)
{
	struct i2c_client *client = ts->client;
	int ret;

	mutex_lock(&ts->lock);
	ret = i2c_master_recv(client, buf, len);
	mutex_unlock(&ts->lock);

	if (ret < 0)
		return ret;
	return ret == len ? 0 : -EIO;
}

static int axs15260_write_gesture(struct axs15260_ts *ts, u8 enable)
{
	struct i2c_client *client = ts->client;
	u8 cmd[2] = { AXS15260_REG_GESTURE, enable };
	int ret;

	mutex_lock(&ts->lock);
	ret = i2c_master_send(client, cmd, sizeof(cmd));
	mutex_unlock(&ts->lock);

	if (ret < 0)
		return ret;
	return ret == sizeof(cmd) ? 0 : -EIO;
}

static void axs15260_sunxi_dsi_send_dcs(struct axs15260_ts *ts, u32 pkt)
{
	u32 gctl, ctl0, jump_sel, cmd_ctl, size0, size1;
	u32 vsa, vbp, vact, vt, vfp_start, line;
	int i;

	if (!ts->dsi_base)
		return;

	gctl = readl(ts->dsi_base + SUNXI_DSI_GCTL);
	if (!(gctl & SUNXI_DSI_GCTL_EN))
		return;

	/*
	 * Wait for the VFP blanking window so pausing HSTX does not interrupt
	 * an active HS pixel line and leave the panel mid-packet.
	 */
	size0 = readl(ts->dsi_base + SUNXI_DSI_BASIC_SIZE0);
	size1 = readl(ts->dsi_base + SUNXI_DSI_BASIC_SIZE1);
	vsa = size0 & 0xfff;
	vbp = (size0 >> 16) & 0xfff;
	vact = size1 & 0xfff;
	vt = (size1 >> 16) & 0x1fff;
	vfp_start = vsa + vbp + vact;

	if (vt > vfp_start + 20) {
		for (i = 0; i < 250; i++) {
			line = readl(ts->dsi_base + SUNXI_DSI_DEBUG_VIDEO0) &
			       0x1fff;
			if (line >= vfp_start + 5 && line < vt - 15)
				break;
			usleep_range(80, 120);
		}
	}

	jump_sel = readl(ts->dsi_base + SUNXI_DSI_INST_JUMP_SEL);

	/*
	 * Clearing inst_st alone does not abort an active HSTX video loop on
	 * Allwinner dsi_v1; pulse dsi_en (as dsi_dcs_rd() does) during VFP
	 * blanking so the state machine returns cleanly to LP-11 before LPTX.
	 */
	ctl0 = readl(ts->dsi_base + SUNXI_DSI_BASIC_CTL0);
	writel(ctl0 & ~SUNXI_DSI_BASIC_CTL0_INST_ST,
	       ts->dsi_base + SUNXI_DSI_BASIC_CTL0);
	writel(gctl & ~SUNXI_DSI_GCTL_EN, ts->dsi_base + SUNXI_DSI_GCTL);
	udelay(50);
	writel(gctl | SUNXI_DSI_GCTL_EN, ts->dsi_base + SUNXI_DSI_GCTL);

	/* Transmit 4-byte LP DCS short packet (header + ECC) */
	writel(pkt, ts->dsi_base + SUNXI_DSI_CMD_TX);
	cmd_ctl = readl(ts->dsi_base + SUNXI_DSI_CMD_CTL);
	cmd_ctl = (cmd_ctl & ~0xffU) | 3;
	writel(cmd_ctl, ts->dsi_base + SUNXI_DSI_CMD_CTL);

	writel(SUNXI_DSI_START_LPTX, ts->dsi_base + SUNXI_DSI_INST_JUMP_SEL);
	ctl0 = readl(ts->dsi_base + SUNXI_DSI_BASIC_CTL0);
	writel(ctl0 & ~SUNXI_DSI_BASIC_CTL0_INST_ST,
	       ts->dsi_base + SUNXI_DSI_BASIC_CTL0);
	writel(ctl0 | SUNXI_DSI_BASIC_CTL0_INST_ST,
	       ts->dsi_base + SUNXI_DSI_BASIC_CTL0);

	for (i = 0; i < 500; i++) {
		if (!(readl(ts->dsi_base + SUNXI_DSI_BASIC_CTL0) &
		      SUNXI_DSI_BASIC_CTL0_INST_ST))
			break;
		udelay(10);
	}
	if (i == 500)
		dev_warn(&ts->client->dev,
			 "DSI LPTX timeout for pkt 0x%08x\n", pkt);

	/* Resume HSTX video mode so V-Sync keeps clocking AXS15260D */
	writel(jump_sel, ts->dsi_base + SUNXI_DSI_INST_JUMP_SEL);
	ctl0 = readl(ts->dsi_base + SUNXI_DSI_BASIC_CTL0);
	writel(ctl0 & ~SUNXI_DSI_BASIC_CTL0_INST_ST,
	       ts->dsi_base + SUNXI_DSI_BASIC_CTL0);
	writel(ctl0 | SUNXI_DSI_BASIC_CTL0_INST_ST,
	       ts->dsi_base + SUNXI_DSI_BASIC_CTL0);
}

static void axs15260_sunxi_panel_sleep(struct axs15260_ts *ts,
				       unsigned int slpin_wait_ms)
{
	u32 gctl, ctl0;

	if (!ts->dsi_base)
		return;

	axs15260_sunxi_dsi_send_dcs(ts, SUNXI_DSI_DCS_DISPOFF_PKT);
	msleep(50);
	axs15260_sunxi_dsi_send_dcs(ts, SUNXI_DSI_DCS_SLPIN_PKT);
	msleep(slpin_wait_ms);

	/*
	 * Stop DSI1 cleanly before sunxi_drm_dsi_encoder_atomic_disable()
	 * disables DISPLL and powers off the PHY; otherwise cutting the PHY
	 * mid-HS-video glitches AXS15260D out of low-power touch monitoring.
	 */
	gctl = readl(ts->dsi_base + SUNXI_DSI_GCTL);
	if (gctl & SUNXI_DSI_GCTL_EN) {
		ctl0 = readl(ts->dsi_base + SUNXI_DSI_BASIC_CTL0);
		writel(ctl0 & ~SUNXI_DSI_BASIC_CTL0_INST_ST,
		       ts->dsi_base + SUNXI_DSI_BASIC_CTL0);
		writel(gctl & ~SUNXI_DSI_GCTL_EN,
		       ts->dsi_base + SUNXI_DSI_GCTL);
	}
}

static void axs15260_read_version(struct axs15260_ts *ts)
{
	struct i2c_client *client = ts->client;
	u8 reg = AXS15260_REG_VERSION;
	u8 val[2];
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = 1,
			.buf = &reg,
		}, {
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = sizeof(val),
			.buf = val,
		},
	};
	int attempt, ret = -EIO;

	for (attempt = 0; attempt < 15; attempt++) {
		if (READ_ONCE(ts->suspended))
			return;

		mutex_lock(&ts->lock);
		ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
		mutex_unlock(&ts->lock);

		if (ret == ARRAY_SIZE(msgs)) {
			dev_info(&client->dev, "firmware version 0x%04x\n",
				 (val[0] << 8) | val[1]);
			return;
		}
		msleep(100);
	}

	dev_warn(&client->dev, "failed to read firmware version: %d\n", ret);
}

static void axs15260_reset(struct axs15260_ts *ts, bool abort_on_suspend)
{
	unsigned int i;

	if (!ts->reset)
		return;

	/* Active-low reset: hold low for 20 ms, then release. */
	gpiod_set_value_cansleep(ts->reset, 0);
	msleep(20);
	gpiod_set_value_cansleep(ts->reset, 1);

	for (i = 0; i < 6; i++) {
		if (abort_on_suspend && READ_ONCE(ts->suspended))
			return;
		msleep(100);
	}
}

static void axs15260_release_all(struct axs15260_ts *ts)
{
	unsigned int i;

	for (i = 0; i < AXS15260_MAX_TOUCH; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
	}

	ts->active = 0;
	input_report_key(ts->input, BTN_TOUCH, 0);
	input_sync(ts->input);
}

static void axs15260_report(struct axs15260_ts *ts)
{
	u8 *buf = ts->buf;
	unsigned long active = 0;
	bool changed = false;
	int i, points;
	int ret;

	ret = axs15260_read(ts, buf, sizeof(ts->buf));
	if (ret)
		return;

	/*
	 * Periodic idle ESD heartbeat (0x00 0xFF, every ~500 ms with no touch)
	 * doubles as a safety net to clear any stuck slot if an UP packet was
	 * ever missed.
	 */
	if (buf[0] == 0x00 && buf[1] == 0xff) {
		if (ts->active)
			axs15260_release_all(ts);
		return;
	}

	/*
	 * Ignore invalid/non-touch frames (e.g. all-0xFF frames emitted ~8 ms
	 * after each valid touch report on older firmware such as 0x0007) in
	 * IRQ mode, matching the vendor driver. Only release active slots here
	 * in polling mode, where a brief UP frame may be missed between polls.
	 */
	if (buf[0] != 0 || (buf[1] >> 4)) {
		if (ts->irq <= 0 && ts->active)
			axs15260_release_all(ts);
		return;
	}

	points = buf[1] & 0x0f;
	if (points > AXS15260_MAX_TOUCH) {
		if (ts->irq <= 0 && ts->active)
			axs15260_release_all(ts);
		return;
	}

	for (i = 0; i < points; i++) {
		const u8 *p = &buf[2 + i * AXS15260_POINT_LEN];
		unsigned int id = p[2] >> 4;
		unsigned int event = p[0] >> 6;
		unsigned int x = ((p[0] & 0x0f) << 8) | p[1];
		unsigned int y = ((p[2] & 0x0f) << 8) | p[3];
		unsigned int pressure = p[4];
		unsigned int area = p[5] >> 4;

		if (id >= AXS15260_MAX_TOUCH)
			continue;

		input_mt_slot(ts->input, id);

		if (event != 0 && event != 2) {	/* up / invalid */
			input_mt_report_slot_state(ts->input,
						   MT_TOOL_FINGER, false);
			changed = true;
			continue;
		}

		/* event 0 = down, event 2 = contact */
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(ts->input, &ts->prop, x, y, true);
		input_report_abs(ts->input, ABS_MT_PRESSURE,
				 pressure ? pressure : 0x3f);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR,
				 area ? area : 0x09);
		active |= BIT(id);
		changed = true;
	}

	/* Release slots that dropped out of the packet. */
	for (i = 0; i < AXS15260_MAX_TOUCH; i++) {
		if ((ts->active & BIT(i)) && !(active & BIT(i))) {
			input_mt_slot(ts->input, i);
			input_mt_report_slot_state(ts->input,
						   MT_TOOL_FINGER, false);
			changed = true;
		}
	}

	if (ts->active != active)
		changed = true;
	ts->active = active;

	/* Report continuously while touched, once on release. */
	if (changed || active) {
		input_report_key(ts->input, BTN_TOUCH, active != 0);
		input_sync(ts->input);
	}
}

static void axs15260_report_wakeup(struct axs15260_ts *ts)
{
	u8 *buf = ts->buf;
	int ret;

	if (time_before(jiffies, ts->wakeup_ready_jiffies))
		return;

	if (time_before(jiffies, ts->last_wakeup_jiffies + msecs_to_jiffies(500)))
		return;

	if (ts->dsi_base &&
	    (readl(ts->dsi_base + SUNXI_DSI_GCTL) & SUNXI_DSI_GCTL_EN))
		return; /* Ignore LCD_RST edge while display is already waking */

	ret = axs15260_read(ts, buf, sizeof(ts->buf));
	if (!ret && buf[0] == 0x00 && buf[1] == 0xff)
		return; /* Ignore trailing ESD heartbeat packets */

	ts->last_wakeup_jiffies = jiffies;
	dev_info(&ts->client->dev, "touch wakeup IRQ triggered\n");

	if (ts->wakeup_input) {
		input_report_key(ts->wakeup_input, KEY_WAKEUP, 1);
		input_sync(ts->wakeup_input);
		input_report_key(ts->wakeup_input, KEY_WAKEUP, 0);
		input_sync(ts->wakeup_input);
	}
}

static irqreturn_t axs15260_irq(int irq, void *data)
{
	struct axs15260_ts *ts = data;

	if (READ_ONCE(ts->suspended)) {
		if (gesture_wakeup)
			axs15260_report_wakeup(ts);
	} else {
		axs15260_report(ts);
	}

	return IRQ_HANDLED;
}

static void axs15260_poll(struct work_struct *work)
{
	struct axs15260_ts *ts = container_of(work, struct axs15260_ts,
					      poll_work.work);

	if (READ_ONCE(ts->suspended) || !ts->opened)
		return;

	axs15260_report(ts);

	schedule_delayed_work(&ts->poll_work,
			      msecs_to_jiffies(ts->poll_interval));
}

static void axs15260_resume_work(struct work_struct *work)
{
	struct axs15260_ts *ts = container_of(work, struct axs15260_ts,
					      resume_work);

	if (ts->irq > 0)
		axs15260_irq_disable(ts);

	/*
	 * On 6.6 kernels panel_prepared fires before sunxi-drm enables DSI
	 * video output; wait briefly so DSI video is up before resetting TP.
	 */
	msleep(150);
	if (READ_ONCE(ts->suspended))
		return;

	axs15260_reset(ts, true);
	if (READ_ONCE(ts->suspended))
		return;

	if (!ts->version_read) {
		axs15260_read_version(ts);
		ts->version_read = true;
	}

	if (ts->irq > 0) {
		axs15260_irq_enable(ts);
		axs15260_report(ts);
	} else if (ts->opened) {
		schedule_delayed_work(&ts->poll_work, 0);
	}
}

static void axs15260_do_suspend(struct axs15260_ts *ts, bool assert_reset)
{
	WRITE_ONCE(ts->suspended, true);
	cancel_work_sync(&ts->resume_work);

	if (gesture_wakeup && ts->irq > 0) {
		int ret;

		/* Block spurious wakeups during the 0x10/0x28/0x10 transition */
		ts->wakeup_ready_jiffies = jiffies + msecs_to_jiffies(2000);
		axs15260_release_all(ts);

		ret = axs15260_write_gesture(ts, 1);
		if (ret)
			dev_warn(&ts->client->dev,
				 "failed to enable gesture mode: %d\n", ret);
		else
			/* Allow TP firmware to latch gesture enable before 0x28/0x10 */
			msleep(50);

		/*
		 * Send DISPOFF (0x28) + SLPIN (0x10) while preserving V-Sync
		 * for 600 ms so AXS15260D enters low-power touch monitoring
		 * before sunxi_drm_dsi shuts down the DSI PHY.
		 */
		axs15260_sunxi_panel_sleep(ts, 600);

		ts->wakeup_ready_jiffies = jiffies + msecs_to_jiffies(300);
		axs15260_irq_enable(ts);
		return;
	}

	if (ts->irq > 0)
		axs15260_irq_disable(ts);
	else
		cancel_delayed_work_sync(&ts->poll_work);

	axs15260_release_all(ts);
	axs15260_sunxi_panel_sleep(ts, 120);

	if (assert_reset && ts->reset)
		gpiod_set_value_cansleep(ts->reset, 0);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
static int axs15260_panel_wake(struct drm_panel_follower *follower)
{
	struct axs15260_ts *ts = container_of(follower, struct axs15260_ts,
					      panel_follower);

	WRITE_ONCE(ts->suspended, false);
	schedule_work(&ts->resume_work);
	return 0;
}

static int axs15260_panel_sleep(struct drm_panel_follower *follower)
{
	struct axs15260_ts *ts = container_of(follower, struct axs15260_ts,
					      panel_follower);

	axs15260_do_suspend(ts, true);
	return 0;
}

static const struct drm_panel_follower_funcs axs15260_panel_follower_funcs = {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
	.panel_enabled = axs15260_panel_wake,
	.panel_disabling = axs15260_panel_sleep,
#else
	.panel_prepared = axs15260_panel_wake,
	.panel_unpreparing = axs15260_panel_sleep,
#endif
};
#endif

static int axs15260_input_open(struct input_dev *input)
{
	struct axs15260_ts *ts = input_get_drvdata(input);

	ts->opened = true;

	if (!ts->irq && !READ_ONCE(ts->suspended))
		schedule_delayed_work(&ts->poll_work, 0);

	return 0;
}

static void axs15260_input_close(struct input_dev *input)
{
	struct axs15260_ts *ts = input_get_drvdata(input);

	ts->opened = false;

	if (!ts->irq)
		cancel_delayed_work_sync(&ts->poll_work);
}

static int axs15260_input_setup(struct axs15260_ts *ts)
{
	struct device *dev = &ts->client->dev;
	struct input_dev *input;
	struct input_dev *wakeup_input;
	int ret;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	ts->input = input;
	input_set_drvdata(input, ts);

	input->name = "axs15260-touch";
	input->phys = "axs15260/input0";
	input->id.bustype = BUS_I2C;
	input->dev.parent = dev;

	input->open = axs15260_input_open;
	input->close = axs15260_input_close;

	input_set_capability(input, EV_KEY, BTN_TOUCH);
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, 479, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, 799, 0, 0);
	input_set_abs_params(input, ABS_MT_PRESSURE, 0, 255, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);

	input_mt_init_slots(input, AXS15260_MAX_TOUCH, INPUT_MT_DIRECT);
	touchscreen_parse_properties(input, true, &ts->prop);

	ret = input_register_device(input);
	if (ret) {
		dev_err(dev, "failed to register input device: %d\n", ret);
		return ret;
	}

	/*
	 * Register a dedicated key-only input device for screen-off touch
	 * wakeup.  Wayland compositors such as GNOME Mutter close touchscreen
	 * devices (ID_INPUT_TOUCHSCREEN) while the display is in DPMS off,
	 * but keep key devices (ID_INPUT_KEY) open so KEY_WAKEUP resets idle
	 * state and wakes the display cleanly.
	 */
	wakeup_input = devm_input_allocate_device(dev);
	if (!wakeup_input)
		return -ENOMEM;

	ts->wakeup_input = wakeup_input;
	wakeup_input->name = "axs15260-wakeup";
	wakeup_input->phys = "axs15260/input1";
	wakeup_input->id.bustype = BUS_I2C;
	wakeup_input->dev.parent = dev;

	input_set_capability(wakeup_input, EV_KEY, KEY_WAKEUP);

	ret = input_register_device(wakeup_input);
	if (ret) {
		dev_err(dev, "failed to register wakeup input device: %d\n",
			ret);
		return ret;
	}

	return 0;
}

static int axs15260_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct axs15260_ts *ts;
	unsigned long irq_flags = IRQF_ONESHOT | IRQF_TRIGGER_FALLING;
	u32 dsi_reg = 0;
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->client = client;
	ts->irq = client->irq;
	ts->poll_interval = AXS15260_DEFAULT_POLL_MS;
	mutex_init(&ts->lock);
	INIT_DELAYED_WORK(&ts->poll_work, axs15260_poll);
	INIT_WORK(&ts->resume_work, axs15260_resume_work);
	i2c_set_clientdata(client, ts);

	device_property_read_u32(dev, "poll-interval-ms", &ts->poll_interval);
	if (ts->poll_interval < 5)
		ts->poll_interval = 5;

	if (!device_property_read_u32(dev, "allwinner,dsi-reg", &dsi_reg) &&
	    dsi_reg) {
		ts->dsi_base = devm_ioremap(dev, dsi_reg, 0x400);
		if (!ts->dsi_base)
			return -ENOMEM;
	}

	/* Request the line as an output; GPIOD_ASIS leaves the pin an
	 * input, so the reset pulse would never be driven.
	 */
	ts->reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ts->reset))
		return dev_err_probe(dev, PTR_ERR(ts->reset),
				     "failed to get reset GPIO\n");

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	if (drm_is_panel_follower(dev)) {
		ts->is_panel_follower = true;
		ts->suspended = true;
		irq_flags |= IRQF_NO_AUTOEN;
	}
#endif

	if (!ts->is_panel_follower) {
		axs15260_reset(ts, false);
		axs15260_read_version(ts);
		ts->version_read = true;
	}

	ret = axs15260_input_setup(ts);
	if (ret)
		return ret;

	if (ts->irq > 0) {
		ret = devm_request_threaded_irq(dev, ts->irq, NULL,
						axs15260_irq, irq_flags,
						"axs15260", ts);
		if (ret) {
			dev_err(dev, "failed to request IRQ %d: %d\n",
				ts->irq, ret);
			return ret;
		}

		if (!ts->is_panel_follower) {
			ts->irq_enabled = true;
			axs15260_report(ts);
		}
		dev_info(dev, "using threaded IRQ %d\n", ts->irq);
	} else {
		dev_info(dev, "no interrupt, polling every %u ms\n",
			 ts->poll_interval);
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	if (ts->is_panel_follower) {
		ts->panel_follower.funcs = &axs15260_panel_follower_funcs;
		ret = devm_drm_panel_add_follower(dev, &ts->panel_follower);
		if (ret)
			return dev_err_probe(dev, ret,
					     "failed to register panel follower\n");
	}
#endif

	dev_info(dev, "AXS15260 touchscreen ready (%ux%u, %d slots%s)\n",
		 ts->prop.max_x + 1, ts->prop.max_y + 1, AXS15260_MAX_TOUCH,
		 ts->is_panel_follower ? ", panel follower" : "");

	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
static void axs15260_remove(struct i2c_client *client)
#else
static int axs15260_remove(struct i2c_client *client)
#endif
{
	struct axs15260_ts *ts = i2c_get_clientdata(client);

	WRITE_ONCE(ts->suspended, true);
	cancel_work_sync(&ts->resume_work);
	cancel_delayed_work_sync(&ts->poll_work);
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
	return 0;
#endif
}

static int __maybe_unused axs15260_suspend(struct device *dev)
{
	struct axs15260_ts *ts = dev_get_drvdata(dev);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	if (ts->is_panel_follower)
		return 0;
#endif

	axs15260_do_suspend(ts, false);
	return 0;
}

static int __maybe_unused axs15260_resume(struct device *dev)
{
	struct axs15260_ts *ts = dev_get_drvdata(dev);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	if (ts->is_panel_follower)
		return 0;
#endif

	WRITE_ONCE(ts->suspended, false);
	axs15260_reset(ts, false);

	if (ts->irq > 0)
		axs15260_irq_enable(ts);
	else if (ts->opened)
		schedule_delayed_work(&ts->poll_work, 0);

	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 17, 0)
static const struct dev_pm_ops axs15260_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(axs15260_suspend, axs15260_resume)
};
#else
static SIMPLE_DEV_PM_OPS(axs15260_pm_ops, axs15260_suspend, axs15260_resume);
#endif

static const struct i2c_device_id axs15260_id[] = {
	{ "axs15260", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, axs15260_id);

static const struct of_device_id axs15260_of_match[] = {
	{ .compatible = "axs,axs15260" },
	{ }
};
MODULE_DEVICE_TABLE(of, axs15260_of_match);

static struct i2c_driver axs15260_driver = {
	.driver = {
		.name = "axs15260-ts",
		.of_match_table = axs15260_of_match,
		.pm = &axs15260_pm_ops,
	},
	/*
	 * Kernels older than 6.3 use the two-argument .probe callback and
	 * the one-argument .probe_new variant instead.
	 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	.probe = axs15260_probe,
#else
	.probe_new = axs15260_probe,
#endif
	.remove = axs15260_remove,
	.id_table = axs15260_id,
};
module_i2c_driver(axs15260_driver);

MODULE_DESCRIPTION("AXS15260 touchscreen driver");
MODULE_LICENSE("GPL");
