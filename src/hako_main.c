// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * hwmon driver for the HakoForge Hako-Core Powerboard.
 *
 * The powerboard is a USB CDC ACM device that drives three rows of 4-pin PWM
 * fans and exposes tach feedback plus four ADC shunt channels for 12V rail
 * power monitoring. Communication is a newline-delimited text protocol;
 * see PLAN.md for the wire format.
 *
 * v0.2 scope: fan PWM (RW), fan tach (R), 12V rail wattage (R), device metadata.
 */

#include <linux/bitops.h>
#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/delay.h>
#include <linux/hwmon.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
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

#define HAKO_VID		0x2341
#define HAKO_PID		0x8036

#define HAKO_RX_BUF_SZ		64
#define HAKO_TX_BUF_SZ		64
#define HAKO_LINE_SZ		64
#define HAKO_REPLY_TMO_MS	500	/* most replies take 1 ms, W: 75 ms */
#define HAKO_TACH_TMO_MS	2000	/* T: counts pulses for a full second */
#define HAKO_RX_RETRY_MS	100
#define HAKO_QUIET_MS		1500	/* longer than any reply takes */

/* fw_quirks bits, set at probe based on V: response */
#define HAKO_Q_FW22_U_INVERT	BIT(0)	/* FW 2.2: U: payload is 100 - row */
#define HAKO_Q_FW23_P_INVERT	BIT(1)	/* FW 2.3: P: response is 255 - x  */
/*
 * Pre-2.5 hardware reports J: with inverted polarity vs HW 2.5+. The
 * sysfs attribute canonicalizes to "1 = firmware/powerboard active" so
 * userspace doesn't have to know the hw rev. Quirk fires when we need
 * to invert, i.e. on pre-2.5 hardware.
 */
#define HAKO_Q_J_INVERT_PRE25	BIT(2)

/* CDC SET_CONTROL_LINE_STATE bits */
#define HAKO_CTRL_DTR		0x01
#define HAKO_CTRL_RTS		0x02

#define HAKO_NUM_CHAN		3
#define HAKO_CACHE_TTL_DEFAULT	HZ		/* 1 second */
#define HAKO_CACHE_TTL_MIN_MS	100		/* 10 reads per second max */
#define HAKO_CACHE_TTL_MAX_MS	60000		/* one read per minute */

struct hako_data {
	struct usb_device *udev;
	struct usb_interface *intf;

	u8 ep_in;
	u8 ep_out;

	struct urb *rx_urb;
	u8 *rx_buf;
	struct delayed_work rx_retry;	/* restarts rx_urb after an error */
	bool rx_halted;

	/*
	 * DMA-safe TX scratch buffer; usb_bulk_msg requires non-stack memory.
	 * Access serialized by xfer_lock.
	 */
	char *tx_buf;

	struct mutex xfer_lock;		/* one command on the wire at a time */

	/*
	 * The reply to the command in progress. rx_lock guards these; once
	 * reply_done fires, line belongs to the holder of xfer_lock.
	 */
	spinlock_t rx_lock;
	bool awaiting;
	char line[HAKO_LINE_SZ];
	size_t line_len;
	struct completion reply_done;
	bool out_of_step;	/* a reply may still be on its way; xfer_lock */

	/* CDC Communications interface number, for SET_CONTROL_LINE_STATE */
	u8 ctrl_ifnum;

	/* parsed metadata */
	u8 hw_major, hw_minor;
	u8 fw_major, fw_minor;
	u32 location;
	u32 fw_quirks;

	/*
	 * Cached canonical jumper state, sampled at probe. true means firmware
	 * owns PWM (sysfs writes affect fans); false means motherboard owns
	 * the 4-pin signal and our U: writes never reach the fan output.
	 * Refreshed opportunistically on jumper_mode sysfs reads. Stale if
	 * the user toggles the physical jumper without re-reading jumper_mode
	 * or reloading the driver.
	 */
	bool jumper_fw_active;

	/* Tunable via update_interval sysfs attr. */
	unsigned long cache_ttl;

	/* hwmon registration */
	struct device *hwmon_dev;

	/* per-class jiffies-based cache, row order */
	struct {
		long val[HAKO_NUM_CHAN];
		unsigned long last_jiffies;
		bool valid;
	} pwm_cache, fan_cache;

	/* power readings cached in microwatts, shunt 1-4 order */
	struct {
		long val[HAKO_POWER_NUM_CHAN];
		unsigned long last_jiffies;
		bool valid;
	} power_cache;
};

static int hako_find_ctrl_ifnum(struct usb_device *udev)
{
	int i;

	if (!udev->actconfig)
		return -ENODEV;

	for (i = 0; i < udev->actconfig->desc.bNumInterfaces; i++) {
		struct usb_interface *intf = udev->actconfig->interface[i];
		struct usb_interface_descriptor *desc;

		if (!intf || !intf->cur_altsetting)
			continue;
		desc = &intf->cur_altsetting->desc;
		if (desc->bInterfaceClass == USB_CLASS_COMM)
			return desc->bInterfaceNumber;
	}
	return -ENODEV;
}

/*
 * Arduino Leonardo's CDC firmware ignores incoming serial bytes until the
 * host asserts DTR (so the application code knows a host is present). cdc-acm
 * does this via SET_CONTROL_LINE_STATE on tty open; this driver replaces
 * cdc-acm so we have to do it ourselves before any V:/P:/T:/U: query.
 */
static int hako_set_control_line(struct hako_data *data, u16 state)
{
	return usb_control_msg(data->udev, usb_sndctrlpipe(data->udev, 0),
			       USB_CDC_REQ_SET_CONTROL_LINE_STATE,
			       USB_TYPE_CLASS | USB_RECIP_INTERFACE,
			       state, data->ctrl_ifnum,
			       NULL, 0,
			       msecs_to_jiffies(1000));
}

/* Collect one reply line. Anything that arrives unasked for is dropped. */
static void hako_rx_byte(struct hako_data *data, char c)
{
	if (!data->awaiting || c == '\r')
		return;

	if (c != '\n') {
		/* an overlong line is cut short, which the parsers reject */
		if (data->line_len < HAKO_LINE_SZ - 1)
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

static int hako_rx_start(struct hako_data *data)
{
	usb_unpoison_urb(data->rx_urb);
	return usb_submit_urb(data->rx_urb, GFP_KERNEL);
}

static void hako_rx_stop(struct hako_data *data)
{
	/* once poisoned, neither path below can submit it again */
	usb_poison_urb(data->rx_urb);
	cancel_delayed_work_sync(&data->rx_retry);
}

/*
 * usb_bulk_msg requires the transfer buffer to be DMA-safe; passing a
 * stack-allocated string trips a kernel WARN ("transfer buffer is on stack")
 * and may corrupt the TX. Copy into the per-device tx_buf, which is allocated
 * via devm_kzalloc and guarded by xfer_lock.
 */
static int hako_send_cmd(struct hako_data *data, const char *cmd)
{
	size_t len = strlen(cmd);
	int actual = 0;
	int ret;

	if (len >= HAKO_TX_BUF_SZ)
		return -EINVAL;

	memcpy(data->tx_buf, cmd, len);

	ret = usb_bulk_msg(data->udev,
			   usb_sndbulkpipe(data->udev, data->ep_out),
			   data->tx_buf, len, &actual,
			   msecs_to_jiffies(HAKO_REPLY_TMO_MS));
	if (ret) {
		dev_dbg(&data->intf->dev, "tx '%s' failed: %d\n", cmd, ret);
		return ret;
	}
	if (actual < 0 || (size_t)actual != len)
		return -EIO;
	return 0;
}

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
		ret = hako_send_cmd(data, cmd);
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
	int n, end = 0;
	int ret;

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

static int hako_parse_v(struct hako_data *data)
{
	unsigned int hwm, hwn, fwm, fwn, loc;
	int n;

	/* expect "<hw_major>.<hw_minor>,<fw_major>.<fw_minor>,<location>" */
	n = sscanf(data->line, "%u.%u,%u.%u,%u", &hwm, &hwn, &fwm, &fwn, &loc);
	if (n != 5)
		return -ENODEV;
	if (hwm > 9 || hwn > 9 || fwm > 9 || fwn > 9)
		return -ENODEV;

	data->hw_major = hwm;
	data->hw_minor = hwn;
	data->fw_major = fwm;
	data->fw_minor = fwn;
	data->location = loc;

	data->fw_quirks = 0;
	if (fwm == 2 && fwn == 2)
		data->fw_quirks |= HAKO_Q_FW22_U_INVERT;
	if (fwm == 2 && fwn == 3)
		data->fw_quirks |= HAKO_Q_FW23_P_INVERT;
	/* HW 2.5+ wire is canonical (1 = firmware); only pre-2.5 needs invert */
	if (hwm < 2 || (hwm == 2 && hwn < 5))
		data->fw_quirks |= HAKO_Q_J_INVERT_PRE25;

	return 0;
}

/*
 * Read EEPROM-stored PWM via P:, in row order, 0-255. Response is in pin
 * order; per HakoFoundry powerboard.py the pin->row mapping is
 * (pin1,pin2,pin3) -> (row1,row2,row3) = (pin3,pin1,pin2). FW 2.3 inverts
 * the per-channel value (board returns 255 - x). Caller must hold xfer_lock.
 */
static int hako_query_eeprom_pwm_locked(struct hako_data *data, long *vals)
{
	int raw[HAKO_NUM_CHAN];
	int ret;

	ret = hako_query_ints(data, "P:\n", raw, HAKO_NUM_CHAN);
	if (ret)
		return ret;

	if (data->fw_quirks & HAKO_Q_FW23_P_INVERT) {
		raw[0] = 255 - raw[0];
		raw[1] = 255 - raw[1];
		raw[2] = 255 - raw[2];
	}

	vals[0] = clamp_t(long, raw[2], 0, 255); /* row1 = pin3 */
	vals[1] = clamp_t(long, raw[0], 0, 255); /* row2 = pin1 */
	vals[2] = clamp_t(long, raw[1], 0, 255); /* row3 = pin2 */
	return 0;
}

/*
 * Seed the live PWM cache from the EEPROM at first read. P: returns the
 * EEPROM value, not the live U:-set value, so the cache becomes authoritative
 * after our first U: write — we never re-query P: for the live read path.
 * Caller must hold xfer_lock.
 */
static int hako_refresh_pwm_locked(struct hako_data *data)
{
	int ret;

	if (data->pwm_cache.valid)
		return 0;

	ret = hako_query_eeprom_pwm_locked(data, data->pwm_cache.val);
	if (ret)
		return ret;

	data->pwm_cache.last_jiffies = jiffies;
	data->pwm_cache.valid = true;
	return 0;
}

static int hako_refresh_pwm(struct hako_data *data)
{
	int ret;

	mutex_lock(&data->xfer_lock);
	ret = hako_refresh_pwm_locked(data);
	mutex_unlock(&data->xfer_lock);
	return ret;
}

/*
 * Send a U: (live) or F: (EEPROM) command with one 0-255 value per row. The
 * board confirms each with a line of text; without one, the fans may not have
 * received it.
 *
 * FW 2.2 wants 100 - x for U: but not for F:.
 */
static int hako_send_pwm(struct hako_data *data, char op,
			 const long row[HAKO_NUM_CHAN])
{
	int pct[HAKO_NUM_CHAN];
	char cmd[24];
	int i;

	for (i = 0; i < HAKO_NUM_CHAN; i++) {
		pct[i] = DIV_ROUND_CLOSEST((int)row[i] * 100, 255);
		if (op == 'U' && (data->fw_quirks & HAKO_Q_FW22_U_INVERT))
			pct[i] = 100 - pct[i];
	}

	/* wire order is row2,row3,row1 */
	scnprintf(cmd, sizeof(cmd), "%c:%d,%d,%d\n", op, pct[1], pct[2], pct[0]);

	return hako_transact(data, cmd);
}

/*
 * Write live PWM via U: (volatile, no EEPROM wear). Refreshes the cache
 * to fill the OTHER rows in the wire payload, substitutes the channel
 * being written, sends, and updates the cache to reflect the new live state.
 */
static int hako_set_pwm(struct hako_data *data, int channel, long val)
{
	long row[HAKO_NUM_CHAN];
	int i, ret;

	if (val < 0 || val > 255)
		return -EINVAL;

	if (!data->jumper_fw_active)
		dev_warn_ratelimited(&data->intf->dev,
				     "pwm write while motherboard owns the jumper — writes won't reach the fans\n");

	mutex_lock(&data->xfer_lock);

	ret = hako_refresh_pwm_locked(data);
	if (ret)
		goto out;

	for (i = 0; i < HAKO_NUM_CHAN; i++)
		row[i] = data->pwm_cache.val[i];
	row[channel] = val;

	ret = hako_send_pwm(data, 'U', row);
	if (ret)
		goto out;

	data->pwm_cache.val[channel] = val;
	data->pwm_cache.last_jiffies = jiffies;
	data->pwm_cache.valid = true;

out:
	mutex_unlock(&data->xfer_lock);
	return ret;
}

/*
 * Write the EEPROM-stored boot-time PWM via F:.
 *
 * F: also changes the live PWM, so send U: straight after to put the running
 * speeds back, even if F: failed: it may still have reached the board. The two
 * are about 1 ms apart.
 *
 * The OTHER rows of the F: command come from a fresh P: query (current
 * EEPROM), not the live cache, so a single-channel default_pwm write doesn't
 * accidentally write live U: values into the EEPROM defaults.
 */
static int hako_set_default_pwm(struct hako_data *data, int channel, long val)
{
	long eeprom[HAKO_NUM_CHAN];
	long live[HAKO_NUM_CHAN];
	int i, ret, restore;

	if (val < 0 || val > 255)
		return -EINVAL;

	mutex_lock(&data->xfer_lock);

	ret = hako_refresh_pwm_locked(data);
	if (ret)
		goto out;
	for (i = 0; i < HAKO_NUM_CHAN; i++)
		live[i] = data->pwm_cache.val[i];

	ret = hako_query_eeprom_pwm_locked(data, eeprom);
	if (ret)
		goto out;
	eeprom[channel] = val;

	ret = hako_send_pwm(data, 'F', eeprom);
	restore = hako_send_pwm(data, 'U', live);
	if (!ret)
		ret = restore;

out:
	mutex_unlock(&data->xfer_lock);
	return ret;
}

static int hako_get_default_pwm(struct hako_data *data, int channel, long *out)
{
	long vals[HAKO_NUM_CHAN];
	int ret;

	mutex_lock(&data->xfer_lock);
	ret = hako_query_eeprom_pwm_locked(data, vals);
	mutex_unlock(&data->xfer_lock);
	if (ret)
		return ret;
	*out = vals[channel];
	return 0;
}

/*
 * T: response is already in row order; raw * 30 = RPM. The staleness check
 * and the cache update both run under xfer_lock so two concurrent readers
 * that race past a stale deadline don't each issue a redundant USB round-trip.
 */
static int hako_refresh_fan(struct hako_data *data)
{
	int raw[HAKO_NUM_CHAN];
	int ret = 0, i;

	mutex_lock(&data->xfer_lock);

	if (data->fan_cache.valid &&
	    time_before(jiffies, data->fan_cache.last_jiffies + data->cache_ttl))
		goto out;

	ret = hako_query_ints(data, "T:\n", raw, HAKO_NUM_CHAN);
	if (ret)
		goto out;

	for (i = 0; i < HAKO_NUM_CHAN; i++)
		data->fan_cache.val[i] = max(raw[i], 0) * 30;
	data->fan_cache.last_jiffies = jiffies;
	data->fan_cache.valid = true;
	ret = 0;
out:
	mutex_unlock(&data->xfer_lock);
	return ret;
}

/*
 * W: response is 4 signed ADC ints; we cache microwatts in shunt order.
 * Staleness check and cache update run under xfer_lock (see hako_refresh_fan).
 */
static int hako_refresh_power(struct hako_data *data)
{
	int raw[HAKO_POWER_NUM_CHAN];
	int ret = 0;

	mutex_lock(&data->xfer_lock);

	if (data->power_cache.valid &&
	    time_before(jiffies, data->power_cache.last_jiffies + data->cache_ttl))
		goto out;

	ret = hako_query_ints(data, "W:\n", raw, HAKO_POWER_NUM_CHAN);
	if (ret)
		goto out;

	hako_power_from_raw(data->hw_major, data->hw_minor, raw,
			    data->power_cache.val);
	data->power_cache.last_jiffies = jiffies;
	data->power_cache.valid = true;
	ret = 0;
out:
	mutex_unlock(&data->xfer_lock);
	return ret;
}

static const char * const hako_row_labels[HAKO_NUM_CHAN] = {
	"Row 1", "Row 2", "Row 3"
};

static const char * const hako_shunt_labels[HAKO_POWER_NUM_CHAN] = {
	"Shunt 1", "Shunt 2", "Shunt 3", "Shunt 4"
};

static umode_t hako_is_visible(const void *drvdata,
			       enum hwmon_sensor_types type,
			       u32 attr, int channel)
{
	switch (type) {
	case hwmon_chip:
		if (attr == hwmon_chip_update_interval)
			return 0644;
		return 0;
	case hwmon_fan:
		switch (attr) {
		case hwmon_fan_input:
		case hwmon_fan_label:
			return 0444;
		}
		return 0;
	case hwmon_pwm:
		switch (attr) {
		case hwmon_pwm_input:
		case hwmon_pwm_enable:
			return 0644;
		case hwmon_pwm_mode:
			return 0444;
		}
		return 0;
	case hwmon_power:
		switch (attr) {
		case hwmon_power_input:
		case hwmon_power_label:
			return 0444;
		}
		return 0;
	default:
		return 0;
	}
}

static int hako_read(struct device *dev, enum hwmon_sensor_types type,
		     u32 attr, int channel, long *val)
{
	struct hako_data *data = dev_get_drvdata(dev);
	int ret;

	if (type == hwmon_chip) {
		if (attr != hwmon_chip_update_interval)
			return -EOPNOTSUPP;
		*val = jiffies_to_msecs(data->cache_ttl);
		return 0;
	}

	if (channel < 0)
		return -EINVAL;

	switch (type) {
	case hwmon_fan:
		if (channel >= HAKO_NUM_CHAN)
			return -EINVAL;
		if (attr != hwmon_fan_input)
			return -EOPNOTSUPP;
		ret = hako_refresh_fan(data);
		if (ret)
			return ret;
		*val = data->fan_cache.val[channel];
		return 0;
	case hwmon_pwm:
		if (channel >= HAKO_NUM_CHAN)
			return -EINVAL;
		switch (attr) {
		case hwmon_pwm_input:
			ret = hako_refresh_pwm(data);
			if (ret)
				return ret;
			*val = data->pwm_cache.val[channel];
			return 0;
		case hwmon_pwm_enable:
			*val = 1; /* manual; firmware has no closed-loop */
			return 0;
		case hwmon_pwm_mode:
			*val = 1; /* PWM (vs DC) */
			return 0;
		}
		return -EOPNOTSUPP;
	case hwmon_power:
		if (channel >= HAKO_POWER_NUM_CHAN)
			return -EINVAL;
		if (attr != hwmon_power_input)
			return -EOPNOTSUPP;
		ret = hako_refresh_power(data);
		if (ret)
			return ret;
		*val = data->power_cache.val[channel];
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int hako_read_string(struct device *dev, enum hwmon_sensor_types type,
			    u32 attr, int channel, const char **str)
{
	if (channel < 0)
		return -EINVAL;

	if (type == hwmon_fan && attr == hwmon_fan_label) {
		if (channel >= HAKO_NUM_CHAN)
			return -EINVAL;
		*str = hako_row_labels[channel];
		return 0;
	}
	if (type == hwmon_power && attr == hwmon_power_label) {
		if (channel >= HAKO_POWER_NUM_CHAN)
			return -EINVAL;
		*str = hako_shunt_labels[channel];
		return 0;
	}
	return -EOPNOTSUPP;
}

static int hako_write(struct device *dev, enum hwmon_sensor_types type,
		      u32 attr, int channel, long val)
{
	struct hako_data *data = dev_get_drvdata(dev);

	if (type == hwmon_chip) {
		if (attr != hwmon_chip_update_interval)
			return -EOPNOTSUPP;
		if (val < HAKO_CACHE_TTL_MIN_MS || val > HAKO_CACHE_TTL_MAX_MS)
			return -EINVAL;
		data->cache_ttl = msecs_to_jiffies(val);
		return 0;
	}

	if (channel < 0 || channel >= HAKO_NUM_CHAN)
		return -EINVAL;

	if (type != hwmon_pwm)
		return -EOPNOTSUPP;

	switch (attr) {
	case hwmon_pwm_input:
		return hako_set_pwm(data, channel, val);
	case hwmon_pwm_enable:
		/* firmware has no closed-loop; only manual mode is meaningful */
		return val == 1 ? 0 : -EOPNOTSUPP;
	default:
		return -EOPNOTSUPP;
	}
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

/*
 * Per-device sysfs attributes under the USB interface. These are not part
 * of the hwmon class because they describe the board itself rather than
 * sensor channels (and hwmon's attribute schema doesn't have slots for
 * "hardware revision" / "location").
 */

static ssize_t hardware_revision_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct usb_interface *intf = to_usb_interface(dev);
	struct hako_data *data = usb_get_intfdata(intf);

	if (!data)
		return -ENODEV;
	return sysfs_emit(buf, "%u.%u\n", data->hw_major, data->hw_minor);
}
static DEVICE_ATTR_RO(hardware_revision);

static ssize_t firmware_version_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct usb_interface *intf = to_usb_interface(dev);
	struct hako_data *data = usb_get_intfdata(intf);

	if (!data)
		return -ENODEV;
	return sysfs_emit(buf, "%u.%u\n", data->fw_major, data->fw_minor);
}
static DEVICE_ATTR_RO(firmware_version);

static ssize_t location_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct usb_interface *intf = to_usb_interface(dev);
	struct hako_data *data = usb_get_intfdata(intf);

	if (!data)
		return -ENODEV;
	return sysfs_emit(buf, "%u\n", data->location);
}
static DEVICE_ATTR_RO(location);

/*
 * Read J: and canonicalize to "true = firmware/powerboard owns PWM, false =
 * motherboard owns PWM" regardless of hw rev. Pre-2.5 wires the polarity
 * inverted; HAKO_Q_J_INVERT_PRE25 fires the !wire flip.
 */
static int hako_query_jumper(struct hako_data *data, bool *fw_active)
{
	unsigned int wire;
	int ret;

	guard(mutex)(&data->xfer_lock);

	ret = hako_transact(data, "J:\n");
	if (ret)
		return ret;
	if (kstrtouint(data->line, 10, &wire) || wire > 1)
		return hako_bad_reply(data, "J:\n");

	if (data->fw_quirks & HAKO_Q_J_INVERT_PRE25)
		wire = !wire;

	*fw_active = !!wire;
	return 0;
}

/*
 * jumper_mode: 1 = firmware/powerboard owns PWM, 0 = motherboard owns PWM.
 * Read live so users see the current physical state. Side effect:
 * refreshes the cached jumper_fw_active that gates the pwm-write warning.
 */
static ssize_t jumper_mode_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct usb_interface *intf = to_usb_interface(dev);
	struct hako_data *data = usb_get_intfdata(intf);
	bool fw_active;
	int ret;

	if (!data)
		return -ENODEV;

	ret = hako_query_jumper(data, &fw_active);
	if (ret)
		return ret;

	data->jumper_fw_active = fw_active;
	return sysfs_emit(buf, "%u\n", fw_active ? 1 : 0);
}
static DEVICE_ATTR_RO(jumper_mode);

/*
 * default_pwm[1-3]: the EEPROM-stored boot-time PWM (0-255). Read returns the
 * board's current EEPROM value via P:; write commits to EEPROM via F:. These
 * are the values the board drives at power-on, equivalent to HakoFoundry's
 * "Default Fan Speed" page. Not part of standard hwmon; this concept doesn't
 * exist in the hwmon ABI, so we expose it as a custom interface-device attr.
 *
 * EEPROM endurance on the ATmega32u4 is ~100k writes per cell. Don't drive
 * these from a polling loop; they're for one-time / occasional config.
 */
#define HAKO_DEFAULT_PWM_ATTR(N)					      \
static ssize_t default_pwm##N##_show(struct device *dev,		      \
				     struct device_attribute *attr,	      \
				     char *buf)				      \
{									      \
	struct hako_data *data = usb_get_intfdata(to_usb_interface(dev));     \
	long val;							      \
	int ret;							      \
									      \
	if (!data)							      \
		return -ENODEV;						      \
	ret = hako_get_default_pwm(data, (N) - 1, &val);		      \
	if (ret)							      \
		return ret;						      \
	return sysfs_emit(buf, "%ld\n", val);				      \
}									      \
static ssize_t default_pwm##N##_store(struct device *dev,		      \
				      struct device_attribute *attr,	      \
				      const char *buf, size_t count)	      \
{									      \
	struct hako_data *data = usb_get_intfdata(to_usb_interface(dev));     \
	long val;							      \
	int ret;							      \
									      \
	if (!data)							      \
		return -ENODEV;						      \
	ret = kstrtol(buf, 0, &val);					      \
	if (ret)							      \
		return ret;						      \
	ret = hako_set_default_pwm(data, (N) - 1, val);			      \
	return ret < 0 ? ret : count;					      \
}									      \
static DEVICE_ATTR_RW(default_pwm##N)

HAKO_DEFAULT_PWM_ATTR(1);
HAKO_DEFAULT_PWM_ATTR(2);
HAKO_DEFAULT_PWM_ATTR(3);

static struct attribute *hako_dev_attrs[] = {
	&dev_attr_hardware_revision.attr,
	&dev_attr_firmware_version.attr,
	&dev_attr_location.attr,
	&dev_attr_jumper_mode.attr,
	&dev_attr_default_pwm1.attr,
	&dev_attr_default_pwm2.attr,
	&dev_attr_default_pwm3.attr,
	NULL,
};
ATTRIBUTE_GROUPS(hako_dev);

static int hako_probe(struct usb_interface *intf,
		      const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct usb_endpoint_descriptor *ep_in, *ep_out;
	struct hako_data *data;
	int ret;

	/*
	 * Bind only to the CDC Data interface. The static id_table already
	 * filters on bInterfaceClass via USB_DEVICE_AND_INTERFACE_INFO, but a
	 * dynamic id added via "echo VID PID > new_id" has only VID/PID match
	 * flags and would otherwise let probe fire on the CDC Comm interface.
	 */
	if (intf->cur_altsetting->desc.bInterfaceClass != USB_CLASS_CDC_DATA)
		return -ENODEV;

	data = devm_kzalloc(&intf->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->udev = usb_get_dev(udev);
	data->intf = intf;
	mutex_init(&data->xfer_lock);
	spin_lock_init(&data->rx_lock);
	init_completion(&data->reply_done);
	INIT_DELAYED_WORK(&data->rx_retry, hako_rx_retry);
	data->cache_ttl = HAKO_CACHE_TTL_DEFAULT;

	ret = usb_find_common_endpoints(intf->cur_altsetting,
					&ep_in, &ep_out, NULL, NULL);
	if (ret) {
		dev_err(&intf->dev, "bulk endpoints not found: %d\n", ret);
		ret = -ENODEV;
		goto err_put;
	}
	data->ep_in = usb_endpoint_num(ep_in);
	data->ep_out = usb_endpoint_num(ep_out);

	data->rx_buf = devm_kzalloc(&intf->dev, HAKO_RX_BUF_SZ, GFP_KERNEL);
	if (!data->rx_buf) {
		ret = -ENOMEM;
		goto err_put;
	}

	data->tx_buf = devm_kzalloc(&intf->dev, HAKO_TX_BUF_SZ, GFP_KERNEL);
	if (!data->tx_buf) {
		ret = -ENOMEM;
		goto err_put;
	}

	data->rx_urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!data->rx_urb) {
		ret = -ENOMEM;
		goto err_put;
	}

	usb_fill_bulk_urb(data->rx_urb, udev,
			  usb_rcvbulkpipe(udev, data->ep_in),
			  data->rx_buf, HAKO_RX_BUF_SZ,
			  hako_rx_complete, data);

	ret = hako_rx_start(data);
	if (ret) {
		dev_err(&intf->dev, "rx urb submit failed: %d\n", ret);
		goto err_free_urb;
	}

	ret = hako_find_ctrl_ifnum(udev);
	if (ret < 0) {
		dev_dbg(&intf->dev, "CDC Comm interface not found\n");
		ret = -ENODEV;
		goto err_kill_urb;
	}
	data->ctrl_ifnum = ret;

	/*
	 * Assert DTR+RTS so the Arduino's CDC app loop accepts our bytes.
	 * Brief settle so the firmware sees the transition before V:.
	 */
	ret = hako_set_control_line(data, HAKO_CTRL_DTR | HAKO_CTRL_RTS);
	if (ret < 0) {
		dev_dbg(&intf->dev, "set_control_line failed: %d\n", ret);
		goto err_kill_urb;
	}
	msleep(100);

	/* probe-time discrimination: send V:, parse response */
	mutex_lock(&data->xfer_lock);
	ret = hako_transact(data, "V:\n");
	if (!ret)
		ret = hako_parse_v(data);
	mutex_unlock(&data->xfer_lock);
	if (ret) {
		dev_dbg(&intf->dev, "no usable V: reply (not a Hako board?): %d\n",
			ret);
		ret = -ENODEV;
		goto err_kill_urb;
	}

	dev_info(&intf->dev,
		 "Hako-Core Powerboard hw %u.%u fw %u.%u location %u (quirks 0x%x)\n",
		 data->hw_major, data->hw_minor,
		 data->fw_major, data->fw_minor,
		 data->location, data->fw_quirks);

	/*
	 * Snapshot the jumper position so hako_set_pwm can warn when writes
	 * are about to be silently swallowed by motherboard PWM passthrough.
	 * If the read fails we default to "fw active" so we don't generate
	 * spurious warnings; users who care can read jumper_mode to refresh.
	 */
	if (hako_query_jumper(data, &data->jumper_fw_active))
		data->jumper_fw_active = true;

	data->hwmon_dev = hwmon_device_register_with_info(&intf->dev,
							  HAKO_DRV_NAME,
							  data,
							  &hako_chip_info,
							  NULL);
	if (IS_ERR(data->hwmon_dev)) {
		ret = PTR_ERR(data->hwmon_dev);
		dev_err(&intf->dev, "hwmon register failed: %d\n", ret);
		goto err_kill_urb;
	}

	usb_set_intfdata(intf, data);
	return 0;

err_kill_urb:
	hako_rx_stop(data);
err_free_urb:
	usb_free_urb(data->rx_urb);
err_put:
	usb_put_dev(udev);
	return ret;
}

static void hako_disconnect(struct usb_interface *intf)
{
	struct hako_data *data = usb_get_intfdata(intf);
	long defaults[HAKO_NUM_CHAN];

	if (!data)
		return;

	usb_set_intfdata(intf, NULL);
	/*
	 * Tear down hwmon first so no read callback can race with URB free.
	 * hwmon_device_unregister() is synchronous and waits for in-flight
	 * sysfs reads to finish before returning.
	 */
	hwmon_device_unregister(data->hwmon_dev);

	/*
	 * Before letting the device go, push the EEPROM-stored defaults via U:
	 * so the live PWM ends up at the user's configured safe values instead
	 * of whatever the last sysfs writer left it at. The board's firmware
	 * has no DTR-driven fallback (verified empirically — it holds the last
	 * U: indefinitely through DTR drop), so this is the only way to land
	 * fans at a known state on rmmod / hako-release / DKMS reinstall.
	 *
	 * Best-effort: if the device is already gone (unplug) the queries fail
	 * with -ENODEV and we just skip the safety push. The xfer_lock ordering
	 * is fine because hwmon_device_unregister has drained all sysfs reads.
	 */
	mutex_lock(&data->xfer_lock);
	if (hako_query_eeprom_pwm_locked(data, defaults) == 0)
		hako_send_pwm(data, 'U', defaults);
	mutex_unlock(&data->xfer_lock);

	/* Deassert DTR/RTS so cdc-acm's next bind sees a clean transition. */
	hako_set_control_line(data, 0);
	hako_rx_stop(data);
	usb_free_urb(data->rx_urb);
	usb_put_dev(data->udev);

	dev_info(&intf->dev, "disconnected\n");
}

/*
 * Suspend/resume:
 *
 *   suspend  - kill the RX URB so the host stops polling the device while
 *              the system is asleep. Best-effort: any in-flight hako_query
 *              waiter ends up timing out at -ETIMEDOUT.
 *
 *   resume   - resubmit the RX URB, reassert DTR (the Arduino's CDC firmware
 *              treats USB suspend/resume as a DTR transition and drops
 *              incoming bytes until DTR is re-asserted), and invalidate
 *              the live caches. Userspace will reread T:/W:/P: on next
 *              hwmon poll.
 *
 *   reset_resume - same as resume; the firmware doesn't lose state across
 *                  port reset because Vbus stays applied.
 *
 * The pwm_cache is intentionally invalidated too. If the device power-
 * cycled during suspend (Vbus drop on some hosts), the firmware booted
 * back into its EEPROM defaults and our cached "last U:" is wrong. The
 * next sysfs read repopulates from P: which matches the EEPROM value =
 * current live state in that case.
 */
static int hako_suspend(struct usb_interface *intf, pm_message_t message)
{
	struct hako_data *data = usb_get_intfdata(intf);

	if (!data)
		return 0;
	hako_rx_stop(data);
	return 0;
}

static int hako_resume(struct usb_interface *intf)
{
	struct hako_data *data = usb_get_intfdata(intf);
	int ret;

	if (!data)
		return 0;

	ret = hako_rx_start(data);
	if (ret) {
		dev_err(&intf->dev, "rx urb resubmit on resume failed: %d\n",
			ret);
		return ret;
	}

	ret = hako_set_control_line(data, HAKO_CTRL_DTR | HAKO_CTRL_RTS);
	if (ret < 0)
		dev_dbg(&intf->dev, "set_control_line on resume failed: %d\n",
			ret);
	msleep(100);

	mutex_lock(&data->xfer_lock);
	data->fan_cache.valid = false;
	data->power_cache.valid = false;
	data->pwm_cache.valid = false;
	mutex_unlock(&data->xfer_lock);

	return 0;
}

static int hako_reset_resume(struct usb_interface *intf)
{
	return hako_resume(intf);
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
	.reset_resume	= hako_reset_resume,
	.dev_groups	= hako_dev_groups,
	/*
	 * Tell the USB core not to terminate URBs / disable endpoints before
	 * disconnect() — we need to send a final U: with the EEPROM defaults
	 * so fans land in a known state on rmmod / hako-release / DKMS reinstall.
	 * If the device is genuinely disconnected (unplug), the core ignores
	 * this hint and terminates URBs anyway, so our disconnect's safety push
	 * fails fast with -ENODEV in that case.
	 */
	.soft_unbind	= 1,
};

module_usb_driver(hako_driver);

MODULE_AUTHOR("Scott Shanafelt <sgshanaf@gmail.com>");
MODULE_DESCRIPTION("hwmon driver for HakoForge Hako-Core Powerboard");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("0.3.1");
