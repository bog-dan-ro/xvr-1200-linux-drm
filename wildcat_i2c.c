// SPDX-License-Identifier: GPL-2.0
#include "wildcat_kms.h"

static void wc_i2c_setsda(void *data, int state)
{
	struct wc_i2c_bus *bus = data;

	bus->out = (bus->out & ~1u) | !!state;
	writel(bus->out << bus->shift, bus->ctl);
}

static void wc_i2c_setscl(void *data, int state)
{
	struct wc_i2c_bus *bus = data;

	bus->out = (bus->out & ~2u) | (state ? 2 : 0);
	writel(bus->out << bus->shift, bus->ctl);
}

static int wc_i2c_getsda(void *data)
{
	struct wc_i2c_bus *bus = data;

	return (readl(bus->ctl) >> (bus->shift + 2)) & 1;
}

static int wc_i2c_getscl(void *data)
{
	struct wc_i2c_bus *bus = data;

	return (readl(bus->ctl) >> (bus->shift + 3)) & 1;
}

static void wc_i2c_unregister(void *adap)
{
	i2c_del_adapter(adap);
}

/* Register one bus. scl_sense=false skips SCL readback (the vendor lm75
 * code never senses SCL on the sensor bus, so don't gamble the adapter's
 * self-test on an unproven bit; DDC provably senses it — clock stretch). */
int wc_i2c_register(struct device *parent, struct wc_i2c_bus *bus,
			   const char *name, void __iomem *ctl, int shift,
			   bool scl_sense)
{
	int ret;

	bus->ctl = ctl;
	bus->shift = shift;
	bus->out = 3;				/* both lines released */
	writel(bus->out << shift, bus->ctl);

	bus->algo.data = bus;
	bus->algo.setsda = wc_i2c_setsda;
	bus->algo.setscl = wc_i2c_setscl;
	bus->algo.getsda = wc_i2c_getsda;
	bus->algo.getscl = scl_sense ? wc_i2c_getscl : NULL;
	bus->algo.udelay = 5;			/* ~100kHz, DDC-spec safe */
	bus->algo.timeout = usecs_to_jiffies(2200);

	bus->adap.owner = THIS_MODULE;
	bus->adap.algo_data = &bus->algo;
	bus->adap.dev.parent = parent;
	snprintf(bus->adap.name, sizeof(bus->adap.name), "%s", name);

	ret = i2c_bit_add_bus(&bus->adap);
	if (ret)
		return ret;
	return devm_add_action_or_reset(parent, wc_i2c_unregister, &bus->adap);
}

/* ---- LM75 thermal sensor -> hwmon (temp via `sensors` / sysfs) ----------
 * LM75 register map (vendor jfb_getthermal reads the same): 0 = temperature
 * (s16, 9 significant bits, 0.5°C/LSB in the top bits), 2 = T_hyst,
 * 3 = T_os (overtemp setpoint). */
int wc_lm75_read16(struct wc_i2c_bus *bus, u8 reg, s32 *mdeg)
{
	u8 out[2];
	struct i2c_msg msgs[2] = {
		{ .addr = WC_LM75_ADDR, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = WC_LM75_ADDR, .flags = I2C_M_RD, .len = 2,
		  .buf = out },
	};
	int ret;

	ret = i2c_transfer(&bus->adap, msgs, 2);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;
	*mdeg = ((s16)(out[0] << 8 | out[1]) >> 7) * 500;
	return 0;
}

static umode_t wc_hwmon_is_visible(const void *data,
				   enum hwmon_sensor_types type, u32 attr,
				   int channel)
{
	return 0444;
}

static int wc_hwmon_read(struct device *dev, enum hwmon_sensor_types type,
			 u32 attr, int channel, long *val)
{
	struct wc_i2c_bus *bus = dev_get_drvdata(dev);	/* the sensor bus */
	s32 mdeg;
	u8 reg;
	int ret;

	switch (attr) {
	case hwmon_temp_input:
		reg = 0;
		break;
	case hwmon_temp_max:
		reg = 3;	/* LM75 T_os */
		break;
	case hwmon_temp_max_hyst:
		reg = 2;	/* LM75 T_hyst */
		break;
	default:
		return -EOPNOTSUPP;
	}
	ret = wc_lm75_read16(bus, reg, &mdeg);
	if (ret)
		return ret;
	*val = mdeg;
	return 0;
}

static const struct hwmon_channel_info *const wc_hwmon_info[] = {
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT | HWMON_T_MAX |
				 HWMON_T_MAX_HYST),
	NULL
};

static const struct hwmon_ops wc_hwmon_ops = {
	.is_visible = wc_hwmon_is_visible,
	.read = wc_hwmon_read,
};

const struct hwmon_chip_info wc_hwmon_chip = {
	.ops = &wc_hwmon_ops,
	.info = wc_hwmon_info,
};

/*
 * jfb_thermal_arm() programs 70 C T_os with 65 C hysteresis, and its IRQ
 * handler only reports the transition.  Keep the firmware's LM75 registers
 * untouched here: the monitor implements the same thresholds in software and
 * the DRAW path inserts a bounded delay while hot.  Polling runs in process
 * context because the bit-banged I2C adapter may sleep.
 */
static void wc_thermal_monitor_work(struct work_struct *work)
{
	struct wildcat_device *wc = container_of(to_delayed_work(work),
						 struct wildcat_device,
						 thermal_work);
	s32 mdeg;
	int ret;

	if (!READ_ONCE(wc->thermal_monitor_active))
		return;

	ret = wc_lm75_read16(&wc->i2c_sensor, 0, &mdeg);
	if (ret) {
		wc->thermal_read_errors++;
		dev_warn_ratelimited(wc->drm.dev,
			"LM75 temperature read failed (%d); thermal guard retains its previous state\n",
			ret);
	} else {
		WRITE_ONCE(wc->thermal_mdeg, mdeg);
		wc->thermal_samples++;
		if (!READ_ONCE(wc->thermal_throttled) &&
		    mdeg >= WC_THERMAL_TRIP_MDEG) {
			WRITE_ONCE(wc->thermal_throttled, true);
			wc->thermal_throttle_events++;
			drm_warn(&wc->drm,
				 "GPU temperature %d.%03u C reached the %d C jfb limit; slowing DRAW submission\n",
				 mdeg / 1000, (u32)(mdeg % 1000),
				 WC_THERMAL_TRIP_MDEG / 1000);
		} else if (READ_ONCE(wc->thermal_throttled) &&
			   mdeg <= WC_THERMAL_HYST_MDEG) {
			WRITE_ONCE(wc->thermal_throttled, false);
			drm_info(&wc->drm,
				 "GPU temperature %d.%03u C is below %d C; DRAW submission restored\n",
				 mdeg / 1000, (u32)(mdeg % 1000),
				 WC_THERMAL_HYST_MDEG / 1000);
		}
	}

	if (READ_ONCE(wc->thermal_monitor_active))
		schedule_delayed_work(&wc->thermal_work,
				      msecs_to_jiffies(WC_THERMAL_POLL_MS));
}

void wc_thermal_monitor_start(struct wildcat_device *wc)
{
	if (!wc->thermal_sensor_present)
		return;

	INIT_DELAYED_WORK(&wc->thermal_work, wc_thermal_monitor_work);
	WRITE_ONCE(wc->thermal_monitor_active, true);
	schedule_delayed_work(&wc->thermal_work, 0);
	drm_info(&wc->drm,
		 "thermal guard: poll %u ms, slow DRAW at %d C, restore below %d C\n",
		 WC_THERMAL_POLL_MS, WC_THERMAL_TRIP_MDEG / 1000,
		 WC_THERMAL_HYST_MDEG / 1000);
}

void wc_thermal_monitor_stop(struct wildcat_device *wc)
{
	if (!READ_ONCE(wc->thermal_monitor_active))
		return;

	WRITE_ONCE(wc->thermal_monitor_active, false);
	cancel_delayed_work_sync(&wc->thermal_work);
}

int wc_thermal_guard(struct wildcat_device *wc)
{
	if (!READ_ONCE(wc->thermal_monitor_active) ||
	    !READ_ONCE(wc->thermal_throttled))
		return 0;
	if (READ_ONCE(wc->dma_stopping))
		return -ENODEV;

	/* A ring slot holds at most one DRAW, so delaying each new producer
	 * materially reduces sustained engine load without failing the client or
	 * disturbing scanout.  The one-second monitor clears this at 65 C. */
	msleep(WC_THERMAL_RECHECK_MS);
	return READ_ONCE(wc->dma_stopping) ? -ENODEV : 0;
}
