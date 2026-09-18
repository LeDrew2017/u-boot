/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Samsung SoC series UFS PHY driver, common part.
 *
 * Copyright (c) 2026 Artur Szafraniec <ganggg111@gmail.com>
 *
 * The shape of this driver follows the Linux one,
 * drivers/phy/samsung/phy-samsung-ufs.c, because the hardware is the same and
 * the split it makes between a common part and a per SoC calibration table is
 * the right one.  Two things are deliberately different, both forced by what a
 * boot loader has:
 *
 *   - Linux carries the calibration point in a state machine inside the PHY
 *     and advances it from a .calibrate operation.  The PHY uclass here has no
 *     such operation, so the point travels the other way, from the host
 *     controller into .configure, which also removes the guesswork about which
 *     point a given call is for.
 *
 *   - A wait for the hardware is an entry of the calibration table here, not a
 *     callback run after the whole table.  The vendor's own tables put those
 *     waits in the middle of a sequence, so running them at the end changes the
 *     order in which the hardware sees things.
 */

#ifndef __PHY_SAMSUNG_UFS_H__
#define __PHY_SAMSUNG_UFS_H__

#include <clk.h>
#include <regmap.h>
#include <samsung-ufs-phy.h>
#include <linux/bitops.h>
#include <linux/types.h>

/*
 * The vendor's calibration tables give byte offsets into the PMA block, while
 * every register in it is a word apart.  Tables here are written with the
 * vendor's own register numbers and this turns them into offsets, which keeps
 * a table line comparable to the vendor line it came from.
 */
#define PHY_APB_ADDR(off)		((off) << 2)

/* Kind of a calibration table entry. */
enum {
	PHY_CFG_END = 0,	/* end of the table, must stay zero */
	PHY_CFG_COMN,		/* write to a register shared by both lanes */
	PHY_CFG_TRSV,		/* write to a per lane register */
	PHY_CFG_DELAY,		/* wait a fixed number of microseconds */
	PHY_CFG_WAIT_CAL,	/* wait for the PHY to report calibration done */
	PHY_CFG_WAIT_CDR,	/* wait for the receiver to lock onto the data */
};

/*
 * Gears a table line applies to.  A line with no gear named applies to every
 * gear; this matters for exactly one register of the high speed tables, whose
 * value differs between gear 1 and the faster gears.
 */
#define PHY_GEAR_ANY			0
#define PHY_GEAR(n)			BIT(n)
#define PHY_GEAR_2_TO_4			(PHY_GEAR(2) | PHY_GEAR(3) | PHY_GEAR(4))

/**
 * struct samsung_ufs_phy_cfg - one line of a calibration table
 *
 * @off_0:	offset of the register for lane 0, or the register polled by a
 *		wait entry; unused by a delay entry
 * @off_1:	offset of the same register for lane 1
 * @val:	value to write, the mask to wait for, or the number of
 *		microseconds to wait, depending on @id
 * @gear:	gears this line applies to, see PHY_GEAR_ANY
 * @id:	kind of the entry, one of the PHY_CFG_* values above
 */
struct samsung_ufs_phy_cfg {
	u32 off_0;
	u32 off_1;
	u32 val;
	u8 gear;
	u8 id;
};

#define PHY_CFG_TABLE_END		{ .id = PHY_CFG_END }

#define PHY_COMN_REG_CFG(o, v) {			\
	.off_0	= PHY_APB_ADDR(o),			\
	.val	= (v),					\
	.gear	= PHY_GEAR_ANY,				\
	.id	= PHY_CFG_COMN,				\
}

#define PHY_TRSV_REG_CFG_GEAR(o, v, g, stride) {	\
	.off_0	= PHY_APB_ADDR(o),			\
	.off_1	= PHY_APB_ADDR((o) + (stride)),		\
	.val	= (v),					\
	.gear	= (g),					\
	.id	= PHY_CFG_TRSV,				\
}

#define PHY_DELAY_CFG(us) {				\
	.val	= (us),					\
	.gear	= PHY_GEAR_ANY,				\
	.id	= PHY_CFG_DELAY,			\
}

#define PHY_WAIT_CAL_CFG(o, m) {			\
	.off_0	= (o),					\
	.val	= (m),					\
	.gear	= PHY_GEAR_ANY,				\
	.id	= PHY_CFG_WAIT_CAL,			\
}

#define PHY_WAIT_CDR_CFG(o, m) {			\
	.off_0	= (o),					\
	.val	= (m),					\
	.gear	= PHY_GEAR_ANY,				\
	.id	= PHY_CFG_WAIT_CDR,			\
}

/**
 * struct samsung_ufs_phy_pmu_isol - how the PMU isolates this PHY
 *
 * @offset:	register offset inside the PMU
 * @mask:	field within that register
 * @en:	value of that field that lets the PHY drive its pads
 */
struct samsung_ufs_phy_pmu_isol {
	u32 offset;
	u32 mask;
	u32 en;
};

struct samsung_ufs_phy;

/**
 * struct samsung_ufs_phy_drvdata - everything that differs between SoCs
 *
 * @cfg:	calibration table per step, a NULL entry means nothing to do
 * @isol:	PMU isolation control, see above
 * @lane_stride: distance between the per lane register banks, in registers
 *		rather than bytes, which is what the table macros take
 * @pma_span:	how far into the PMA block the tables reach, counting both
 *		lanes; the probe refuses a register window shorter than this
 *		rather than writing past its end
 * @wait_for_cal: wait for calibration to finish on one lane
 * @wait_for_cdr: wait for the receiver to lock on one lane
 */
struct samsung_ufs_phy_drvdata {
	const struct samsung_ufs_phy_cfg *cfg[UFS_PHY_STEP_COUNT];
	struct samsung_ufs_phy_pmu_isol isol;
	u32 lane_stride;
	u32 pma_span;
	int (*wait_for_cal)(struct samsung_ufs_phy *phy, u8 lane,
			    u32 off, u32 mask);
	int (*wait_for_cdr)(struct samsung_ufs_phy *phy, u8 lane,
			    u32 off, u32 mask);
};

/**
 * struct samsung_ufs_phy - state of one UFS PHY
 *
 * @dev:	the PHY device
 * @reg_pma:	base of the PMA register block
 * @reg_pmu:	the PMU, reached through its syscon
 * @clks:	clocks named on the PHY node, if any
 * @drvdata:	the per SoC data above
 * @isol:	isolation control, taken from @drvdata and possibly overridden
 *		by a second cell of samsung,pmu-syscon
 * @lane_cnt:	lanes the last .configure asked for
 * @mode:	mode the last .set_mode asked for
 */
struct samsung_ufs_phy {
	struct udevice *dev;
	void __iomem *reg_pma;
	struct regmap *reg_pmu;
	struct clk_bulk clks;
	const struct samsung_ufs_phy_drvdata *drvdata;
	struct samsung_ufs_phy_pmu_isol isol;
	u8 lane_cnt;
	int mode;
};

/*
 * Only two lanes are addressable, because a table line carries one offset per
 * lane.  Every Exynos UFS host so far has at most two.
 */
#define PHY_MAX_LANES			2
#define PHY_DEF_LANE_CNT		1

u32 samsung_ufs_phy_trsv_read(struct samsung_ufs_phy *phy, u8 lane, u32 off);
void samsung_ufs_phy_trsv_write(struct samsung_ufs_phy *phy, u8 lane, u32 off,
				u32 val);

extern const struct samsung_ufs_phy_drvdata exynos9820_ufs_phy;

#endif /* __PHY_SAMSUNG_UFS_H__ */
