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
