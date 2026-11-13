// SPDX-License-Identifier: GPL-2.0
#include "wildcat_kms.h"
#include <drm/drm_probe_helper.h>
#include <drm/drm_sysfs.h>

/* How long a connect latch must stay quiet before its hot-plug event: the
 * contact bounces, and a monitor's DDC answers some time after the plug. */
#define WC_CONNECT_SETTLE_MS	1000

/* The vendor stores a bare 2-bit value here, so every I2C edge zeroes the rest
 * of the register.  bus->sticky carries the bits that must survive a
 * transaction -- currently only WC_I2C_SENSOR_INT_EN.  Keeping it in the driven
 * value rather than doing a read-modify-write costs no MMIO read per edge and
 * cannot pick up the read-only sense bits. */
static void wc_i2c_write(struct wc_i2c_bus *bus)
{
	writel((bus->out << bus->shift) | bus->sticky, bus->ctl);
}

static void wc_i2c_setsda(void *data, int state)
{
	struct wc_i2c_bus *bus = data;

	bus->out = (bus->out & ~1u) | !!state;
	wc_i2c_write(bus);
}

static void wc_i2c_setscl(void *data, int state)
{
	struct wc_i2c_bus *bus = data;

	bus->out = (bus->out & ~2u) | (state ? 2 : 0);
	wc_i2c_write(bus);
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
	bus->sticky = 0;
	wc_i2c_write(bus);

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

/* ---- head-1 DDC: a read-only adapter on nibble 7:4 of WC_I2C_DDC --------
 *
 * Head 1's DDC lines are bits [7:4] of head 0's register (docs/04-display-and-
 * modeset.md section 4.15.1 [VENDOR]).  Two things follow from sharing it:
 *
 *  - every bit-bang edge stores the whole word.  The vendor writes zero
 *    outside the driven nibble, so its head-0 reads drive head 1's lines low,
 *    and this driver's head-0 adapter does the same.  Here the other way round
 *    holds head 0's nibble RELEASED (3, its idle state) instead, through
 *    bus->sticky: a head-1 read must not pull the main monitor's DDC lines
 *    low.
 *  - the two adapters must never interleave edges, so this one takes head 0's
 *    bus lock (bus->lock_with) instead of its own.
 *
 * Read-only in fact, not just by use: the algorithm passes only what an EDID
 * read is made of -- a one-byte offset write to 0x50, the E-DDC segment
 * pointer at 0x30, and reads from 0x50 -- so nothing through i2c-dev can write
 * a monitor's EEPROM.  No connector uses it, and nothing reads it at probe:
 * registration writes nothing to the register.
 */
#define WC_DDC_HEAD0_RELEASED	0x3	/* head 0's nibble at rest */
#define WC_DDC_EDID_ADDR	0x50
#define WC_DDC_SEGMENT_ADDR	0x30
#define WC_DDC1_HALF_CYCLE_US	40	/* the vendor's fixed DDC delay (4.15.1) */

static void wc_i2c_shared_lock_bus(struct i2c_adapter *adap,
				   unsigned int flags)
{
	struct wc_i2c_bus *bus = container_of(adap, struct wc_i2c_bus, adap);

	i2c_lock_bus(bus->lock_with, flags);
}

static int wc_i2c_shared_trylock_bus(struct i2c_adapter *adap,
				     unsigned int flags)
{
	struct wc_i2c_bus *bus = container_of(adap, struct wc_i2c_bus, adap);

	return i2c_trylock_bus(bus->lock_with, flags);
}

static void wc_i2c_shared_unlock_bus(struct i2c_adapter *adap,
				     unsigned int flags)
{
	struct wc_i2c_bus *bus = container_of(adap, struct wc_i2c_bus, adap);

	i2c_unlock_bus(bus->lock_with, flags);
}

static const struct i2c_lock_operations wc_i2c_shared_lock_ops = {
	.lock_bus = wc_i2c_shared_lock_bus,
	.trylock_bus = wc_i2c_shared_trylock_bus,
	.unlock_bus = wc_i2c_shared_unlock_bus,
};

static int wc_ddc1_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs,
			int num)
{
	struct wc_i2c_bus *bus = container_of(adap, struct wc_i2c_bus, adap);
	int i;

	for (i = 0; i < num; i++) {
		const struct i2c_msg *msg = &msgs[i];
		bool ok;

		if (msg->flags & ~(I2C_M_RD | I2C_M_DMA_SAFE))
			return -EPERM;
		if (msg->flags & I2C_M_RD)
			ok = msg->addr == WC_DDC_EDID_ADDR && msg->len;
		else
			ok = (msg->addr == WC_DDC_EDID_ADDR ||
			      msg->addr == WC_DDC_SEGMENT_ADDR) && msg->len == 1;
		if (!ok)
			return -EPERM;
	}
	/* A head-0 transfer since our last one left this nibble at 0, both
	 * lines driven low.  Release SCL, then SDA: a STOP, so the far end
	 * starts from an idle bus before i2c-algo-bit's START. */
	bus->out = 2;
	wc_i2c_write(bus);
	udelay(WC_DDC1_HALF_CYCLE_US);
	bus->out = 3;
	wc_i2c_write(bus);
	udelay(WC_DDC1_HALF_CYCLE_US);
	return i2c_bit_algo.master_xfer(adap, msgs, num);
}

static u32 wc_ddc1_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C;
}

static const struct i2c_algorithm wc_ddc1_algo = {
	.master_xfer = wc_ddc1_xfer,
	.functionality = wc_ddc1_func,
};

int wc_ddc1_register(struct device *parent, struct wildcat_device *wc)
{
	struct wc_i2c_bus *bus = &wc->i2c_ddc1;
	int ret;

	bus->ctl = wc->regs + WC_I2C_DDC;
	bus->shift = 4;
	bus->out = 3;
	bus->sticky = WC_DDC_HEAD0_RELEASED;
	bus->lock_with = &wc->i2c_ddc.adap;

	bus->algo.data = bus;
	bus->algo.setsda = wc_i2c_setsda;
	bus->algo.setscl = wc_i2c_setscl;
	bus->algo.getsda = wc_i2c_getsda;
	bus->algo.getscl = wc_i2c_getscl;
	bus->algo.udelay = WC_DDC1_HALF_CYCLE_US;
	bus->algo.timeout = usecs_to_jiffies(2200);

	bus->adap.owner = THIS_MODULE;
	bus->adap.algo = &wc_ddc1_algo;
	bus->adap.algo_data = &bus->algo;
	bus->adap.lock_ops = &wc_i2c_shared_lock_ops;
	bus->adap.retries = 3;
	bus->adap.dev.parent = parent;
	snprintf(bus->adap.name, sizeof(bus->adap.name), "wildcat ddc head1");

	ret = i2c_add_adapter(&bus->adap);
	if (ret)
		return ret;
	return devm_add_action_or_reset(parent, wc_i2c_unregister, &bus->adap);
}

/*
 * Head 1's EDID: block 0 and, if it announces one, block 1 (offsets 0 and 128,
 * no segment pointer).  Gated on head 1's display-present bit, as the
 * vendor's read_edid is (0x31c0 bit 5, a Python-block register every mode set
 * reads).  Returns the bytes read in *len; the checksum is the caller's.
 */
int wc_ddc1_read_edid(struct wildcat_device *wc, u8 *buf, size_t size,
		      size_t *len)
{
	u8 offset;
	struct i2c_msg msgs[2] = {
		{ .addr = WC_DDC_EDID_ADDR, .flags = 0, .len = 1,
		  .buf = &offset },
		{ .addr = WC_DDC_EDID_ADDR, .flags = I2C_M_RD, .len = 128 },
	};
	unsigned int blocks = 1, block;
	int ret;

	*len = 0;
	if (!wc->have_ddc1 || size < 128)
		return -ENODEV;
	if (wc_engine_is_wedged(wc) || READ_ONCE(wc->dma_stopping))
		return -EIO;
	if (!(readl(wc->regs + WC_PY_CLKSRC) & WC_PY_CLKSRC_DISP1))
		return -ENXIO;
	for (block = 0; block < blocks; block++) {
		offset = block * 128;
		msgs[1].buf = buf + block * 128;
		ret = i2c_transfer(&wc->i2c_ddc1.adap, msgs, 2);
		if (ret != 2)
			return ret < 0 ? ret : -EIO;
		*len += 128;
		if (!block && buf[126] && size >= 256)
			blocks = 2;
	}
	return 0;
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

/* 16-bit LM75 register write (T_os / T_hyst), MSB first, as
 * jfb_lm75_write_data16@001261f0 does it. */
static int wc_lm75_write16(struct wc_i2c_bus *bus, u8 reg, u16 raw)
{
	u8 buf[3] = { reg, raw >> 8, raw & 0xff };
	struct i2c_msg msg = { .addr = WC_LM75_ADDR, .flags = 0, .len = 3,
			       .buf = buf };
	int ret = i2c_transfer(&bus->adap, &msg, 1);

	return ret == 1 ? 0 : (ret < 0 ? ret : -EIO);
}

static int wc_lm75_read8(struct wc_i2c_bus *bus, u8 reg, u8 *val)
{
	struct i2c_msg msgs[2] = {
		{ .addr = WC_LM75_ADDR, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = WC_LM75_ADDR, .flags = I2C_M_RD, .len = 1, .buf = val },
	};
	int ret = i2c_transfer(&bus->adap, msgs, 2);

	return ret == 2 ? 0 : (ret < 0 ? ret : -EIO);
}

static int wc_lm75_write8(struct wc_i2c_bus *bus, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	struct i2c_msg msg = { .addr = WC_LM75_ADDR, .flags = 0, .len = 2,
			       .buf = buf };
	int ret = i2c_transfer(&bus->adap, &msg, 1);

	return ret == 1 ? 0 : (ret < 0 ? ret : -EIO);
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
 * Two delivery modes for the same guard.
 *
 * POLLED (thermal_irq=0, the reference arm): read the LM75 once a second and
 * apply the 70/65 C trip in software, leaving the sensor's firmware-programmed
 * T_os and T_hyst untouched.  This is what the driver did before the
 * interrupt-driven guard below.
 *
 * INTERRUPT-DRIVEN (thermal_irq=1, the default): reproduce the
 * vendor mechanism.
 * jfb_thermal_arm@001266b0 writes T_hyst = 0x4100 (65.0 C), T_os = 0x4600
 * (70.0 C) and config = 0x02, then sets WC_I2C_SENSOR_INT_EN; the LM75's OS pin
 * drives the leaf WC_I2C_SENSOR_OS inside the shared WC_INTR_TOMCAT group in
 * PY_CSR, and jfb_thermal_intr@0012656c reads the sensor to report the
 * transition.  Config bit 1 puts the LM75 in INTERRUPT mode, where OS latches
 * on a trip and is released by a register read, which is what lets us mask the
 * source and finish the work later.
 *
 * The port cannot copy the vendor's shape.  Solaris runs ifb_intr as a
 * blockable interrupt thread and bit-bangs ~237 us of I2C inside it; a Linux
 * hardirq cannot, because i2c_transfer() takes the adapter's bus_lock mutex.
 * So the ISR masks WC_INTR_TOMCAT and defers, and the worker re-arms only once
 * the OS leaf reads clear.  On a shared IRQ line that mask-then-defer is not
 * optional: it is the only thing that bounds a source we cannot clear from the
 * handler.
 *
 * Whether WC_I2C_SENSOR_INT_EN is a writable gate at all is UNPROVED - see
 * wildcat_regs.h.  We set it through bus->sticky so that, unlike the vendor, an
 * LM75 read cannot clear it; if the bit turns out to be read-only that is
 * harmless.
 */
static void wc_thermal_irq_rearm(struct wildcat_device *wc);
static void wc_connect_poll(struct wildcat_device *wc);

static void wc_thermal_monitor_work(struct work_struct *work)
{
	struct wildcat_device *wc = container_of(to_delayed_work(work),
						 struct wildcat_device,
						 thermal_work);
	s32 mdeg;
	int ret;

	if (!READ_ONCE(wc->thermal_monitor_active) ||
	    READ_ONCE(wc->dma_stopping) || wc_engine_is_wedged(wc))
		return;

	wc_connect_poll(wc);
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

	/* Recovery path for interrupt mode.  If the ISR masked the source and
	 * the worker could not finish -- an I2C error, or the OS pin still
	 * asserted -- the source stays masked until someone re-arms it, and
	 * this periodic pass is that someone.  Re-arm only on a clear leaf. */
	if (wc->thermal_irq_armed && READ_ONCE(wc->thermal_irq_pending) &&
	    !(readl(wc->regs + WC_I2C_SENSOR) & WC_I2C_SENSOR_OS))
		wc_thermal_irq_rearm(wc);

	/* Interrupt delivery earns the slow telemetry interval.  If the source
	 * was given up (stormed) or is masked awaiting this worker, it has not,
	 * and the guard must not silently become 10x less responsive than the
	 * polled mode it replaced. */
	if (READ_ONCE(wc->thermal_monitor_active)) {
		unsigned int ms = WC_THERMAL_POLL_MS;

		if (wc->thermal_irq_armed && !READ_ONCE(wc->thermal_irq_stormed))
			ms = READ_ONCE(wc->thermal_irq_pending) ?
			     WC_THERMAL_IRQ_RETRY_MS : WC_THERMAL_IRQ_POLL_MS;
		schedule_delayed_work(&wc->thermal_work, msecs_to_jiffies(ms));
	}
}

/*
 * The monitor-connect leaf, 0x31c0 bit 1.  wc->irq_lock held.
 *
 * Any connect or disconnect on either head latches it, and while it is latched
 * the board sends no video signal at all; it is write-1-to-clear.  This is
 * RHEL3 WCInterruptRoutine@0003b8e8..0003b922 exactly: clear bits 0 and 4,
 * re-derive them from the present bits 3 and 5, and write the word back with
 * bit 1 still set, which is the acknowledge.  A Python-block register, read by
 * every mode set and DDC probe, never a routed Cougar access.  Returns true if
 * the leaf was latched.
 */
static bool wc_connect_ack_locked(struct wildcat_device *wc)
{
	u32 v;

	lockdep_assert_held(&wc->irq_lock);
	v = readl(wc->regs + WC_PY_CLKSRC);
	wc->connect_status = v & 0xff;
	if (!(v & WC_PY_CLKSRC_CONNECT))
		return false;
	v &= ~(WC_PY_CLKSRC_BIT0 | WC_PY_CLKSRC_BIT4);
	if (v & WC_PY_CLKSRC_DISP0)
		v |= WC_PY_CLKSRC_BIT0;
	if (v & WC_PY_CLKSRC_DISP1)
		v |= WC_PY_CLKSRC_BIT4;
	writel(v, wc->regs + WC_PY_CLKSRC);
	readl(wc->regs + WC_PY_CLKSRC);		/* posted-write flush, as the vendor */
	wc->connect_acks++;
	/* Every further latch of a bouncing contact pushes the event out again,
	 * so one event follows the last edge (wc_connect_uevent_work). */
	mod_delayed_work(system_wq, &wc->connect_work,
			 msecs_to_jiffies(WC_CONNECT_SETTLE_MS));
	return true;
}

/*
 * A connect or disconnect on either head: tell userspace, as any DRM driver
 * does on a hot-plug, so a compositor or X re-probes the outputs.
 *
 * Usually the uevent alone (drm_sysfs_hotplug_event), not
 * drm_kms_helper_hotplug_event: the latter also hands the event to the fbdev
 * client, which with no master re-probes and commits a mode set on head 0 --
 * and a TV on head 1 drops its hot-plug line whenever it goes to standby,
 * which on this undriven head is every time it is switched on.
 *
 * Head 0 has a .detect (0x31c0 bit 3).  When the present bit disagrees with
 * what head 0's connector last probed, its status changed, and then the full event goes out, so the console follows a monitor
 * plugged into or pulled out of head 0.  A head-1 flap never changes head 0,
 * so it stays a bare uevent.  connector.status is read unlocked: a stale value
 * costs one extra or one missing fbdev re-probe, and the uevent goes out
 * either way.
 *
 * Debounced by WC_CONNECT_SETTLE_MS after the last latch.  Measured on head 0:
 * pulling the cable latched 10 times within a second, and a re-probe run as
 * the cable went back in read no EDID (the 23-mode fallback list) where one a
 * little later read all 256 bytes (28 modes).
 */
static void wc_connect_uevent_work(struct work_struct *work)
{
	struct wildcat_device *wc = container_of(to_delayed_work(work),
						 struct wildcat_device,
						 connect_work);
	bool probed = READ_ONCE(wc->connector.status) ==
		      connector_status_connected;
	bool present;
	int idx;

	if (!drm_dev_enter(&wc->drm, &idx))
		return;
	if (wc_engine_is_wedged(wc) || READ_ONCE(wc->dma_stopping))
		goto out;
	/* Live, as .detect reads it: the bit may settle after the latch. */
	present = !wc_engine_is_wedged(wc) &&
		  (readl(wc->regs + WC_PY_CLKSRC) & WC_PY_CLKSRC_DISP0);
	if (wc->dual_head) {
		wc_display_hotplug(wc);
		drm_kms_helper_hotplug_event(&wc->drm);
	} else if (present != probed) {
		drm_kms_helper_hotplug_event(&wc->drm);
		wc->connect_head0_changes++;
	} else {
		drm_sysfs_hotplug_event(&wc->drm);
	}
	wc->connect_uevents++;
out:
	drm_dev_exit(idx);
}

/*
 * The backstop for a connect event no interrupt delivered: thermal_irq=0, a
 * group given up as stormed, or a module that has not armed it yet.  Run from
 * the telemetry pass, so the screen comes back within one poll interval.
 */
static void wc_connect_poll(struct wildcat_device *wc)
{
	unsigned long flags;

	spin_lock_irqsave(&wc->irq_lock, flags);
	if (wc_connect_ack_locked(wc))
		wc->connect_polled++;
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

/* Hardirq context, wc->irq_lock held, WC_INTR_TOMCAT seen in PY_CSR.
 *
 * The group is shared by two leaves, as in ifb_intr@00105334: the monitor
 * connect leaf and the LM75 OS pin.  The connect leaf is acknowledged here and
 * now, because the picture is gone until it is.  If the OS pin is not asserted
 * the thermal guard has nothing to do and must not mask anything.  If it is,
 * drop our enable (wc_intr_enable_mask() reads thermal_irq_pending, and the
 * caller's acknowledging write installs the new mask) and hand the sensor read
 * to process context.
 */
bool wc_thermal_irq(struct wildcat_device *wc)
{
	bool connect;

	if (!wc->thermal_irq_armed || wc->thermal_irq_stormed)
		return false;
	connect = wc_connect_ack_locked(wc);
	if (!(readl(wc->regs + WC_I2C_SENSOR) & WC_I2C_SENSOR_OS)) {
		if (connect) {
			wc->thermal_irq_spurious_run = 0;
			return false;
		}
		/* Neither leaf we know of is set.  If the group is level-driven
		 * from a third member, acking without masking livelocks the line
		 * -- and Linux's spurious-IRQ watchdog cannot save us, because
		 * wc_irq() legitimately returns IRQ_HANDLED on every one of these
		 * passes.  Give the source up rather than take that risk; the
		 * telemetry pass still polls both leaves. */
		wc->thermal_irq_spurious++;
		if (++wc->thermal_irq_spurious_run >= WC_THERMAL_IRQ_SPURIOUS_MAX &&
		    !wc->thermal_irq_stormed) {
			wc->thermal_irq_stormed = true;
			drm_warn(&wc->drm,
				 "thermal: WC_INTR_TOMCAT asserted %u times with neither the LM75 nor the monitor-connect leaf set. Disabling the group interrupt and reverting to the %u ms poll\n",
				 wc->thermal_irq_spurious_run, WC_THERMAL_POLL_MS);
		}
		return false;
	}
	wc->thermal_irq_spurious_run = 0;
	if (wc->thermal_irq_pending)	/* already masked, worker still owed */
		return true;
	wc->thermal_irq_pending = true;
	wc->thermal_irqs++;
	schedule_work(&wc->thermal_irq_work);
	return true;
}

/* Re-enable WC_INTR_TOMCAT after the worker has drained the condition. */
static void wc_thermal_irq_rearm(struct wildcat_device *wc)
{
	unsigned long flags;

	spin_lock_irqsave(&wc->irq_lock, flags);
	if (wc->thermal_irq_pending) {
		wc->thermal_irq_pending = false;
		wc->thermal_irq_rearms++;
		if (!READ_ONCE(wc->dma_stopping))
			wc_intr_rearm(wc);
	}
	spin_unlock_irqrestore(&wc->irq_lock, flags);
}

static void wc_thermal_irq_worker(struct work_struct *work)
{
	struct wildcat_device *wc = container_of(work, struct wildcat_device,
						 thermal_irq_work);
	s32 mdeg;
	u32 gpio;
	int ret;

	if (!READ_ONCE(wc->thermal_monitor_active) ||
	    READ_ONCE(wc->dma_stopping) || wc_engine_is_wedged(wc))
		return;

	/* In LM75 interrupt mode this read is also what releases the latched
	 * OS pin, so it is the acknowledgement as well as the measurement. */
	ret = wc_lm75_read16(&wc->i2c_sensor, WC_LM75_REG_TEMP, &mdeg);
	if (ret) {
		wc->thermal_read_errors++;
		dev_warn_ratelimited(wc->drm.dev,
			"LM75 read failed in the thermal IRQ worker (%d); source stays masked, retrying\n",
			ret);
		/* Deliberately do NOT re-arm: the condition may still be
		 * asserted and we would take the interrupt straight back.
		 * mod_delayed_work, not schedule_delayed_work: thermal_work is
		 * essentially always pending (it re-queues itself every pass),
		 * and queue_delayed_work() on a pending dwork is a no-op -- it
		 * never shortens an armed timer, so the backoff would silently
		 * become whatever was left of the telemetry interval. */
		mod_delayed_work(system_wq, &wc->thermal_work,
				 msecs_to_jiffies(WC_THERMAL_IRQ_RETRY_MS));
		return;
	}

	WRITE_ONCE(wc->thermal_mdeg, mdeg);
	wc->thermal_samples++;

	/* Derive the throttle state from the temperature we just measured, not
	 * from a remembered edge.  The vendor alternates a software flag bit
	 * instead, which desynchronises permanently on one missed or failed
	 * edge -- and it never re-arms across suspend/resume. */
	if (!READ_ONCE(wc->thermal_throttled) && mdeg >= WC_THERMAL_TRIP_MDEG) {
		WRITE_ONCE(wc->thermal_throttled, true);
		wc->thermal_throttle_events++;
		drm_warn(&wc->drm,
			 "GPU temperature %d.%03u C reached the %d C jfb limit (thermal interrupt); slowing DRAW submission\n",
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

	/* Only re-arm once the leaf is provably clear. */
	gpio = readl(wc->regs + WC_I2C_SENSOR);
	if (gpio & WC_I2C_SENSOR_OS) {
		/* Still hot (or the pin did not release).  Same reasoning as
		 * above: mod_delayed_work so the retry deadline actually wins
		 * over the already-armed telemetry timer. */
		mod_delayed_work(system_wq, &wc->thermal_work,
				 msecs_to_jiffies(WC_THERMAL_IRQ_RETRY_MS));
		return;
	}
	wc_thermal_irq_rearm(wc);
}

/* Program the sensor the way jfb_thermal_arm does, saving what we displace.
 * Order is the vendor's: T_hyst, then T_os, then config. */
static int wc_thermal_irq_arm(struct wildcat_device *wc)
{
	struct wc_i2c_bus *bus = &wc->i2c_sensor;
	unsigned long flags;
	s32 tos, thyst;
	u8 conf;
	int ret;

	ret = wc_lm75_read16(bus, WC_LM75_REG_TOS, &tos);
	if (!ret)
		ret = wc_lm75_read16(bus, WC_LM75_REG_THYST, &thyst);
	if (!ret)
		ret = wc_lm75_read8(bus, WC_LM75_REG_CONF, &conf);
	if (ret) {
		drm_warn(&wc->drm,
			 "thermal: cannot read the LM75 (%d); staying in polled mode\n",
			 ret);
		return ret;
	}
	wc->thermal_saved_tos = (u16)((tos / 500) << 7);
	wc->thermal_saved_thyst = (u16)((thyst / 500) << 7);
	wc->thermal_saved_conf = conf;
	wc->thermal_regs_saved = true;

	ret = wc_lm75_write16(bus, WC_LM75_REG_THYST, WC_LM75_THYST_RAW);
	if (!ret)
		ret = wc_lm75_write16(bus, WC_LM75_REG_TOS, WC_LM75_TOS_RAW);
	if (!ret)
		ret = wc_lm75_write8(bus, WC_LM75_REG_CONF, WC_LM75_CONF_ARM);
	if (ret) {
		drm_warn(&wc->drm,
			 "thermal: cannot program the LM75 (%d); restoring it and staying in polled mode\n",
			 ret);
		/* An earlier write in the sequence may have landed, leaving the
		 * sensor with our T_hyst against the firmware's T_os.  Nothing
		 * else will ever undo it: wc_thermal_irq_disarm() returns early
		 * on !thermal_irq_armed, which we never set. */
		wc_lm75_write16(bus, WC_LM75_REG_THYST, wc->thermal_saved_thyst);
		wc_lm75_write16(bus, WC_LM75_REG_TOS, wc->thermal_saved_tos);
		wc_lm75_write8(bus, WC_LM75_REG_CONF, wc->thermal_saved_conf);
		wc->thermal_regs_saved = false;
		return ret;
	}

	/* Take the adapter lock so this cannot race a transaction's own write
	 * of the same register. */
	i2c_lock_bus(&bus->adap, I2C_LOCK_ROOT_ADAPTER);
	bus->sticky |= WC_I2C_SENSOR_INT_EN;
	writel((bus->out << bus->shift) | bus->sticky, bus->ctl);
	i2c_unlock_bus(&bus->adap, I2C_LOCK_ROOT_ADAPTER);

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc->thermal_irq_armed = true;
	wc->thermal_irq_pending = false;
	wc_intr_rearm(wc);
	spin_unlock_irqrestore(&wc->irq_lock, flags);

	drm_info(&wc->drm,
		 "thermal guard: interrupt-driven (LM75 T_os %d C / T_hyst %d C, config 0x%02x), telemetry poll %u ms\n",
		 WC_THERMAL_TRIP_MDEG / 1000, WC_THERMAL_HYST_MDEG / 1000,
		 WC_LM75_CONF_ARM, WC_THERMAL_IRQ_POLL_MS);
	return 0;
}

/* Vendor teardown order (ddi_remove_intr then clear bit 5), with the enable
 * dropped first because our IRQ may be shared and still live. */
static void wc_thermal_irq_disarm(struct wildcat_device *wc, bool hardware_ok)
{
	struct wc_i2c_bus *bus = &wc->i2c_sensor;
	unsigned long flags;

	if (!wc->thermal_irq_armed)
		return;

	spin_lock_irqsave(&wc->irq_lock, flags);
	wc->thermal_irq_armed = false;
	wc->thermal_irq_pending = false;
	if (hardware_ok && !READ_ONCE(wc->dma_stopping))
		wc_intr_rearm(wc);
	spin_unlock_irqrestore(&wc->irq_lock, flags);

	cancel_work_sync(&wc->thermal_irq_work);

	i2c_lock_bus(&bus->adap, I2C_LOCK_ROOT_ADAPTER);
	bus->sticky &= ~WC_I2C_SENSOR_INT_EN;
	if (hardware_ok)
		writel((bus->out << bus->shift) | bus->sticky, bus->ctl);
	i2c_unlock_bus(&bus->adap, I2C_LOCK_ROOT_ADAPTER);

	if (hardware_ok && wc->thermal_regs_saved) {
		wc_lm75_write16(bus, WC_LM75_REG_THYST, wc->thermal_saved_thyst);
		wc_lm75_write16(bus, WC_LM75_REG_TOS, wc->thermal_saved_tos);
		wc_lm75_write8(bus, WC_LM75_REG_CONF, wc->thermal_saved_conf);
		wc->thermal_regs_saved = false;
	}
}

void wc_thermal_monitor_start(struct wildcat_device *wc)
{
	if (!wc->thermal_sensor_present)
		return;

	INIT_DELAYED_WORK(&wc->thermal_work, wc_thermal_monitor_work);
	INIT_WORK(&wc->thermal_irq_work, wc_thermal_irq_worker);
	/* Both acknowledgement sites (the group handler and the telemetry pass)
	 * run only between this start and the stop below. */
	INIT_DELAYED_WORK(&wc->connect_work, wc_connect_uevent_work);
	WRITE_ONCE(wc->thermal_monitor_active, true);

	/* Interrupt delivery needs an IRQ we actually own.  Fall back to the
	 * polled guard on any failure -- the guard itself must never be lost. */
	if (param_thermal_irq && READ_ONCE(wc->irq_requested))
		wc_thermal_irq_arm(wc);
	else if (param_thermal_irq)
		drm_warn(&wc->drm,
			 "thermal: thermal_irq=1 but no IRQ was requested; staying in polled mode\n");

	schedule_delayed_work(&wc->thermal_work, 0);
	if (!wc->thermal_irq_armed)
		drm_info(&wc->drm,
			 "thermal guard: poll %u ms, slow DRAW at %d C, restore below %d C\n",
			 WC_THERMAL_POLL_MS, WC_THERMAL_TRIP_MDEG / 1000,
			 WC_THERMAL_HYST_MDEG / 1000);
}

void wc_thermal_monitor_stop(struct wildcat_device *wc, bool hardware_ok)
{
	if (!READ_ONCE(wc->thermal_monitor_active))
		return;

	/* Quiesce telemetry before disarming. Recovery passes hardware_ok only
	 * after guarded preflight; teardown of a poisoned aperture must cancel
	 * software work without attempting to restore sensor registers. */
	WRITE_ONCE(wc->thermal_monitor_active, false);
	cancel_delayed_work_sync(&wc->thermal_work);
	wc_thermal_irq_disarm(wc, hardware_ok);
	cancel_work_sync(&wc->thermal_irq_work);
	cancel_delayed_work_sync(&wc->connect_work);
}

/*
 * Forced-trip instrument: /sys/kernel/debug/dri/0/wildcat_thermal_probe
 *
 * There is no other way to exercise the interrupt path on a cool board, and
 * "it armed and stayed quiet" is not evidence that it can FIRE.  Reading this
 * file drops the LM75's T_os below the current temperature, which asserts the
 * OS pin and so the shared WC_INTR_TOMCAT group, waits for the ISR and the
 * worker to run, then restores T_os and waits for the re-arm.
 *
 * It is deliberately a read-only seq_file (same shape as wildcat_msaa_probe):
 * the whole transaction runs in process context, where the bit-banged I2C is
 * allowed to sleep, and every step is reported so a failure is legible rather
 * than silent.  It only touches the LM75 over I2C -- no GPU register is written
 * by this function.
 */
int wc_thermal_probe_run(struct seq_file *m, struct wildcat_device *wc)
{
	u32 irqs0, spur0, rearm0, samples0;
	s32 mdeg, restore_mdeg;
	u16 trip_raw;
	int ret, i;

	if (!wc->thermal_sensor_present) {
		seq_puts(m, "no LM75 on this board\n");
		return 0;
	}
	if (!wc->thermal_irq_armed) {
		seq_puts(m, "thermal interrupt not armed (load with thermal_irq=1)\n");
		return 0;
	}

	ret = wc_lm75_read16(&wc->i2c_sensor, WC_LM75_REG_TEMP, &mdeg);
	if (ret) {
		seq_printf(m, "LM75 temperature read failed (%d)\n", ret);
		return 0;
	}
	/* 5 C below ambient, rounded to the LM75's 0.5 C grid. */
	trip_raw = (u16)(((mdeg - 5000) / 500) << 7);
	irqs0 = wc->thermal_irqs;
	spur0 = wc->thermal_irq_spurious;
	rearm0 = wc->thermal_irq_rearms;
	samples0 = wc->thermal_samples;

	seq_printf(m, "start        %d.%03u C, T_os -> %d.%03u C (raw 0x%04x)\n",
		   mdeg / 1000, (u32)(mdeg % 1000),
		   (mdeg - 5000) / 1000, (u32)((mdeg - 5000) % 1000), trip_raw);
	seq_printf(m, "before       irqs %u, spurious %u, re-arms %u, samples %u, GPIO 0x%08x, PY_CSR 0x%08x\n",
		   irqs0, spur0, rearm0, samples0,
		   readl(wc->regs + WC_I2C_SENSOR), readl(wc->regs + WC_INTR_STATUS));

	ret = wc_lm75_write16(&wc->i2c_sensor, WC_LM75_REG_TOS, trip_raw);
	if (ret) {
		seq_printf(m, "FAILED to lower T_os (%d); nothing changed\n", ret);
		return 0;
	}

	/* The OS pin asserts within one LM75 conversion (max 300 ms). */
	for (i = 0; i < 20; i++) {
		msleep(50);
		if (wc->thermal_irqs != irqs0)
			break;
	}
	seq_printf(m, "after trip   irqs %u (+%u), spurious %u (+%u), pending %s, GPIO 0x%08x, PY_CSR 0x%08x  [%d ms]\n",
		   wc->thermal_irqs, wc->thermal_irqs - irqs0,
		   wc->thermal_irq_spurious, wc->thermal_irq_spurious - spur0,
		   wc->thermal_irq_pending ? "yes" : "no",
		   readl(wc->regs + WC_I2C_SENSOR), readl(wc->regs + WC_INTR_STATUS),
		   (i + 1) * 50);

	restore_mdeg = (s32)WC_LM75_TOS_RAW;
	ret = wc_lm75_write16(&wc->i2c_sensor, WC_LM75_REG_TOS, WC_LM75_TOS_RAW);
	seq_printf(m, "restore      T_os -> raw 0x%04x (%d C)%s\n", WC_LM75_TOS_RAW,
		   WC_THERMAL_TRIP_MDEG / 1000, ret ? " -- WRITE FAILED" : "");

	/* Re-arm is owed to the worker or the telemetry pass; give it room. */
	for (i = 0; i < 60; i++) {
		msleep(100);
		if (!wc->thermal_irq_pending && wc->thermal_irq_armed)
			break;
	}
	seq_printf(m, "after restore irqs %u, spurious %u, re-arms %u (+%u), samples %u (+%u), pending %s, stormed %s  [%d ms]\n",
		   wc->thermal_irqs, wc->thermal_irq_spurious,
		   wc->thermal_irq_rearms, wc->thermal_irq_rearms - rearm0,
		   wc->thermal_samples, wc->thermal_samples - samples0,
		   wc->thermal_irq_pending ? "yes" : "no",
		   wc->thermal_irq_stormed ? "YES" : "no",
		   (i + 1) * 100);
	seq_printf(m, "final        GPIO 0x%08x, PY_CSR 0x%08x, temp %d mC\n",
		   readl(wc->regs + WC_I2C_SENSOR), readl(wc->regs + WC_INTR_STATUS),
		   READ_ONCE(wc->thermal_mdeg));
	(void)restore_mdeg;
	return 0;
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
