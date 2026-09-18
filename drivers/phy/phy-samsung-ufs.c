// SPDX-License-Identifier: GPL-2.0+
/*
 * Samsung SoC series UFS PHY driver, common part.
 *
 * Copyright (c) 2026 Artur Szafraniec <ganggg111@gmail.com>
 *
 * Based on the Linux driver drivers/phy/samsung/phy-samsung-ufs.c; see
 * phy-samsung-ufs.h for the two places where a boot loader has to differ.
 */

#include <clk.h>
#include <dm.h>
#include <generic-phy.h>
#include <regmap.h>
#include <samsung-ufs-phy.h>
#include <syscon.h>
#include <asm/io.h>
#include <dm/device_compat.h>
#include <linux/delay.h>
#include <linux/err.h>

#include "phy-samsung-ufs.h"

static void samsung_ufs_phy_ctrl_isol(struct samsung_ufs_phy *phy, bool isol)
{
	regmap_update_bits(phy->reg_pmu, phy->isol.offset, phy->isol.mask,
			   isol ? 0 : phy->isol.en);
}

static u32 samsung_ufs_phy_trsv_off(struct samsung_ufs_phy *phy, u8 lane,
				    u32 off)
{
	return PHY_APB_ADDR(off + lane * phy->drvdata->lane_stride);
}

u32 samsung_ufs_phy_trsv_read(struct samsung_ufs_phy *phy, u8 lane, u32 off)
{
	return readl(phy->reg_pma + samsung_ufs_phy_trsv_off(phy, lane, off));
}

void samsung_ufs_phy_trsv_write(struct samsung_ufs_phy *phy, u8 lane, u32 off,
				u32 val)
{
	writel(val, phy->reg_pma + samsung_ufs_phy_trsv_off(phy, lane, off));
}

/*
 * A line of a calibration table that names no gear applies to every gear, and
 * so does every line of the two steps that run before a gear has been picked,
 * where @gear is zero.
 */
static bool samsung_ufs_phy_cfg_applies(const struct samsung_ufs_phy_cfg *cfg,
					unsigned int gear)
{
	if (cfg->gear == PHY_GEAR_ANY || !gear)
		return true;

	return !!(cfg->gear & PHY_GEAR(gear));
}

static int samsung_ufs_phy_cfg_one(struct samsung_ufs_phy *phy,
				   const struct samsung_ufs_phy_cfg *cfg,
				   u8 lane)
{
	switch (cfg->id) {
	case PHY_CFG_COMN:
		/* One register for both lanes, so write it once. */
		if (lane == 0)
			writel(cfg->val, phy->reg_pma + cfg->off_0);
		return 0;
	case PHY_CFG_TRSV:
		writel(cfg->val,
		       phy->reg_pma + (lane == 0 ? cfg->off_0 : cfg->off_1));
		return 0;
	case PHY_CFG_DELAY:
		if (lane == 0)
			udelay(cfg->val);
		return 0;
	case PHY_CFG_WAIT_CAL:
		if (!phy->drvdata->wait_for_cal)
			return 0;
		return phy->drvdata->wait_for_cal(phy, lane, cfg->off_0,
						  cfg->val);
	case PHY_CFG_WAIT_CDR:
		if (!phy->drvdata->wait_for_cdr)
			return 0;
		return phy->drvdata->wait_for_cdr(phy, lane, cfg->off_0,
						  cfg->val);
	default:
		dev_err(phy->dev, "unknown calibration entry %u\n", cfg->id);
		return -EINVAL;
	}
}

static int samsung_ufs_phy_calibrate(struct samsung_ufs_phy *phy,
				     const struct samsung_ufs_phy_params *param)
{
	const struct samsung_ufs_phy_cfg *cfg;
	u8 lane;
	int err;

	if (param->step >= UFS_PHY_STEP_COUNT) {
		dev_err(phy->dev, "no such calibration step %d\n", param->step);
		return -EINVAL;
	}

	/*
	 * Both of the checks below would otherwise turn a caller's mistake
	 * into a calibration that quietly does nothing, or writes the wrong
	 * half of a table, and says so nowhere.
	 */
	if (!phy->lane_cnt) {
		dev_err(phy->dev, "no lane count, was the phy initialised?\n");
		return -EINVAL;
	}

	if ((param->step == UFS_PHY_PRE_PWR_HS ||
	     param->step == UFS_PHY_POST_PWR_HS) &&
	    (param->gear < 1 || param->gear > 4)) {
		dev_err(phy->dev, "gear %u asked for, tables cover 1 to 4\n",
			param->gear);
		return -EINVAL;
	}

	cfg = phy->drvdata->cfg[param->step];
	if (!cfg)
		return 0;

	/*
	 * Entry by entry rather than lane by lane, because a table is a
	 * sequence the hardware is meant to see in order, and a wait in the
	 * middle of it waits for what the lines above it started.
	 */
	for (; cfg->id != PHY_CFG_END; cfg++) {
		if (!samsung_ufs_phy_cfg_applies(cfg, param->gear))
			continue;

		for (lane = 0; lane < phy->lane_cnt; lane++) {
			err = samsung_ufs_phy_cfg_one(phy, cfg, lane);
			if (err)
				return err;
		}
	}

	return 0;
}

static int samsung_ufs_phy_configure(struct phy *gen_phy, void *params)
{
	struct samsung_ufs_phy *phy = dev_get_priv(gen_phy->dev);
	struct samsung_ufs_phy_params *param = params;

	if (!param)
		return -EINVAL;

	if (param->lane_cnt > PHY_MAX_LANES) {
		dev_err(phy->dev, "%u lanes asked for, %u addressable\n",
			param->lane_cnt, PHY_MAX_LANES);
		return -EINVAL;
	}

	if (param->lane_cnt)
		phy->lane_cnt = param->lane_cnt;

	return samsung_ufs_phy_calibrate(phy, param);
}

static int samsung_ufs_phy_init(struct phy *gen_phy)
{
	struct samsung_ufs_phy *phy = dev_get_priv(gen_phy->dev);

	phy->lane_cnt = PHY_DEF_LANE_CNT;

	return 0;
}

static int samsung_ufs_phy_power_on(struct phy *gen_phy)
{
	struct samsung_ufs_phy *phy = dev_get_priv(gen_phy->dev);
	int err;

	samsung_ufs_phy_ctrl_isol(phy, false);

	err = clk_enable_bulk(&phy->clks);
	if (err) {
		dev_err(phy->dev, "failed to enable the phy clocks: %d\n", err);
		samsung_ufs_phy_ctrl_isol(phy, true);
		return err;
	}

	return 0;
}

static int samsung_ufs_phy_power_off(struct phy *gen_phy)
{
	struct samsung_ufs_phy *phy = dev_get_priv(gen_phy->dev);

	clk_disable_bulk(&phy->clks);
	samsung_ufs_phy_ctrl_isol(phy, true);

	return 0;
}

static int samsung_ufs_phy_set_mode(struct phy *gen_phy, enum phy_mode mode,
				    int submode)
{
	struct samsung_ufs_phy *phy = dev_get_priv(gen_phy->dev);

	if (mode != PHY_MODE_UFS_HS_A && mode != PHY_MODE_UFS_HS_B) {
		dev_err(phy->dev, "not a UFS high speed mode: %d\n", mode);
		return -EINVAL;
	}

	phy->mode = mode;

	return 0;
}

static const struct phy_ops samsung_ufs_phy_ops = {
	.init		= samsung_ufs_phy_init,
	.power_on	= samsung_ufs_phy_power_on,
	.power_off	= samsung_ufs_phy_power_off,
	.configure	= samsung_ufs_phy_configure,
	.set_mode	= samsung_ufs_phy_set_mode,
};

static int samsung_ufs_phy_probe(struct udevice *dev)
{
	struct samsung_ufs_phy *phy = dev_get_priv(dev);
	fdt_addr_t base, size;
	u32 isol_offset;
	int err;

	phy->dev = dev;
	phy->drvdata = (const struct samsung_ufs_phy_drvdata *)
			dev_get_driver_data(dev);
	if (!phy->drvdata)
		return -EINVAL;

	base = dev_read_addr_size(dev, &size);
	if (base == FDT_ADDR_T_NONE) {
		dev_err(dev, "no PMA register window\n");
		return -EINVAL;
	}

	/*
	 * The calibration tables address both lanes, and the second lane sits
	 * a fixed distance above the first, so the window has to cover the
	 * higher one too.  The vendor's own device tree gives this node half
	 * of what its tables reach, which only goes unnoticed because an
	 * operating system maps whole pages.
	 */
	if (size < phy->drvdata->pma_span) {
		dev_err(dev, "PMA window is %llu bytes, tables reach %u\n",
			(unsigned long long)size, phy->drvdata->pma_span);
		return -EINVAL;
	}

	phy->reg_pma = map_physmem(base, size, MAP_NOCACHE);
	if (!phy->reg_pma)
		return -ENOMEM;

	phy->reg_pmu = syscon_regmap_lookup_by_phandle(dev,
						       "samsung,pmu-syscon");
	if (IS_ERR(phy->reg_pmu)) {
		dev_err(dev, "no PMU syscon to control isolation with\n");
		return PTR_ERR(phy->reg_pmu);
	}

	phy->isol = phy->drvdata->isol;
	if (!dev_read_u32_index(dev, "samsung,pmu-syscon", 1, &isol_offset))
		phy->isol.offset = isol_offset;

	/*
	 * Clocks are optional here.  On the SoCs whose vendor tree puts every
	 * UFS clock on the host controller node there is nothing to take, and
	 * saying so is not an error.
	 */
	err = clk_get_bulk(dev, &phy->clks);
	if (err == -ENOSYS || err == -ENOENT)
		phy->clks.count = 0;
	else if (err)
		return err;

	return 0;
}

static const struct udevice_id samsung_ufs_phy_ids[] = {
	{
		.compatible = "samsung,exynos9820-ufs-phy",
		.data = (ulong)&exynos9820_ufs_phy,
	},
	{ /* sentinel */ }
};

U_BOOT_DRIVER(samsung_ufs_phy) = {
	.name		= "samsung-ufs-phy",
	.id		= UCLASS_PHY,
	.of_match	= samsung_ufs_phy_ids,
	.ops		= &samsung_ufs_phy_ops,
	.probe		= samsung_ufs_phy_probe,
	.priv_auto	= sizeof(struct samsung_ufs_phy),
};
