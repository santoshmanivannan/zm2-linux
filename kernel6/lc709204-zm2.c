// SPDX-License-Identifier: GPL-2.0
/*
 * ON Semiconductor LC709204F fuel gauge of the Sony NW-WM1ZM2, for Linux 6.12.
 *
 * Compact port of Sony's GPL lc709204_icx.c (5.4 tree): same registers, CRC-8 checked SMBus words, and the same
 * rule for the device-tree "initializer" table (written only when the gauge reports that it was reset).
 * Left out: Sony's proxy/env interface, the adjust worker and the alert interrupt.
 */
#include <linux/crc8.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/slab.h>

#define REG_CELL_TEMPERATURE	0x08	/* 0.1 K */
#define REG_CELL_VOLTAGE	0x09	/* mV */
#define REG_RSOC		0x0d	/* % */
#define REG_BATTERY_STATUS	0x19
#define STATUS_INITIALIZED	BIT(7)
#define STATUS_DISCHARGING	BIT(6)

DECLARE_CRC8_TABLE(lc_crc);

struct lc709204 {
	struct i2c_client *i2c;
	struct power_supply *psy;
	struct mutex lock;
	u32 full_uah;
};

static int lc_read(struct lc709204 *lc, u8 reg, u16 *val)
{
	u8 b[6] = { lc->i2c->addr << 1, reg, (lc->i2c->addr << 1) | 1 };
	struct i2c_msg msg[2] = {
		{ .addr = lc->i2c->addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = lc->i2c->addr, .flags = I2C_M_RD, .len = 3, .buf = b + 3 },
	};
	int rv;

	mutex_lock(&lc->lock);
	rv = i2c_transfer(lc->i2c->adapter, msg, 2);
	mutex_unlock(&lc->lock);
	if (rv < 0)
		return rv;
	if (crc8(lc_crc, b, 5, 0) != b[5])
		return -EIO;
	*val = b[3] | (b[4] << 8);
	return 0;
}

static int lc_write(struct lc709204 *lc, u8 reg, u16 val)
{
	u8 b[5] = { lc->i2c->addr << 1, reg, val & 0xff, val >> 8 };
	struct i2c_msg msg = { .addr = lc->i2c->addr, .flags = 0, .len = 4, .buf = b + 1 };
	int rv;

	b[4] = crc8(lc_crc, b, 4, 0);
	mutex_lock(&lc->lock);
	rv = i2c_transfer(lc->i2c->adapter, &msg, 1);
	mutex_unlock(&lc->lock);
	return rv < 0 ? rv : 0;
}

static int lc_get_property(struct power_supply *psy, enum power_supply_property psp,
			   union power_supply_propval *val)
{
	struct lc709204 *lc = power_supply_get_drvdata(psy);
	u16 v;
	int rv;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		rv = lc_read(lc, REG_BATTERY_STATUS, &v);
		if (rv)
			return rv;
		if (v & STATUS_DISCHARGING) {
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		} else {
			rv = lc_read(lc, REG_RSOC, &v);
			if (rv)
				return rv;
			val->intval = v >= 100 ? POWER_SUPPLY_STATUS_FULL : POWER_SUPPLY_STATUS_CHARGING;
		}
		return 0;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		rv = lc_read(lc, REG_CELL_VOLTAGE, &v);
		val->intval = v * 1000;
		return rv;
	case POWER_SUPPLY_PROP_CAPACITY:
		rv = lc_read(lc, REG_RSOC, &v);
		val->intval = min_t(int, v, 100);
		return rv;
	case POWER_SUPPLY_PROP_TEMP:
		rv = lc_read(lc, REG_CELL_TEMPERATURE, &v);
		val->intval = (int)v - 2732;	/* 0.1 K -> 0.1 degC */
		return rv;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = lc->full_uah;
		return 0;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		return 0;
	default:
		return -EINVAL;
	}
}

static enum power_supply_property lc_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_TECHNOLOGY,
};

/* the UI and Sony's scripts read /sys/class/power_supply/battery */
static const struct power_supply_desc lc_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = lc_props,
	.num_properties = ARRAY_SIZE(lc_props),
	.get_property = lc_get_property,
};

/* Sony's rule: apply the initializer table only after the gauge has been reset (INITIALIZED bit set) */
static int lc_initialize(struct lc709204 *lc)
{
	struct device *dev = &lc->i2c->dev;
	u16 status;
	u32 *tbl;
	int n, i, rv;

	rv = lc_read(lc, REG_BATTERY_STATUS, &status);
	if (rv)
		return rv;
	if (!(status & STATUS_INITIALIZED))
		return 0;

	n = of_property_count_u32_elems(dev->of_node, "initializer");
	if (n <= 0 || n % 2)
		return 0;
	tbl = kcalloc(n, sizeof(*tbl), GFP_KERNEL);
	if (!tbl)
		return -ENOMEM;
	rv = of_property_read_u32_array(dev->of_node, "initializer", tbl, n);
	for (i = 0; !rv && i < n; i += 2) {
		dev_info(dev, "initialize: reg%02X=%04X\n", tbl[i], tbl[i + 1]);
		rv = lc_write(lc, tbl[i], tbl[i + 1]);
	}
	kfree(tbl);
	if (!rv)
		rv = lc_write(lc, REG_BATTERY_STATUS, 0);
	return rv;
}

static int lc_probe(struct i2c_client *i2c)
{
	struct power_supply_config cfg = {};
	struct lc709204 *lc;
	u16 v;
	int rv;

	lc = devm_kzalloc(&i2c->dev, sizeof(*lc), GFP_KERNEL);
	if (!lc)
		return -ENOMEM;
	lc->i2c = i2c;
	mutex_init(&lc->lock);
	crc8_populate_msb(lc_crc, 0x07);
	of_property_read_u32(i2c->dev.of_node, "full_battery_capacity", &lc->full_uah);

	rv = lc_read(lc, REG_RSOC, &v);
	if (rv)
		return dev_err_probe(&i2c->dev, rv, "gauge not answering\n");
	rv = lc_initialize(lc);
	if (rv)
		dev_warn(&i2c->dev, "initializer failed: %d\n", rv);

	cfg.drv_data = lc;
	cfg.of_node = i2c->dev.of_node;
	lc->psy = devm_power_supply_register(&i2c->dev, &lc_desc, &cfg);
	if (IS_ERR(lc->psy))
		return PTR_ERR(lc->psy);
	dev_info(&i2c->dev, "battery %u%%\n", v);
	return 0;
}

static const struct of_device_id lc_of_match[] = {
	{ .compatible = "shes,lc709204" },
	{ }
};
MODULE_DEVICE_TABLE(of, lc_of_match);

static struct i2c_driver lc_driver = {
	.driver = {
		.name = "lc709204-zm2",
		.of_match_table = lc_of_match,
	},
	.probe = lc_probe,
};
module_i2c_driver(lc_driver);

MODULE_DESCRIPTION("LC709204F fuel gauge (Sony NW-WM1ZM2)");
MODULE_LICENSE("GPL");
