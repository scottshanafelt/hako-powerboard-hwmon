// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * hwmon driver for the HakoForge Hako-Core Powerboard.
 *
 * The board is a USB CDC ACM device (an ATmega32U4 running an Arduino sketch)
 * that drives three rows of PWM fans, counts their tach pulses and measures the
 * current through four 12 V shunts. It answers one-line text commands with
 * one-line replies; see docs/design.md for the protocol.
 *
 * From top to bottom: receiving, commands, fans, sensors, hwmon, extra sysfs
 * attributes, USB. The power calibration is in hako_power.c.
 */

#include <linux/bits.h>
#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/hwmon-sysfs.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/lockdep.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/usb.h>
#include <linux/usb/cdc.h>
#include <linux/workqueue.h>

#include "hako_power.h"

#define HAKO_DRV_NAME		"hako_powerboard"

/* The board has a stock Arduino Leonardo's IDs; probe tells them apart. */
#define HAKO_VID		0x2341
#define HAKO_PID		0x8036

#define HAKO_NUM_ROWS		3
#define HAKO_BUF_SZ		64

#define HAKO_USB_TMO_MS		1000
#define HAKO_REPLY_TMO_MS	500	/* most replies take 1 ms, W: 75 ms */
#define HAKO_TACH_TMO_MS	2000	/* T: counts pulses for a full second */
#define HAKO_QUIET_MS		1500	/* longer than any reply takes */
#define HAKO_RX_RETRY_MS	100

#define HAKO_POLL_DEFAULT_MS	1000
#define HAKO_POLL_MIN_MS	100
#define HAKO_POLL_MAX_MS	60000
/* Hides one lost reply (it takes up to 5.5 s to recover) but not a dead board. */
#define HAKO_STALE_MS		8000

/* Firmware and hardware differences, decided from the V: reply */
#define HAKO_Q_U_INVERTED	BIT(0)	/* FW 2.2: U: takes 100 - percent */
#define HAKO_Q_P_INVERTED	BIT(1)	/* FW 2.3: P: returns 255 - value */
#define HAKO_Q_J_INVERTED	BIT(2)	/* before HW 2.5: J: 0 = powerboard */

struct hako_reading {
	long val[HAKO_POWER_NUM_CHAN];
	unsigned long updated;		/* jiffies */
	bool valid;
};

struct hako_data {
	struct usb_device *udev;
	struct usb_interface *intf;
	struct device *hwmon_dev;
	u8 ctrl_ifnum;			/* CDC control interface */
	unsigned int tx_pipe;

	/* from V: at probe */
	u8 hw_major, hw_minor;
	u8 fw_major, fw_minor;
	u32 location;
	u32 quirks;

	struct mutex xfer_lock;		/* one command on the wire at a time */
	char *tx_buf;			/* xfer_lock */
	bool out_of_step;		/* xfer_lock; a late reply may follow */
	u8 pwm[HAKO_NUM_ROWS];		/* xfer_lock to write; live, 0-255 */

	struct urb *rx_urb;
	char *rx_buf;
	struct delayed_work rx_retry;	/* restarts rx_urb after an error */
	bool rx_halted;

	/*
	 * The reply to the command in progress. rx_lock guards these; once
	 * reply_done fires, line belongs to the holder of xfer_lock.
	 */
	spinlock_t rx_lock;
	bool awaiting;
	char line[HAKO_BUF_SZ];
	size_t line_len;
	struct completion reply_done;

	/*
	 * Latest sensor values, filled in by poll_work. A fan reading takes the
	 * board a second, so readers never wait for one.
	 */
	struct delayed_work poll_work;
	unsigned int interval_ms;	/* pause between polls */
	bool board_control;		/* the fan switch is on "powerboard" */
	spinlock_t cache_lock;
	struct hako_reading fan;	/* RPM */
	struct hako_reading power;	/* microwatts */
};

/* ---- Receiving ---------------------------------------------------------- */

/* Collect one reply line. Anything that arrives unasked for is dropped. */
static void hako_rx_byte(struct hako_data *data, char c)
{
	if (!data->awaiting || c == '\r')
		return;

	if (c != '\n') {
		/* an overlong line is cut short, which the parsers reject */
		if (data->line_len < sizeof(data->line) - 1)
			data->line[data->line_len++] = c;
		return;
	}

	data->line[data->line_len] = '\0';
	data->awaiting = false;
	complete(&data->reply_done);
}

static void hako_rx_complete(struct urb *urb)
{
	struct hako_data *data = urb->context;
	unsigned long flags;
	int i, ret;

	switch (urb->status) {
	case 0:
		spin_lock_irqsave(&data->rx_lock, flags);
		for (i = 0; i < urb->actual_length; i++)
			hako_rx_byte(data, data->rx_buf[i]);
		spin_unlock_irqrestore(&data->rx_lock, flags);

		ret = usb_submit_urb(urb, GFP_ATOMIC);
		/* -EPERM: hako_rx_stop() is in progress */
		if (!ret || ret == -EPERM || ret == -ENODEV)
			return;
		break;
	case -ECONNRESET:
	case -ENOENT:
	case -ESHUTDOWN:
		/* stopped, or the device is gone */
		return;
	case -EPIPE:
		data->rx_halted = true;
		break;
	}

	/* Resubmitting straight away could spin on a persistent error. */
	schedule_delayed_work(&data->rx_retry,
			      msecs_to_jiffies(HAKO_RX_RETRY_MS));
}

static void hako_rx_retry(struct work_struct *work)
{
	struct hako_data *data = container_of(to_delayed_work(work),
					      struct hako_data, rx_retry);
	int ret = 0;

	if (data->rx_halted)
		ret = usb_clear_halt(data->udev, data->rx_urb->pipe);
	if (!ret) {
		data->rx_halted = false;
		ret = usb_submit_urb(data->rx_urb, GFP_KERNEL);
	}
	if (!ret || ret == -EPERM || ret == -ENODEV)
		return;

	dev_warn_ratelimited(&data->intf->dev,
			     "cannot restart receiving: %d\n", ret);
	schedule_delayed_work(&data->rx_retry,
			      msecs_to_jiffies(HAKO_RX_RETRY_MS));
}

static void hako_rx_stop(struct hako_data *data)
{
	/* once poisoned, neither path above can submit it again */
	usb_poison_urb(data->rx_urb);
	cancel_delayed_work_sync(&data->rx_retry);
}

/* ---- Commands ----------------------------------------------------------- */

static void hako_expect_reply(struct hako_data *data)
{
	spin_lock_irq(&data->rx_lock);
	data->line_len = 0;
	data->awaiting = true;
	reinit_completion(&data->reply_done);
	spin_unlock_irq(&data->rx_lock);
}

static bool hako_wait_reply(struct hako_data *data, unsigned int timeout_ms)
{
	if (wait_for_completion_timeout(&data->reply_done,
					msecs_to_jiffies(timeout_ms)))
		return true;

	spin_lock_irq(&data->rx_lock);
	data->awaiting = false;
	spin_unlock_irq(&data->rx_lock);
	return false;
}

/*
 * Replies carry no tag saying which command they answer. After a timeout or a
 * reply that made no sense, one may still be on its way, and reading it as the
 * answer to the next command would put every later answer one behind. Let the
 * line go quiet before sending anything else.
 */
static void hako_get_in_step(struct hako_data *data)
{
	int i;

	for (i = 0; i < 5; i++) {
		hako_expect_reply(data);
		if (!hako_wait_reply(data, HAKO_QUIET_MS))
			break;
		dev_dbg(&data->intf->dev, "dropped late reply '%s'\n",
			data->line);
	}
	data->out_of_step = false;
}

static int hako_send(struct hako_data *data, const char *cmd)
{
	size_t len = strlen(cmd);

	/* USB transfer buffers cannot be on the stack */
	memcpy(data->tx_buf, cmd, len);
	return usb_bulk_msg(data->udev, data->tx_pipe, data->tx_buf, len, NULL,
			    HAKO_USB_TMO_MS);
}

/*
 * Send a command and wait for its reply, which is left in data->line. Every
 * command can safely be repeated, so try twice before giving up.
 */
static int hako_transact(struct hako_data *data, const char *cmd)
{
	unsigned int timeout = cmd[0] == 'T' ? HAKO_TACH_TMO_MS :
					       HAKO_REPLY_TMO_MS;
	int tries, ret;

	lockdep_assert_held(&data->xfer_lock);

	for (tries = 0; tries < 2; tries++) {
		if (data->out_of_step)
			hako_get_in_step(data);

		hako_expect_reply(data);
		ret = hako_send(data, cmd);
		if (!ret && hako_wait_reply(data, timeout))
			return 0;

		data->out_of_step = true;
		if (ret && ret != -ETIMEDOUT)
			return ret;
	}
	return -ETIMEDOUT;
}

/* The reply was not in the format this command gets, so it answers another. */
static int hako_bad_reply(struct hako_data *data, const char *cmd)
{
	dev_dbg(&data->intf->dev, "unexpected reply '%s' to %s", data->line,
		cmd);
	data->out_of_step = true;
	return -EPROTO;
}

/* Send a command whose reply is exactly three or four integers. */
static int hako_query_ints(struct hako_data *data, const char *cmd,
			   int *val, int count)
{
	int n, ret, end = 0;

	ret = hako_transact(data, cmd);
	if (ret)
		return ret;

	if (count == 3)
		n = sscanf(data->line, "%d,%d,%d%n",
			   &val[0], &val[1], &val[2], &end);
	else
		n = sscanf(data->line, "%d,%d,%d,%d%n",
			   &val[0], &val[1], &val[2], &val[3], &end);
	if (n != count || data->line[end])
		return hako_bad_reply(data, cmd);
	return 0;
}

/* V: identifies the board: "<hardware>,<firmware>,<location>", as 2.5,2.5,1 */
static int hako_identify(struct hako_data *data)
{
	unsigned int hw_major, hw_minor, fw_major, fw_minor;
	int ret;

	guard(mutex)(&data->xfer_lock);

	ret = hako_transact(data, "V:\n");
	if (ret)
		return ret;
	if (sscanf(data->line, "%u.%u,%u.%u,%u", &hw_major, &hw_minor,
		   &fw_major, &fw_minor, &data->location) != 5 ||
	    max(hw_major, fw_major) > 9 || max(hw_minor, fw_minor) > 99)
		return hako_bad_reply(data, "V:\n");

	data->hw_major = hw_major;
	data->hw_minor = hw_minor;
	data->fw_major = fw_major;
	data->fw_minor = fw_minor;

	if (fw_major == 2 && fw_minor == 2)
		data->quirks |= HAKO_Q_U_INVERTED;
	if (fw_major == 2 && fw_minor == 3)
		data->quirks |= HAKO_Q_P_INVERTED;
	if (hw_major < 2 || (hw_major == 2 && hw_minor < 5))
		data->quirks |= HAKO_Q_J_INVERTED;
	return 0;
}

/* ---- Fan speeds --------------------------------------------------------- */

/* Read the EEPROM defaults. P: replies in the order row 2, row 3, row 1. */
static int hako_read_defaults(struct hako_data *data, u8 row[HAKO_NUM_ROWS])
{
	int raw[HAKO_NUM_ROWS];
	int i, ret;

	ret = hako_query_ints(data, "P:\n", raw, HAKO_NUM_ROWS);
	if (ret)
		return ret;

	for (i = 0; i < HAKO_NUM_ROWS; i++) {
		raw[i] = clamp(raw[i], 0, 255);
		if (data->quirks & HAKO_Q_P_INVERTED)
			raw[i] = 255 - raw[i];
	}
	row[0] = raw[2];
	row[1] = raw[0];
	row[2] = raw[1];
	return 0;
}

static int hako_to_percent(u8 pwm)
{
	return DIV_ROUND_CLOSEST(pwm * 100, 255);
}

/*
 * Send a U: (live) or F: (EEPROM) command with one 0-255 value per row. The
 * board confirms each with a line of text; without one, the fans may not have
 * received it.
 */
static int hako_send_pwm(struct hako_data *data, char op,
			 const u8 row[HAKO_NUM_ROWS])
{
	int pct[HAKO_NUM_ROWS];
	char cmd[24];
	int i;

	for (i = 0; i < HAKO_NUM_ROWS; i++) {
		pct[i] = hako_to_percent(row[i]);
		if (op == 'U' && (data->quirks & HAKO_Q_U_INVERTED))
			pct[i] = 100 - pct[i];
	}

	scnprintf(cmd, sizeof(cmd), "%c:%d,%d,%d\n", op, pct[1], pct[2], pct[0]);
	return hako_transact(data, cmd);
}

/* Set the live speeds to the EEPROM defaults. */
static int hako_apply_defaults(struct hako_data *data)
{
	u8 row[HAKO_NUM_ROWS];
	int ret;

	guard(mutex)(&data->xfer_lock);

	ret = hako_read_defaults(data, row);
	if (!ret)
		ret = hako_send_pwm(data, 'U', row);
	if (!ret)
		memcpy(data->pwm, row, sizeof(row));
	return ret;
}

/* U: always sets all three rows, so the other two are sent as they are. */
static int hako_set_pwm(struct hako_data *data, int channel, long val)
{
	u8 row[HAKO_NUM_ROWS];
	int ret;

	if (val < 0 || val > 255)
		return -EINVAL;

	guard(mutex)(&data->xfer_lock);

	memcpy(row, data->pwm, sizeof(row));
	row[channel] = val;
	ret = hako_send_pwm(data, 'U', row);
	if (!ret)
		WRITE_ONCE(data->pwm[channel], val);
	return ret;
}

static int hako_set_default_pwm(struct hako_data *data, int channel, u8 val)
{
	u8 row[HAKO_NUM_ROWS];
	int ret, restore;

	guard(mutex)(&data->xfer_lock);

	ret = hako_read_defaults(data, row);
	if (ret)
		return ret;
	/* the EEPROM cells are good for about 100,000 writes; skip a repeat */
	if (hako_to_percent(row[channel]) == hako_to_percent(val))
		return 0;
	row[channel] = val;

	/*
	 * F: changes the live speeds as well, so put those back straight away,
	 * even if F: failed: it may still have reached the board.
	 */
	ret = hako_send_pwm(data, 'F', row);
	restore = hako_send_pwm(data, 'U', data->pwm);
	return ret ?: restore;
}

/* ---- Sensors ------------------------------------------------------------ */

static void hako_store(struct hako_data *data, struct hako_reading *reading,
		       const long *val, int count)
{
	spin_lock(&data->cache_lock);
	memcpy(reading->val, val, count * sizeof(*val));
	reading->updated = jiffies;
	reading->valid = true;
	spin_unlock(&data->cache_lock);
}

static int hako_load(struct hako_data *data, const struct hako_reading *reading,
		     int channel, long *val)
{
	unsigned long max_age = msecs_to_jiffies(data->interval_ms +
						 HAKO_STALE_MS);
	int ret = 0;

	spin_lock(&data->cache_lock);
	if (reading->valid && time_before(jiffies, reading->updated + max_age))
		*val = reading->val[channel];
	else
		ret = -ETIMEDOUT;
	spin_unlock(&data->cache_lock);
	return ret;
}

/* T: counts tach pulses per row for one second; two per revolution. */
static void hako_poll_fan(struct hako_data *data)
{
	long rpm[HAKO_NUM_ROWS];
	int raw[HAKO_NUM_ROWS];
	int i, ret;

	scoped_guard(mutex, &data->xfer_lock)
		ret = hako_query_ints(data, "T:\n", raw, HAKO_NUM_ROWS);
	if (ret)
		return;

	for (i = 0; i < HAKO_NUM_ROWS; i++)
		rpm[i] = max(raw[i], 0) * 30;
	hako_store(data, &data->fan, rpm, HAKO_NUM_ROWS);
}

static void hako_poll_power(struct hako_data *data)
{
	long uw[HAKO_POWER_NUM_CHAN];
	int raw[HAKO_POWER_NUM_CHAN];
	int ret;

	scoped_guard(mutex, &data->xfer_lock)
		ret = hako_query_ints(data, "W:\n", raw, HAKO_POWER_NUM_CHAN);
	if (ret)
		return;

	hako_power_from_raw(data->hw_major, data->hw_minor, raw, uw);
	hako_store(data, &data->power, uw, HAKO_POWER_NUM_CHAN);
}

/* J: tells whether the board or the motherboard header drives the fans. */
static void hako_poll_switch(struct hako_data *data)
{
	bool board;
	int ret;
	u8 val;

	scoped_guard(mutex, &data->xfer_lock) {
		ret = hako_transact(data, "J:\n");
		if (!ret && (kstrtou8(data->line, 10, &val) || val > 1))
			ret = hako_bad_reply(data, "J:\n");
	}
	if (ret)
		return;

	board = val != !!(data->quirks & HAKO_Q_J_INVERTED);
	if (board == data->board_control)
		return;

	WRITE_ONCE(data->board_control, board);
	if (board)
		dev_info(&data->intf->dev, "the powerboard controls the fans\n");
	else
		dev_warn(&data->intf->dev,
			 "the motherboard controls the fans; pwm writes have no effect\n");
}

static void hako_poll_all(struct hako_data *data)
{
	/* on failure the last value stands until hako_load() calls it stale */
	hako_poll_switch(data);
	hako_poll_power(data);
	hako_poll_fan(data);
}

static void hako_poll_work(struct work_struct *work)
{
	struct hako_data *data = container_of(to_delayed_work(work),
					      struct hako_data, poll_work);

	hako_poll_all(data);
	queue_delayed_work(system_long_wq, &data->poll_work,
			   msecs_to_jiffies(data->interval_ms));
}

/* ---- hwmon -------------------------------------------------------------- */

static const char * const hako_fan_labels[] = { "Row 1", "Row 2", "Row 3" };
static const char * const hako_power_labels[] = {
	"Shunt 1", "Shunt 2", "Shunt 3", "Shunt 4"
};

static umode_t hako_is_visible(const void *drvdata,
			       enum hwmon_sensor_types type,
			       u32 attr, int channel)
{
	if (type == hwmon_chip)
		return 0644;
	if (type == hwmon_pwm && attr != hwmon_pwm_mode)
		return 0644;
	return 0444;
}

static int hako_read(struct device *dev, enum hwmon_sensor_types type,
		     u32 attr, int channel, long *val)
{
	struct hako_data *data = dev_get_drvdata(dev);

	switch (type) {
	case hwmon_chip:
		*val = data->interval_ms;
		return 0;
	case hwmon_fan:
		return hako_load(data, &data->fan, channel, val);
	case hwmon_power:
		return hako_load(data, &data->power, channel, val);
	case hwmon_pwm:
		/* the board has no automatic mode and only does PWM, not DC */
		*val = attr == hwmon_pwm_input ? READ_ONCE(data->pwm[channel]) : 1;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int hako_read_string(struct device *dev, enum hwmon_sensor_types type,
			    u32 attr, int channel, const char **str)
{
	*str = type == hwmon_fan ? hako_fan_labels[channel] :
				   hako_power_labels[channel];
	return 0;
}

static int hako_write(struct device *dev, enum hwmon_sensor_types type,
		      u32 attr, int channel, long val)
{
	struct hako_data *data = dev_get_drvdata(dev);

	if (type == hwmon_chip) {
		if (val < HAKO_POLL_MIN_MS || val > HAKO_POLL_MAX_MS)
			return -EINVAL;
		data->interval_ms = val;
		mod_delayed_work(system_long_wq, &data->poll_work, 0);
		return 0;
	}

	if (attr == hwmon_pwm_input)
		return hako_set_pwm(data, channel, val);
	/* pwm_enable: always manual */
	return val == 1 ? 0 : -EOPNOTSUPP;
}

static const struct hwmon_ops hako_hwmon_ops = {
	.is_visible	= hako_is_visible,
	.read		= hako_read,
	.read_string	= hako_read_string,
	.write		= hako_write,
};

static const struct hwmon_channel_info * const hako_channel_info[] = {
	HWMON_CHANNEL_INFO(chip, HWMON_C_UPDATE_INTERVAL),
	HWMON_CHANNEL_INFO(fan,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL,
			   HWMON_F_INPUT | HWMON_F_LABEL),
	HWMON_CHANNEL_INFO(pwm,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE | HWMON_PWM_MODE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE | HWMON_PWM_MODE,
			   HWMON_PWM_INPUT | HWMON_PWM_ENABLE | HWMON_PWM_MODE),
	HWMON_CHANNEL_INFO(power,
			   HWMON_P_INPUT | HWMON_P_LABEL,
			   HWMON_P_INPUT | HWMON_P_LABEL,
			   HWMON_P_INPUT | HWMON_P_LABEL,
			   HWMON_P_INPUT | HWMON_P_LABEL),
	NULL
};

static const struct hwmon_chip_info hako_chip_info = {
	.ops	= &hako_hwmon_ops,
	.info	= hako_channel_info,
};

/* ---- Extra sysfs attributes, on the USB interface ----------------------- */

static ssize_t hardware_revision_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct hako_data *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u.%u\n", data->hw_major, data->hw_minor);
}
static DEVICE_ATTR_RO(hardware_revision);

static ssize_t firmware_version_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct hako_data *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u.%u\n", data->fw_major, data->fw_minor);
}
static DEVICE_ATTR_RO(firmware_version);

static ssize_t location_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct hako_data *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", data->location);
}
static DEVICE_ATTR_RO(location);

/* 1 = the powerboard drives the fans, 0 = the motherboard does */
static ssize_t jumper_mode_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct hako_data *data = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(data->board_control));
}
static DEVICE_ATTR_RO(jumper_mode);

/* The speeds the board starts with, kept in its EEPROM (0-255 per row) */
static ssize_t default_pwm_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct hako_data *data = dev_get_drvdata(dev);
	u8 row[HAKO_NUM_ROWS];
	int ret;

	scoped_guard(mutex, &data->xfer_lock)
		ret = hako_read_defaults(data, row);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%u\n", row[to_sensor_dev_attr(attr)->index]);
}

static ssize_t default_pwm_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct hako_data *data = dev_get_drvdata(dev);
	u8 val;
	int ret;

	ret = kstrtou8(buf, 0, &val);
	if (ret)
		return ret;
	ret = hako_set_default_pwm(data, to_sensor_dev_attr(attr)->index, val);
	return ret ?: count;
}
static SENSOR_DEVICE_ATTR_RW(default_pwm1, default_pwm, 0);
static SENSOR_DEVICE_ATTR_RW(default_pwm2, default_pwm, 1);
static SENSOR_DEVICE_ATTR_RW(default_pwm3, default_pwm, 2);

static struct attribute *hako_attrs[] = {
	&dev_attr_hardware_revision.attr,
	&dev_attr_firmware_version.attr,
	&dev_attr_location.attr,
	&dev_attr_jumper_mode.attr,
	&sensor_dev_attr_default_pwm1.dev_attr.attr,
	&sensor_dev_attr_default_pwm2.dev_attr.attr,
	&sensor_dev_attr_default_pwm3.dev_attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(hako);

/* ---- USB ---------------------------------------------------------------- */

/*
 * The sketch ignores what it receives until the host raises DTR, which cdc-acm
 * does when a program opens the tty.
 */
static int hako_set_dtr(struct hako_data *data, bool on)
{
	int ret;

	ret = usb_control_msg(data->udev, usb_sndctrlpipe(data->udev, 0),
			      USB_CDC_REQ_SET_CONTROL_LINE_STATE,
			      USB_TYPE_CLASS | USB_RECIP_INTERFACE,
			      on ? USB_CDC_CTRL_DTR | USB_CDC_CTRL_RTS : 0,
			      data->ctrl_ifnum, NULL, 0, HAKO_USB_TMO_MS);
	if (on)
		msleep(100);
	return ret < 0 ? ret : 0;
}

static int hako_find_ctrl_ifnum(struct usb_device *udev)
{
	int i;

	for (i = 0; i < udev->actconfig->desc.bNumInterfaces; i++) {
		struct usb_interface *intf = udev->actconfig->interface[i];

		if (intf->cur_altsetting->desc.bInterfaceClass == USB_CLASS_COMM)
			return intf->cur_altsetting->desc.bInterfaceNumber;
	}
	return -ENODEV;
}

static int hako_probe(struct usb_interface *intf,
		      const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct usb_endpoint_descriptor *ep_in, *ep_out;
	struct hako_data *data;
	int ret;

	/* an id added through new_id also matches the control interface */
	if (intf->cur_altsetting->desc.bInterfaceClass != USB_CLASS_CDC_DATA)
		return -ENODEV;
	if (usb_find_common_endpoints(intf->cur_altsetting, &ep_in, &ep_out,
				      NULL, NULL))
		return -ENODEV;
	ret = hako_find_ctrl_ifnum(udev);
	if (ret < 0)
		return ret;

	data = devm_kzalloc(&intf->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->tx_buf = devm_kmalloc(&intf->dev, HAKO_BUF_SZ, GFP_KERNEL);
	data->rx_buf = devm_kmalloc(&intf->dev, HAKO_BUF_SZ, GFP_KERNEL);
	if (!data->tx_buf || !data->rx_buf)
		return -ENOMEM;

	data->udev = udev;
	data->intf = intf;
	data->ctrl_ifnum = ret;
	data->tx_pipe = usb_sndbulkpipe(udev, usb_endpoint_num(ep_out));
	data->interval_ms = HAKO_POLL_DEFAULT_MS;
	data->board_control = true;
	mutex_init(&data->xfer_lock);
	spin_lock_init(&data->rx_lock);
	spin_lock_init(&data->cache_lock);
	init_completion(&data->reply_done);
	INIT_DELAYED_WORK(&data->rx_retry, hako_rx_retry);
	INIT_DELAYED_WORK(&data->poll_work, hako_poll_work);
	usb_set_intfdata(intf, data);

	data->rx_urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!data->rx_urb)
		return -ENOMEM;
	usb_fill_bulk_urb(data->rx_urb, udev,
			  usb_rcvbulkpipe(udev, usb_endpoint_num(ep_in)),
			  data->rx_buf, HAKO_BUF_SZ, hako_rx_complete, data);
	ret = usb_submit_urb(data->rx_urb, GFP_KERNEL);
	if (ret)
		goto err_free_urb;

	ret = hako_set_dtr(data, true);
	if (ret)
		goto err_stop;

	/*
	 * A real Arduino Leonardo gets this far, but no further. Try again after
	 * a strange answer: it may be to something another program sent before.
	 */
	ret = hako_identify(data);
	if (ret == -EPROTO)
		ret = hako_identify(data);
	if (ret) {
		dev_dbg(&intf->dev, "not a Hako-Core Powerboard\n");
		ret = -ENODEV;
		goto err_stop;
	}
	dev_info(&intf->dev,
		 "Hako-Core Powerboard hw %u.%u fw %u.%u location %u\n",
		 data->hw_major, data->hw_minor,
		 data->fw_major, data->fw_minor, data->location);

	/*
	 * Nothing returns the live speeds, so set them: from here on data->pwm
	 * is what the board is running. HakoFoundry starts the same way.
	 */
	ret = hako_apply_defaults(data);
	if (ret) {
		dev_err(&intf->dev, "cannot set the default fan speeds: %d\n",
			ret);
		goto err_stop;
	}

	/*
	 * Have readings ready before the first read. If this fails, carry on:
	 * the fans can still be controlled, and hako_poll_work() keeps trying.
	 */
	hako_poll_all(data);

	data->hwmon_dev = hwmon_device_register_with_info(&intf->dev,
							  HAKO_DRV_NAME, data,
							  &hako_chip_info, NULL);
	if (IS_ERR(data->hwmon_dev)) {
		ret = PTR_ERR(data->hwmon_dev);
		dev_err(&intf->dev, "hwmon register failed: %d\n", ret);
		goto err_stop;
	}

	queue_delayed_work(system_long_wq, &data->poll_work,
			   msecs_to_jiffies(data->interval_ms));
	return 0;

err_stop:
	hako_set_dtr(data, false);
	hako_rx_stop(data);
err_free_urb:
	usb_free_urb(data->rx_urb);
	return ret;
}

static void hako_disconnect(struct usb_interface *intf)
{
	struct hako_data *data = usb_get_intfdata(intf);

	hwmon_device_unregister(data->hwmon_dev);
	cancel_delayed_work_sync(&data->poll_work);

	/*
	 * The board would hold the last speeds for good, with nothing left to
	 * raise them, so leave the fans at the defaults. If it was unplugged
	 * this fails straight away.
	 */
	hako_apply_defaults(data);
	hako_set_dtr(data, false);

	hako_rx_stop(data);
	usb_free_urb(data->rx_urb);
}

static int hako_suspend(struct usb_interface *intf, pm_message_t message)
{
	struct hako_data *data = usb_get_intfdata(intf);

	cancel_delayed_work_sync(&data->poll_work);
	hako_rx_stop(data);
	return 0;
}

/*
 * The board may or may not lose power while the system sleeps: it comes back
 * either at its EEPROM defaults or at the last live speeds. Send the speeds
 * that were set before the sleep.
 */
static int hako_resume(struct usb_interface *intf)
{
	struct hako_data *data = usb_get_intfdata(intf);
	int ret;

	usb_unpoison_urb(data->rx_urb);
	ret = usb_submit_urb(data->rx_urb, GFP_NOIO);
	if (ret)
		return ret;

	ret = hako_set_dtr(data, true);
	if (!ret) {
		guard(mutex)(&data->xfer_lock);
		ret = hako_send_pwm(data, 'U', data->pwm);
	}
	if (ret)
		dev_warn(&intf->dev, "fan speeds not restored: %d\n", ret);

	queue_delayed_work(system_long_wq, &data->poll_work, 0);
	return 0;
}

static const struct usb_device_id hako_id_table[] = {
	{ USB_DEVICE_AND_INTERFACE_INFO(HAKO_VID, HAKO_PID,
					USB_CLASS_CDC_DATA, 0, 0) },
	{ }
};
MODULE_DEVICE_TABLE(usb, hako_id_table);

static struct usb_driver hako_driver = {
	.name		= HAKO_DRV_NAME,
	.id_table	= hako_id_table,
	.probe		= hako_probe,
	.disconnect	= hako_disconnect,
	.suspend	= hako_suspend,
	.resume		= hako_resume,
	.reset_resume	= hako_resume,
	.dev_groups	= hako_groups,
	.soft_unbind	= 1,	/* hako_disconnect() still talks to the board */
};
module_usb_driver(hako_driver);

MODULE_AUTHOR("Scott Shanafelt <sgshanaf@gmail.com>");
MODULE_DESCRIPTION("hwmon driver for HakoForge Hako-Core Powerboard");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("0.4.0");
