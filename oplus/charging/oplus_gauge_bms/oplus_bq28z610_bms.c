// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only BQ28Z610/BQ27541/ZY0603 external gauge bridge for SM8250 5.15
 * SMB5 consumer and SuperVOOC/VOOC fast-charge coordination.
 *
 * Implements zero-blocking allow_reading cache gating (matching stock OPLUS
 * oplus_bq27541 behavior), serialized pack + 2S per-cell DAStatus1 refresh,
 * and IIO + minimal "bms" power_supply publication.
 */
#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "oplus_bms_api.h"

#define BQ_REG_CNTL			0x00
#define BQ_REG_TEMP			0x06
#define BQ_REG_VOLT			0x08
#define BQ_REG_FLAGS			0x0a
#define BQ_REG_RM			0x10
#define BQ_REG_FCC			0x12
#define BQ_REG_AI			0x14
#define BQ_REG_TTE			0x16
#define BQ_REG_TTF			0x18
#define BQ_REG_CC			0x2a
#define BQ_REG_SOC			0x2c
#define BQ_REG_SOH			0x2e

#define BQ28Z610_MAC_CELL_EN_ADDR	0x3e
#define BQ28Z610_MAC_CELL_CMD_DA1	0x0071
#define BQ28Z610_MAC_CELL_CMD_QMAX	0x0075
#define BQ28Z610_MAC_CELL_DATA_ADDR	0x40

#define OPLUS_DEFAULT_DESIGN_CAP_MAH	4500
#define OPLUS_DEFAULT_VBATT_NUM		2

#define BQ_CTRL_DEVICE_TYPE		0x0001
#define BQ_DEVICE_TYPE_BQ28Z610		0xffa5
#define BQ_DEVICE_TYPE_BQ27541		0x0541
#define BQ_DEVICE_TYPE_ZY0603		0xa5ff
#define TENTH_K_TO_TENTH_C		(-2731)

#define OPLUS_BMS_CACHE_TTL_MS		500

#define QUP2_VOTE_REG			0x52010
#define QUP2_SE2_GATES			(BIT(6) | BIT(2) | BIT(1))
#define QUP2_SE2_STATUS			0x1e26c
#define QUP2_SE2_RCG			0x1e270
#define QUP2_SE2_RCG_CFG		0x1e274
#define GCC_CMD_UPDATE			BIT(0)
#define GCC_CMD_ROOT_EN			BIT(1)
#define GCC_CFG_MASK			((BIT(5) - 1) | (0x7 << 8) | (0x3 << 12) | BIT(20))
#define GCC_CFG_19P2M			(BIT(0) | BIT(20))
#define GCC_BRANCH_CLK_OFF		BIT(31)

static int oplus_bms_setup_se2(struct device *dev, struct regmap *gcc)
{
	unsigned int val, status;
	int ret, i, vote_ret;

	ret = regmap_read(gcc, QUP2_VOTE_REG, &val);
	if (!ret)
		dev_info(dev, "gcc qup2 vote reg before: 0x%08x\n", val);

	ret = regmap_update_bits(gcc, QUP2_SE2_RCG_CFG,
				 GCC_CFG_MASK, GCC_CFG_19P2M);
	if (!ret)
		ret = regmap_update_bits(gcc, QUP2_SE2_RCG,
					 GCC_CMD_UPDATE, GCC_CMD_UPDATE);
	for (i = 0; !ret && i < 500; i++) {
		ret = regmap_read(gcc, QUP2_SE2_RCG, &val);
		if (ret || !(val & GCC_CMD_UPDATE))
			break;
		udelay(1);
	}
	if (!ret)
		ret = regmap_update_bits(gcc, QUP2_SE2_RCG,
					 GCC_CMD_ROOT_EN, GCC_CMD_ROOT_EN);
	if (ret) {
		dev_warn(dev, "failed to configure QUPv3 SE2 clock source: %d\n", ret);
		return ret;
	}

	vote_ret = regmap_update_bits(gcc, QUP2_VOTE_REG,
				      QUP2_SE2_GATES, QUP2_SE2_GATES);
	if (vote_ret) {
		dev_warn(dev, "failed to vote QUPv3 wrapper-2 gates: %d\n", vote_ret);
		return vote_ret;
	}

	status = GCC_BRANCH_CLK_OFF;
	for (i = 0; i < 500; i++) {
		ret = regmap_read(gcc, QUP2_SE2_STATUS, &status);
		if (ret || !(status & GCC_BRANCH_CLK_OFF))
			break;
		udelay(10);
	}

	if (!regmap_read(gcc, QUP2_VOTE_REG, &val))
		dev_info(dev, "gcc qup2 vote reg after: 0x%08x\n", val);
	if (!regmap_read(gcc, QUP2_SE2_RCG, &val))
		dev_info(dev, "gcc qup2 se2 rcg cmd: 0x%08x\n", val);
	if (!regmap_read(gcc, QUP2_SE2_RCG_CFG, &val))
		dev_info(dev, "gcc qup2 se2 rcg cfg: 0x%08x\n", val);
	dev_info(dev, "gcc qup2 se2 status: 0x%08x (%s)\n", status,
		 (status & GCC_BRANCH_CLK_OFF) ? "gated" : "running");

	if (ret)
		return ret;
	return (status & GCC_BRANCH_CLK_OFF) ? -EIO : 0;
}

static int oplus_bms_enable_qupv3_2_se2_clocks(struct device *dev)
{
	struct platform_device *pdev;
	struct device_node *np;
	struct regmap *gcc;
	int ret = -EPROBE_DEFER;

	/*
	 * A syscon lookup prepares GCC input 0 (bi_tcxo) for the lifetime
	 * of the map. Use the GCC driver's own MMIO map instead.
	 */
	np = of_find_compatible_node(NULL, NULL, "qcom,gcc-sm8250");
	if (!np)
		return -ENODEV;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -EPROBE_DEFER;

	/* Protect the devm map against unbind without waiting on a supplier. */
	if (device_trylock(&pdev->dev)) {
		gcc = dev_get_regmap(&pdev->dev, NULL);
		if (gcc)
			ret = oplus_bms_setup_se2(dev, gcc);
		device_unlock(&pdev->dev);
	}
	put_device(&pdev->dev);
	return ret;
}

enum oplus_bms_channel {
	OPLUS_BMS_DEBUG_BATTERY,
	OPLUS_BMS_CAPACITY,
	OPLUS_BMS_REAL_CAPACITY,
	OPLUS_BMS_CC_SOC,
	OPLUS_BMS_CURRENT_NOW,
	OPLUS_BMS_VOLTAGE_NOW,
	OPLUS_BMS_VOLTAGE_MAX,
	OPLUS_BMS_CHARGE_FULL,
	OPLUS_BMS_RESISTANCE_ID,
	OPLUS_BMS_TEMP,
	OPLUS_BMS_CHARGE_COUNTER,
	OPLUS_BMS_CYCLE_COUNT,
	OPLUS_BMS_CHARGE_FULL_DESIGN,
	OPLUS_BMS_TIME_TO_FULL_NOW,
	OPLUS_BMS_MAX_CHANNELS,
};

struct oplus_bms_dev {
	struct i2c_client *client;
	struct device *dev;
	struct mutex lock;
	struct iio_dev *indio;
	struct power_supply *bms_psy;
	bool identity_valid;
	bool has_cache;
	unsigned long last_refresh_jiffies;
	u16 device_type;
	int soc;
	int real_soc;
	int current_ua;
	int voltage_uv;
	int temp_decic;
	int rm_uah;
	int fcc_uah;
	int cycles;
	int soh;
	int design_cap_mah;
	int vbatt_num;
	bool smart_chg_soh_support;
	int ttf_s;
	int tte_s;
	u16 flags;
	struct oplus_bms_snapshot snap;
};

static struct oplus_bms_dev *g_oplus_bms;
static atomic_t g_bms_allow_reading = ATOMIC_INIT(1);

#define OPLUS_BMS_CHAN(_idx, _name, _type) \
	[OPLUS_BMS_##_idx] = { \
		.type = (_type), \
		.channel = OPLUS_BMS_##_idx, \
		.indexed = 1, \
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED), \
		.datasheet_name = (_name), \
	}

static const struct iio_chan_spec oplus_bms_channels[] = {
	OPLUS_BMS_CHAN(DEBUG_BATTERY, "debug_battery", IIO_INDEX),
	OPLUS_BMS_CHAN(CAPACITY, "capacity", IIO_ENERGY),
	OPLUS_BMS_CHAN(REAL_CAPACITY, "real_capacity", IIO_ENERGY),
	OPLUS_BMS_CHAN(CC_SOC, "cc_soc", IIO_ENERGY),
	OPLUS_BMS_CHAN(CURRENT_NOW, "current_now", IIO_CURRENT),
	OPLUS_BMS_CHAN(VOLTAGE_NOW, "voltage_now", IIO_VOLTAGE),
	OPLUS_BMS_CHAN(VOLTAGE_MAX, "voltage_max", IIO_VOLTAGE),
	OPLUS_BMS_CHAN(CHARGE_FULL, "charge_full", IIO_ENERGY),
	OPLUS_BMS_CHAN(RESISTANCE_ID, "resistance_id", IIO_RESISTANCE),
	OPLUS_BMS_CHAN(TEMP, "temp", IIO_TEMP),
	OPLUS_BMS_CHAN(CHARGE_COUNTER, "charge_counter", IIO_ENERGY),
	OPLUS_BMS_CHAN(CYCLE_COUNT, "cycle_count", IIO_COUNT),
	OPLUS_BMS_CHAN(CHARGE_FULL_DESIGN, "charge_full_design", IIO_ENERGY),
	OPLUS_BMS_CHAN(TIME_TO_FULL_NOW, "time_to_full_now", IIO_TIMESTAMP),
};

static int bq_read_word(struct oplus_bms_dev *chip, u8 reg, int *val)
{
	struct i2c_client *client = chip->client;
	u8 tx[1] = { reg };
	u8 rx[2];
	struct i2c_msg msgs[2] = {
		{ .addr = client->addr, .flags = 0, .len = 1, .buf = tx },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = 2, .buf = rx },
	};
	int rc;

	rc = i2c_transfer(client->adapter, msgs, 2);
	if (rc == 2) {
		*val = rx[0] | (rx[1] << 8);
		return 0;
	}
	return rc < 0 ? rc : -EIO;
}

static int bq_read_block(struct oplus_bms_dev *chip, u8 reg, u8 *buf, size_t len)
{
	struct i2c_client *client = chip->client;
	struct i2c_msg msgs[2] = {
		{ .addr = client->addr, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int rc;

	rc = i2c_transfer(client->adapter, msgs, 2);
	return (rc == 2) ? 0 : (rc < 0 ? rc : -EIO);
}

static int bq_read_device_type(struct oplus_bms_dev *chip, int *val)
{
	struct i2c_client *client = chip->client;
	u8 tx[3] = {
		BQ_REG_CNTL,
		BQ_CTRL_DEVICE_TYPE & 0xff,
		BQ_CTRL_DEVICE_TYPE >> 8,
	};
	struct i2c_msg msg = { .addr = client->addr, .flags = 0, .len = 3, .buf = tx };
	int rc;

	rc = i2c_transfer(client->adapter, &msg, 1);
	if (rc != 1)
		return rc < 0 ? rc : -EIO;
	usleep_range(1000, 2000);
	return bq_read_word(chip, BQ_REG_CNTL, val);
}

static bool bq_read_2cell_mv_locked(struct oplus_bms_dev *chip, int vpack_mv,
				    int *c1_out, int *c2_out)
{
	struct i2c_client *client = chip->client;
	u8 tx[3] = {
		BQ28Z610_MAC_CELL_EN_ADDR,
		BQ28Z610_MAC_CELL_CMD_DA1 & 0xff,
		BQ28Z610_MAC_CELL_CMD_DA1 >> 8,
	};
	struct i2c_msg wmsg = { .addr = client->addr, .flags = 0, .len = 3, .buf = tx };
	u8 rx6[6] = { 0 };
	u8 rx4[4] = { 0 };
	int c1 = 0, c2 = 0, rc;

	if (chip->device_type != BQ_DEVICE_TYPE_BQ28Z610 &&
	    chip->device_type != BQ_DEVICE_TYPE_ZY0603)
		return false;

	rc = i2c_transfer(client->adapter, &wmsg, 1);
	if (rc != 1)
		return false;

	usleep_range(1000, 1500);

	if (chip->device_type == BQ_DEVICE_TYPE_ZY0603) {
		rc = bq_read_block(chip, BQ28Z610_MAC_CELL_EN_ADDR, rx6, sizeof(rx6));
		if (rc || rx6[0] != 0x71 || rx6[1] != 0x00)
			return false;
		c1 = rx6[2] | (rx6[3] << 8);
		c2 = rx6[4] | (rx6[5] << 8);
	} else {
		rc = bq_read_block(chip, BQ28Z610_MAC_CELL_EN_ADDR, rx6, sizeof(rx6));
		if (!rc && rx6[0] == 0x71 && rx6[1] == 0x00) {
			c1 = rx6[2] | (rx6[3] << 8);
			c2 = rx6[4] | (rx6[5] << 8);
		} else {
			rc = bq_read_block(chip, BQ28Z610_MAC_CELL_DATA_ADDR, rx4, sizeof(rx4));
			if (rc)
				return false;
			c1 = rx4[0] | (rx4[1] << 8);
			c2 = rx4[2] | (rx4[3] << 8);
		}
	}

	if (c1 < 2500 || c1 > 4750 || c2 < 2500 || c2 > 4750)
		return false;
	if (vpack_mv > 0 && abs((c1 + c2) - vpack_mv) > 300)
		return false;

	*c1_out = c1;
	*c2_out = c2;
	return true;
}

static bool bq_read_zy0603_soh_locked(struct oplus_bms_dev *chip, int *soh_out)
{
	struct i2c_client *client = chip->client;
	u8 tx[3] = {
		BQ28Z610_MAC_CELL_EN_ADDR,
		BQ28Z610_MAC_CELL_CMD_QMAX & 0xff,
		BQ28Z610_MAC_CELL_CMD_QMAX >> 8,
	};
	struct i2c_msg wmsg = { .addr = client->addr, .flags = 0, .len = 3, .buf = tx };
	u8 rx6[6] = { 0 };
	u8 rx4[4] = { 0 };
	int qmax1 = 0, qmax2 = 0, total_qmax, soh, rc;

	if (chip->design_cap_mah <= 0)
		return false;

	rc = i2c_transfer(client->adapter, &wmsg, 1);
	if (rc != 1)
		return false;

	usleep_range(1000, 1500);

	rc = bq_read_block(chip, BQ28Z610_MAC_CELL_EN_ADDR, rx6, sizeof(rx6));
	if (!rc && rx6[0] == (BQ28Z610_MAC_CELL_CMD_QMAX & 0xff) &&
	    rx6[1] == (BQ28Z610_MAC_CELL_CMD_QMAX >> 8)) {
		qmax1 = rx6[2] | (rx6[3] << 8);
		qmax2 = rx6[4] | (rx6[5] << 8);
	} else {
		rc = bq_read_block(chip, BQ28Z610_MAC_CELL_DATA_ADDR, rx4, sizeof(rx4));
		if (rc)
			return false;
		qmax1 = rx4[0] | (rx4[1] << 8);
		qmax2 = rx4[2] | (rx4[3] << 8);
	}

	if (qmax1 < 500 || qmax1 > 8000 || qmax2 < 500 || qmax2 > 8000)
		return false;

	total_qmax = qmax1 + qmax2;
	soh = (total_qmax * 100) / chip->design_cap_mah;
	*soh_out = clamp(soh, 1, 100);
	return true;
}

static bool bq_read_soh_locked(struct oplus_bms_dev *chip, int *soh_out)
{
	int val = 0, rc;

	/*
	 * Stock 4.19 zy602_soh_hardware_defect_avoidance_scheme():
	 * ZY0603 (0xA5FF) SOH register 0x2E has a hardware defect; compute SOH
	 * from AltMAC Qmax (0x0075) against DT qcom,batt_capacity_mah first.
	 */
	if (chip->device_type == BQ_DEVICE_TYPE_ZY0603 &&
	    bq_read_zy0603_soh_locked(chip, soh_out))
		return true;

	rc = bq_read_word(chip, BQ_REG_SOH, &val);
	if (rc)
		return false;

	if (val < 0 || val > 120)
		return false;

	*soh_out = min(val, 100);
	return true;
}

static void oplus_bms_parse_batt_dt(struct oplus_bms_dev *chip)
{
	struct device_node *smb_np;
	u32 val;

	chip->design_cap_mah = OPLUS_DEFAULT_DESIGN_CAP_MAH;
	chip->vbatt_num = of_property_read_bool(chip->dev->of_node, "qcom,batt_bq28z610") ?
			  OPLUS_DEFAULT_VBATT_NUM : 1;
	chip->smart_chg_soh_support = false;

	smb_np = of_find_compatible_node(NULL, NULL, "qcom,qpnp-smb5");
	if (smb_np) {
		if (!of_property_read_u32(smb_np, "qcom,batt_capacity_mah", &val) &&
		    val >= 500 && val <= 20000)
			chip->design_cap_mah = (int)val;
		if (!of_property_read_u32(smb_np, "qcom,vbatt_num", &val) &&
		    val >= 1 && val <= 2)
			chip->vbatt_num = (int)val;
		chip->smart_chg_soh_support =
			of_property_read_bool(smb_np, "qcom,smart_chg_soh_support");
		of_node_put(smb_np);
	}
}

static bool bq_valid_soc(int soc)
{
	return soc >= 0 && soc <= 100;
}

static bool bq_valid_temp(int temp)
{
	return temp > -500 && temp < 1000;
}

static bool bq_valid_voltage(int uv)
{
	return uv >= 2500000 && uv <= 9500000;
}

static int oplus_bms_refresh_locked(struct oplus_bms_dev *chip)
{
	int val, rc, errors = 0;
	int vpack_mv = 0, c1 = 0, c2 = 0, soh = -1;
	int cells = chip->vbatt_num > 0 ? chip->vbatt_num : 1;
	bool cells_ok;

	rc = bq_read_word(chip, BQ_REG_SOC, &val);
	if (!rc && bq_valid_soc(val)) {
		chip->soc = val;
		chip->real_soc = val;
	} else {
		errors++;
	}

	rc = bq_read_word(chip, BQ_REG_VOLT, &val);
	if (!rc && bq_valid_voltage(val * 1000)) {
		chip->voltage_uv = val * 1000;
		vpack_mv = val;
	} else {
		errors++;
	}

	rc = bq_read_word(chip, BQ_REG_AI, &val);
	if (!rc) {
		s16 ma = (s16)val;
		/* Donor OPLUS convention: expose discharge-positive microamps. */
		chip->current_ua = -(int)ma * 1000;
	} else {
		errors++;
	}

	rc = bq_read_word(chip, BQ_REG_TEMP, &val);
	if (!rc && bq_valid_temp(val + TENTH_K_TO_TENTH_C))
		chip->temp_decic = val + TENTH_K_TO_TENTH_C;
	else
		errors++;

	rc = bq_read_word(chip, BQ_REG_RM, &val);
	if (!rc)
		chip->rm_uah = val * cells * 1000;
	else
		errors++;

	rc = bq_read_word(chip, BQ_REG_FCC, &val);
	if (!rc)
		chip->fcc_uah = val * cells * 1000;
	else
		errors++;

	rc = bq_read_word(chip, BQ_REG_CC, &val);
	if (!rc)
		chip->cycles = val;

	if (bq_read_soh_locked(chip, &soh))
		chip->soh = soh;

	rc = bq_read_word(chip, BQ_REG_TTF, &val);
	if (!rc)
		chip->ttf_s = val * 60;

	rc = bq_read_word(chip, BQ_REG_TTE, &val);
	if (!rc)
		chip->tte_s = val * 60;

	rc = bq_read_word(chip, BQ_REG_FLAGS, &val);
	if (!rc)
		chip->flags = val;

	if (vpack_mv <= 0 && bq_valid_voltage(chip->voltage_uv))
		vpack_mv = chip->voltage_uv / 1000;

	cells_ok = bq_read_2cell_mv_locked(chip, vpack_mv, &c1, &c2);

	if (!errors) {
		chip->snap.valid = true;
		chip->snap.cells_valid = cells_ok;
		chip->snap.timestamp_ns = ktime_get_boottime_ns();
		chip->snap.soc = chip->soc;
		chip->snap.vpack_mv = chip->voltage_uv / 1000;
		if (cells_ok) {
			chip->snap.cell1_mv = c1;
			chip->snap.cell2_mv = c2;
			chip->snap.vcell_max_mv = max(c1, c2);
			chip->snap.vcell_min_mv = min(c1, c2);
			chip->snap.cell_diff_mv = abs(c1 - c2);
		} else {
			int half = chip->snap.vpack_mv / 2;

			chip->snap.cell1_mv = half;
			chip->snap.cell2_mv = half;
			chip->snap.vcell_max_mv = half;
			chip->snap.vcell_min_mv = half;
			chip->snap.cell_diff_mv = 0;
		}
		chip->snap.ibatt_ma = -(chip->current_ua / 1000);
		chip->snap.temp_deci = chip->temp_decic;
		chip->snap.fcc_uah = chip->fcc_uah;
		chip->snap.rm_uah = chip->rm_uah;
		chip->snap.cycle_count = chip->cycles;
		chip->snap.flags = chip->flags;
		chip->snap.device_type = chip->device_type;
		chip->snap.soh = chip->soh;
		chip->snap.design_cap_mah = chip->design_cap_mah;
		chip->snap.vbatt_num = chip->vbatt_num;
		chip->snap.smart_chg_soh_support = chip->smart_chg_soh_support;

		chip->has_cache = true;
		chip->last_refresh_jiffies = jiffies;
	}

	return errors ? -EIO : 0;
}

static int oplus_bms_maybe_refresh_locked(struct oplus_bms_dev *chip)
{
	bool allow = atomic_read(&g_bms_allow_reading) != 0;
	bool stale = !chip->has_cache ||
		     time_after(jiffies, chip->last_refresh_jiffies +
				msecs_to_jiffies(OPLUS_BMS_CACHE_TTL_MS));
	int rc;

	if (allow && stale) {
		rc = oplus_bms_refresh_locked(chip);
		if (rc && !chip->has_cache)
			return rc;
		return 0;
	}

	return chip->has_cache ? 0 : -EAGAIN;
}

static int oplus_bms_read_channel(struct oplus_bms_dev *chip, int chan, int *val)
{
	int rc = 0;

	mutex_lock(&chip->lock);
	if (chan != OPLUS_BMS_DEBUG_BATTERY) {
		rc = oplus_bms_maybe_refresh_locked(chip);
		if (rc) {
			mutex_unlock(&chip->lock);
			return rc;
		}
	}

	switch (chan) {
	case OPLUS_BMS_DEBUG_BATTERY:
		*val = 0;
		break;
	case OPLUS_BMS_CAPACITY:
		if (!bq_valid_soc(chip->soc)) { rc = -ENODATA; break; }
		*val = chip->soc;
		break;
	case OPLUS_BMS_REAL_CAPACITY:
		if (!bq_valid_soc(chip->real_soc)) { rc = -ENODATA; break; }
		*val = chip->real_soc;
		break;
	case OPLUS_BMS_CC_SOC:
		rc = -ENODATA;
		break;
	case OPLUS_BMS_CURRENT_NOW:
		*val = chip->current_ua;
		break;
	case OPLUS_BMS_VOLTAGE_NOW:
		if (!bq_valid_voltage(chip->voltage_uv)) { rc = -ENODATA; break; }
		/* Stock 4.19 bq27541_get_battery_mvolts() exposes single-cell max voltage */
		*val = chip->snap.vcell_max_mv > 0 ?
		       chip->snap.vcell_max_mv * 1000 :
		       (chip->voltage_uv / 2);
		break;
	case OPLUS_BMS_VOLTAGE_MAX:
		rc = -ENODATA;
		break;
	case OPLUS_BMS_CHARGE_FULL:
		if (chip->fcc_uah <= 0) { rc = -ENODATA; break; }
		*val = chip->fcc_uah;
		break;
	case OPLUS_BMS_RESISTANCE_ID:
		rc = -ENODATA;
		break;
	case OPLUS_BMS_TEMP:
		if (!bq_valid_temp(chip->temp_decic)) { rc = -ENODATA; break; }
		*val = chip->temp_decic;
		break;
	case OPLUS_BMS_CHARGE_COUNTER:
		if (chip->rm_uah < 0) { rc = -ENODATA; break; }
		*val = chip->rm_uah;
		break;
	case OPLUS_BMS_CYCLE_COUNT:
		if (chip->cycles < 0) { rc = -ENODATA; break; }
		*val = chip->cycles;
		break;
	case OPLUS_BMS_CHARGE_FULL_DESIGN:
		if (chip->design_cap_mah <= 0) { rc = -ENODATA; break; }
		*val = chip->design_cap_mah * 1000;
		break;
	case OPLUS_BMS_TIME_TO_FULL_NOW:
		if (chip->ttf_s < 0) { rc = -ENODATA; break; }
		*val = chip->ttf_s;
		break;
	default:
		rc = -EINVAL;
		break;
	}
	mutex_unlock(&chip->lock);
	return rc;
}

static int oplus_bms_iio_read_raw(struct iio_dev *indio_dev,
				  struct iio_chan_spec const *chan,
				  int *val1, int *val2, long mask)
{
	struct oplus_bms_dev *chip = iio_device_get_drvdata(indio_dev);
	int rc;

	if (!chip || mask != IIO_CHAN_INFO_PROCESSED)
		return -EINVAL;
	rc = oplus_bms_read_channel(chip, chan->channel, val1);
	return rc < 0 ? rc : IIO_VAL_INT;
}

static const struct iio_info oplus_bms_iio_info = {
	.read_raw = oplus_bms_iio_read_raw,
};

static int oplus_bms_psy_get_property(struct power_supply *psy,
				      enum power_supply_property psp,
				      union power_supply_propval *pval)
{
	struct oplus_bms_dev *chip = power_supply_get_drvdata(psy);
	int chan, rc;

	switch (psp) {
	case POWER_SUPPLY_PROP_TYPE:
		pval->intval = POWER_SUPPLY_TYPE_MAINS;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		chan = OPLUS_BMS_CAPACITY;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		chan = OPLUS_BMS_VOLTAGE_NOW;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		chan = OPLUS_BMS_CURRENT_NOW;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		chan = OPLUS_BMS_TEMP;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		chan = OPLUS_BMS_CHARGE_COUNTER;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		chan = OPLUS_BMS_CHARGE_FULL;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		chan = OPLUS_BMS_CHARGE_FULL_DESIGN;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		chan = OPLUS_BMS_CYCLE_COUNT;
		break;
	case POWER_SUPPLY_PROP_TIME_TO_FULL_NOW:
		chan = OPLUS_BMS_TIME_TO_FULL_NOW;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		mutex_lock(&chip->lock);
		rc = oplus_bms_maybe_refresh_locked(chip);
		pval->intval = chip->has_cache ? 1 : 0;
		mutex_unlock(&chip->lock);
		return rc ? rc : 0;
	default:
		return -EINVAL;
	}

	rc = oplus_bms_read_channel(chip, chan, &pval->intval);
	return rc < 0 ? -ENODATA : 0;
}

static enum power_supply_property oplus_bms_psy_props[] = {
	POWER_SUPPLY_PROP_TYPE,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
	POWER_SUPPLY_PROP_PRESENT,
};

static const struct power_supply_desc oplus_bms_psy_desc = {
	.name = "bms",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = oplus_bms_psy_props,
	.num_properties = ARRAY_SIZE(oplus_bms_psy_props),
	.get_property = oplus_bms_psy_get_property,
};

void oplus_bms_set_allow_reading(bool allow)
{
	struct oplus_bms_dev *chip;

	atomic_set(&g_bms_allow_reading, allow ? 1 : 0);
	smp_mb();

	if (!allow) {
		chip = READ_ONCE(g_oplus_bms);
		if (chip) {
			/* Wait for any in-flight gauge I2C transaction to finish */
			mutex_lock(&chip->lock);
			mutex_unlock(&chip->lock);
		}
	}
}
EXPORT_SYMBOL_GPL(oplus_bms_set_allow_reading);

bool oplus_bms_get_allow_reading(void)
{
	return atomic_read(&g_bms_allow_reading) != 0;
}
EXPORT_SYMBOL_GPL(oplus_bms_get_allow_reading);

int oplus_bms_sync_refresh(struct oplus_bms_snapshot *out)
{
	struct oplus_bms_dev *chip = READ_ONCE(g_oplus_bms);
	int rc;

	if (!chip)
		return -ENODEV;

	mutex_lock(&chip->lock);
	rc = oplus_bms_refresh_locked(chip);
	if (!rc && out)
		*out = chip->snap;
	mutex_unlock(&chip->lock);
	return rc;
}
EXPORT_SYMBOL_GPL(oplus_bms_sync_refresh);

int oplus_bms_get_cached_snapshot(struct oplus_bms_snapshot *out)
{
	struct oplus_bms_dev *chip = READ_ONCE(g_oplus_bms);

	if (!chip || !out)
		return -ENODEV;

	mutex_lock(&chip->lock);
	if (!chip->has_cache) {
		mutex_unlock(&chip->lock);
		return -ENODATA;
	}
	*out = chip->snap;
	mutex_unlock(&chip->lock);
	return 0;
}
EXPORT_SYMBOL_GPL(oplus_bms_get_cached_snapshot);

static atomic_t g_bms_sv_active = ATOMIC_INIT(0);
static atomic_t g_bms_chg_vbus_mv = ATOMIC_INIT(0);
static atomic_t g_bms_chg_inhibit = ATOMIC_INIT(0);
static atomic_t g_bms_usb_real_type = ATOMIC_INIT(0);
static atomic_t g_bms_usb_pd_active = ATOMIC_INIT(0);
static atomic_t g_bms_usb_pd_sdp = ATOMIC_INIT(0);

void oplus_bms_set_fastchg_state(bool sv_active, int chg_vbus_mv)
{
	atomic_set(&g_bms_sv_active, sv_active ? 1 : 0);
	atomic_set(&g_bms_chg_vbus_mv, chg_vbus_mv);
}
EXPORT_SYMBOL_GPL(oplus_bms_set_fastchg_state);

void oplus_bms_get_fastchg_state(bool *sv_active, int *chg_vbus_mv)
{
	if (sv_active)
		*sv_active = atomic_read(&g_bms_sv_active) != 0;
	if (chg_vbus_mv)
		*chg_vbus_mv = atomic_read(&g_bms_chg_vbus_mv);
}
EXPORT_SYMBOL_GPL(oplus_bms_get_fastchg_state);

void oplus_bms_set_chg_inhibit(bool inhibited)
{
	atomic_set(&g_bms_chg_inhibit, inhibited ? 1 : 0);
}
EXPORT_SYMBOL_GPL(oplus_bms_set_chg_inhibit);

bool oplus_bms_get_chg_inhibit(void)
{
	return atomic_read(&g_bms_chg_inhibit) != 0;
}
EXPORT_SYMBOL_GPL(oplus_bms_get_chg_inhibit);

void oplus_bms_set_usb_source(int real_type, int pd_active, bool pd_sdp)
{
	atomic_set(&g_bms_usb_real_type, real_type);
	atomic_set(&g_bms_usb_pd_active, pd_active);
	atomic_set(&g_bms_usb_pd_sdp, pd_sdp ? 1 : 0);
}
EXPORT_SYMBOL_GPL(oplus_bms_set_usb_source);

void oplus_bms_get_usb_source(int *real_type, int *pd_active, bool *pd_sdp)
{
	if (real_type)
		*real_type = atomic_read(&g_bms_usb_real_type);
	if (pd_active)
		*pd_active = atomic_read(&g_bms_usb_pd_active);
	if (pd_sdp)
		*pd_sdp = atomic_read(&g_bms_usb_pd_sdp) != 0;
}
EXPORT_SYMBOL_GPL(oplus_bms_get_usb_source);

static int oplus_bms_probe(struct i2c_client *client, const struct i2c_device_id *id)
{
	struct oplus_bms_dev *chip;
	struct power_supply_config cfg = {};
	int rc, val;

	dev_info(&client->dev, "oplus_bq28z610_bms probe start\n");

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C)) {
		dev_err(&client->dev, "adapter lacks I2C functionality\n");
		return -EOPNOTSUPP;
	}

	chip = devm_kzalloc(&client->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->client = client;
	chip->dev = &client->dev;
	chip->soc = chip->real_soc = chip->cycles = chip->soh = -1;
	chip->ttf_s = chip->tte_s = -1;
	oplus_bms_parse_batt_dt(chip);
	mutex_init(&chip->lock);
	i2c_set_clientdata(client, chip);

	rc = oplus_bms_enable_qupv3_2_se2_clocks(&client->dev);
	if (rc)
		return dev_err_probe(&client->dev, rc, "QUPv3 SE2 clock enable failed\n");

	rc = bq_read_device_type(chip, &val);
	if (rc) {
		dev_err(&client->dev, "gauge identity read failed rc=%d\n", rc);
		return rc;
	}
	chip->device_type = val;
	if (val != BQ_DEVICE_TYPE_BQ28Z610 && val != BQ_DEVICE_TYPE_BQ27541 &&
	    val != BQ_DEVICE_TYPE_ZY0603) {
		dev_err(&client->dev, "unsupported gauge device type 0x%04x\n", val);
		return -ENODEV;
	}
	chip->identity_valid = true;
	dev_info(&client->dev, "external gauge online, device_type=0x%04x\n", val);

	chip->indio = devm_iio_device_alloc(&client->dev, 0);
	if (!chip->indio)
		return -ENOMEM;
	chip->indio->name = "oplus-bq28z610-bms";
	chip->indio->channels = oplus_bms_channels;
	chip->indio->num_channels = ARRAY_SIZE(oplus_bms_channels);
	chip->indio->info = &oplus_bms_iio_info;
	chip->indio->dev.parent = &client->dev;
	chip->indio->dev.of_node = client->dev.of_node;
	iio_device_set_drvdata(chip->indio, chip);

	rc = devm_iio_device_register(&client->dev, chip->indio);
	if (rc) {
		dev_err(&client->dev, "IIO registration failed rc=%d\n", rc);
		return rc;
	}

	cfg.drv_data = chip;
	cfg.of_node = client->dev.of_node;
	chip->bms_psy = devm_power_supply_register(&client->dev, &oplus_bms_psy_desc, &cfg);
	if (IS_ERR(chip->bms_psy)) {
		rc = PTR_ERR(chip->bms_psy);
		dev_err(&client->dev, "bms power_supply registration failed rc=%d\n", rc);
		return rc;
	}

	mutex_lock(&chip->lock);
	rc = oplus_bms_refresh_locked(chip);
	mutex_unlock(&chip->lock);
	if (rc)
		dev_warn(&client->dev, "initial snapshot warm-up failed rc=%d\n", rc);
	else
		dev_info(&client->dev,
			 "initial snapshot soc=%d%% soh=%d%% fcc=%duAh design=%dmAh vbatt_num=%d vpack=%dmV cells_valid=%d c1=%dmV c2=%dmV\n",
			 chip->snap.soc, chip->snap.soh, chip->snap.fcc_uah,
			 chip->snap.design_cap_mah, chip->snap.vbatt_num,
			 chip->snap.vpack_mv, chip->snap.cells_valid ? 1 : 0,
			 chip->snap.cell1_mv, chip->snap.cell2_mv);

	WRITE_ONCE(g_oplus_bms, chip);

	power_supply_changed(chip->bms_psy);
	dev_info(&client->dev, "bms bridge registered (allow_reading cache + 2S cell telemetry)\n");
	return 0;
}

static int oplus_bms_remove(struct i2c_client *client)
{
	struct oplus_bms_dev *chip = i2c_get_clientdata(client);

	if (READ_ONCE(g_oplus_bms) == chip)
		WRITE_ONCE(g_oplus_bms, NULL);
	return 0;
}

static const struct of_device_id oplus_bms_of_match[] = {
	{ .compatible = "oplus,bq27541-battery" },
	{ }
};
MODULE_DEVICE_TABLE(of, oplus_bms_of_match);

static const struct i2c_device_id oplus_bms_id[] = {
	{ "bq27541-battery", 0 },
	{ "oplus-bq28z610-bms", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, oplus_bms_id);

static struct i2c_driver oplus_bms_driver = {
	.driver = {
		.name = "oplus-bq28z610-bms",
		.of_match_table = oplus_bms_of_match,
	},
	.probe = oplus_bms_probe,
	.remove = oplus_bms_remove,
	.id_table = oplus_bms_id,
};

struct oplus_bms_scan_ctx {
	int candidates;
	int unbound;
	int attached;
	int busy;
	int deferred;
	int errors;
};

static struct delayed_work oplus_bms_scan_work;
static int oplus_bms_scan_pass;

static int oplus_bms_scan_one(struct device *dev, void *data)
{
	struct oplus_bms_scan_ctx *ctx = data;
	struct i2c_client *client;
	const struct i2c_device_id *iid;
	bool ofm;
	int rc;

	if (dev->type != &i2c_client_type)
		return 0;
	client = to_i2c_client(dev);
	ofm = dev->of_node && of_device_is_compatible(dev->of_node, oplus_bms_of_match[0].compatible);
	iid = i2c_match_id(oplus_bms_driver.id_table, client);
	if (!ofm && !iid)
		return 0;

	ctx->candidates++;
	if (dev->driver)
		return 0;

	ctx->unbound++;
	rc = device_attach(dev);
	if (rc == 1)
		ctx->attached++;
	else if (!rc)
		ctx->errors++;
	else if (rc == -EBUSY)
		ctx->busy++;
	else if (rc == -EAGAIN)
		ctx->deferred++;
	else
		ctx->errors++;

	pr_info("oplus_bq28z610_bms: device_attach dev=%s rc=%d\n", dev_name(dev), rc);
	return 0;
}

static void oplus_bms_scan_workfn(struct work_struct *work)
{
	struct oplus_bms_scan_ctx ctx = { };

	oplus_bms_scan_pass++;
	bus_for_each_dev(&i2c_bus_type, NULL, &ctx, oplus_bms_scan_one);
	pr_info("oplus_bq28z610_bms: scan pass=%d candidates=%d unbound=%d attached=%d busy=%d deferred=%d errors=%d\n",
		oplus_bms_scan_pass, ctx.candidates, ctx.unbound, ctx.attached,
		ctx.busy, ctx.deferred, ctx.errors);
	if (oplus_bms_scan_pass < 8 && (!ctx.candidates || ctx.unbound || ctx.busy || ctx.deferred))
		schedule_delayed_work(&oplus_bms_scan_work, msecs_to_jiffies(2000));
}

static int __init oplus_bms_driver_init(void)
{
	struct oplus_bms_scan_ctx ctx = { };
	int rc;

	INIT_DELAYED_WORK(&oplus_bms_scan_work, oplus_bms_scan_workfn);
	rc = i2c_add_driver(&oplus_bms_driver);
	if (rc)
		return rc;

	oplus_bms_scan_pass = 1;
	bus_for_each_dev(&i2c_bus_type, NULL, &ctx, oplus_bms_scan_one);
	if (!ctx.candidates || ctx.unbound || ctx.busy || ctx.deferred)
		schedule_delayed_work(&oplus_bms_scan_work, msecs_to_jiffies(2000));
	return 0;
}
module_init(oplus_bms_driver_init);

static void __exit oplus_bms_driver_exit(void)
{
	cancel_delayed_work_sync(&oplus_bms_scan_work);
	i2c_del_driver(&oplus_bms_driver);
}
module_exit(oplus_bms_driver_exit);

MODULE_DESCRIPTION("Read-only BQ28Z610 telemetry bridge for SM8250 SMB5/VOOC");
MODULE_AUTHOR("OPPO SM8250 5.15 Bring-up");
MODULE_LICENSE("GPL v2");
