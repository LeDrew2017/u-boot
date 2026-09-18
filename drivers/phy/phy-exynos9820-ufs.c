// SPDX-License-Identifier: GPL-2.0+
/*
 * UFS PHY calibration data for the Samsung Exynos9820 SoC.
 *
 * Copyright (c) 2026 Artur Szafraniec <ganggg111@gmail.com>
 *
 * Every value below is the one the vendor's own calibration layer writes,
 * drivers/scsi/ufs/ufs-cal-9820.c of the Samsung kernel for this SoC, and each
 * line names the line it came from.  That file gives byte offsets into the PMA
 * block while the tables here use register numbers, so a vendor offset of
 * 0x6d8 appears as 0x1b6; the gate scripts/check-ufs-phy-cal.py does the
 * conversion the other way and compares the two tables entry by entry.
 *
 * Which of the vendor's tables apply is decided by the board, and the board
 * says so in its device tree: evt-ver = [01] picks the tables for the second
 * revision of the silicon, ufs,pmd-attr-gear = [03] picks the gear 3 variant
 * of the post link table, and brd-for-cal = [01] is BRD_ALL, which drops the
 * lines marked BRD_ZEBU for the emulator.  The tables for a UFS card are
 * absent because this SoC's card port is not wired on this phone.
 *
 * The vendor keeps separate tables for the two high speed series, rate A and
 * rate B.  For this SoC they are identical byte for byte, ufs-cal-9820.c:517
 * against :549 and :542 against :574, so there is one table here and the
 * series only decides what .set_mode records.
 */

#include <dm.h>
#include <generic-phy.h>
#include <asm/io.h>
#include <dm/device_compat.h>
#include <linux/delay.h>

#include "phy-samsung-ufs.h"

/*
 * Offset of the PMU register that isolates this PHY's pads, and the field in
 * it.  Taken from the vendor host driver, drivers/scsi/ufs/ufs-exynos.h:390
 * "#define EXYNOS_PMU_UFS_PHY_OFFSET 0x0724", written by ufs-exynos.c:270
 * "exynos_pmu_update(EXYNOS_PMU_UFS_PHY_OFFSET, 0x1 << 0, (en ? 1 : 0) << 0)".
 */
#define EXYNOS9820_PHY_CTRL			0x724
#define EXYNOS9820_PHY_CTRL_MASK		0x1
#define EXYNOS9820_PHY_CTRL_EN			BIT(0)

/*
 * Distance between the two per lane register banks.  The vendor writes it as
 * a byte figure, ufs-cal-9820.c:66 "PHY_PMA_TRSV_ADDR(reg, lane) ((reg) +
 * (0x400 * (lane)))"; here it counts registers, so it is that over four.
 *
 * Note that ufs-exynos.h:388 defines the same macro name with 0x140, which is
 * a leftover: nothing in that tree calls it, every call goes to the 9820 copy
 * above.  Taking the leftover would put every lane 1 write in the wrong place.
 */
#define EXYNOS9820_LANE_STRIDE			(0x400 / 4)

/*
 * How far the tables reach.  The highest register any of them touches is 0x1ee
 * on lane 1, which is byte 0x7b8 + 0x400, so the PMA window has to be at least
 * this long.
 */
#define EXYNOS9820_PMA_SPAN			0xc00

#define PHY_TRSV_CFG(o, v)					\
	PHY_TRSV_REG_CFG_GEAR(o, v, PHY_GEAR_ANY, EXYNOS9820_LANE_STRIDE)

#define PHY_TRSV_CFG_GEAR(o, v, g)				\
	PHY_TRSV_REG_CFG_GEAR(o, v, g, EXYNOS9820_LANE_STRIDE)

/*
 * Before the link is started.  Vendor table init_cfg_evt1, ufs-cal-9820.c:226.
 * The lines of that table that go through the link itself, the PCS and UniPro
 * attributes, are not here: they are written over DME by the host controller
 * driver and never reach the PMA block.
 */
static const struct samsung_ufs_phy_cfg exynos9820_pre_link_cfg[] = {
	PHY_COMN_REG_CFG(0x3f, 0x10),		/* :256  0x0fc */

	PHY_TRSV_CFG(0x1b6, 0x40),		/* :258  0x6d8 */

	PHY_TRSV_CFG(0x1c2, 0x25),		/* :260  0x708 */
	PHY_TRSV_CFG(0x10c, 0x04),		/* :261  0x430 */
	PHY_TRSV_CFG(0x18a, 0x13),		/* :262  0x628 */
	PHY_TRSV_CFG(0x19f, 0x19),		/* :263  0x67c */
	PHY_TRSV_CFG(0x1a2, 0x30),		/* :264  0x688 */

	/* These three are what the second revision of the silicon added. */
	PHY_TRSV_CFG(0x168, 0x40),		/* :266  0x5a0 */
	PHY_TRSV_CFG(0x169, 0x38),		/* :267  0x5a4 */
	PHY_TRSV_CFG(0x1b9, 0x18),		/* :268  0x6e4 */

	PHY_COMN_REG_CFG(0x3f, 0x18),		/* :270  0x0fc */
	PHY_COMN_REG_CFG(0x3f, 0x00),		/* :271  0x0fc */
	PHY_DELAY_CFG(200),			/* :272  COMMON_WAIT 0xc8 */

	PHY_CFG_TABLE_END,
};

/*
 * After the link has come up.  Vendor table post_init_cfg_evt1_g3,
 * ufs-cal-9820.c:388.
 *
 * The vendor brackets this whole block with a pair of UniPro debug writes,
 * attribute 0xa006 set to 0x80000000 before it and back to 0 after it,
 * ufs-cal-9820.c:396 and :447.  Those go over DME, so the host controller
 * driver owns them and has to keep this call between them.
 */
static const struct samsung_ufs_phy_cfg exynos9820_post_link_cfg[] = {
	PHY_DELAY_CFG(2000),			/* :397  COMMON_WAIT 0x7d0 */

	PHY_COMN_REG_CFG(0x3f, 0x10),		/* :399  0x0fc */

	PHY_TRSV_CFG(0x1b6, 0xc0),		/* :401  0x6d8 */
	PHY_TRSV_CFG(0x101, 0x06),		/* :402  0x404 */
	PHY_TRSV_CFG(0x102, 0x06),		/* :403  0x408 */
	PHY_TRSV_CFG(0x104, 0x01),		/* :404  0x410 */
	PHY_TRSV_CFG(0x105, 0x11),		/* :405  0x414 */

	PHY_TRSV_CFG(0x193, 0x06),		/* :407  0x64c */
	PHY_TRSV_CFG(0x19a, 0x00),		/* :408  0x668 */
	PHY_TRSV_CFG(0x19c, 0x00),		/* :409  0x670 */

	PHY_TRSV_CFG(0x12f, 0x12),		/* :411  0x4bc */
	PHY_TRSV_CFG(0x131, 0x12),		/* :412  0x4c4 */
	PHY_TRSV_CFG(0x133, 0x00),		/* :413  0x4cc */
	PHY_TRSV_CFG(0x135, 0x00),		/* :414  0x4d4 */

	PHY_COMN_REG_CFG(0x27, 0x11),		/* :416  0x09c */
	PHY_COMN_REG_CFG(0x28, 0x11),		/* :417  0x0a0 */
	PHY_COMN_REG_CFG(0x43, 0x00),		/* :418  0x10c */
	PHY_TRSV_CFG(0x119, 0x33),		/* :419  0x464 */
	PHY_TRSV_CFG(0x11a, 0x37),		/* :420  0x468 */
	PHY_TRSV_CFG(0x11b, 0x31),		/* :421  0x46c */
	PHY_TRSV_CFG(0x11c, 0x00),		/* :422  0x470 */

	PHY_TRSV_CFG(0x181, 0x00),		/* :424  0x604 */
	PHY_TRSV_CFG(0x182, 0x82),		/* :425  0x608 */
	PHY_TRSV_CFG(0x183, 0x00),		/* :426  0x60c */
	PHY_TRSV_CFG(0x184, 0x98),		/* :427  0x610 */
	PHY_TRSV_CFG(0x186, 0x60),		/* :428  0x618 */
	PHY_TRSV_CFG(0x188, 0x70),		/* :429  0x620 */

	PHY_TRSV_CFG(0x11d, 0x33),		/* :431  0x474 */
	PHY_TRSV_CFG(0x11e, 0x37),		/* :432  0x478 */
	PHY_TRSV_CFG(0x11f, 0x31),		/* :433  0x47c */
	PHY_TRSV_CFG(0x120, 0x00),		/* :434  0x480 */

	PHY_TRSV_CFG(0x126, 0x00),		/* :436  0x498 */
	PHY_TRSV_CFG(0x127, 0x00),		/* :437  0x49c */

	PHY_TRSV_CFG(0x152, 0x2d),		/* :439  0x548 */
	PHY_TRSV_CFG(0x153, 0xb7),		/* :440  0x54c */
	PHY_TRSV_CFG(0x154, 0x00),		/* :441  0x550 */

	PHY_COMN_REG_CFG(0x3f, 0x18),		/* :443  0x0fc */
	PHY_COMN_REG_CFG(0x3f, 0x00),		/* :444  0x0fc */

	/*
	 * The wait belongs here, at the end of the table, because what it
	 * waits for is what the lines above it set going.
	 */
	PHY_WAIT_CAL_CFG(0x1ed, 0x08),		/* :445  0x7b4 */

	PHY_CFG_TABLE_END,
};

/*
 * Before the move to a high speed gear.  Vendor table calib_of_hs_rate_b,
 * ufs-cal-9820.c:549.  One register is given two values, one for gear 1 and
 * one for everything faster, so both lines are kept and the gear decides.
 */
static const struct samsung_ufs_phy_cfg exynos9820_pre_pwr_hs_cfg[] = {
	PHY_TRSV_CFG_GEAR(0x106, 0x10, PHY_GEAR(1)),	/* :568  0x418 */
	PHY_TRSV_CFG_GEAR(0x106, 0x3c, PHY_GEAR_2_TO_4),/* :569  0x418 */
	PHY_TRSV_CFG(0x13a, 0x03),			/* :570  0x4e8 */

	PHY_CFG_TABLE_END,
};

/*
 * After that move.  Vendor table post_calib_of_hs_rate_b, ufs-cal-9820.c:574.
 */
static const struct samsung_ufs_phy_cfg exynos9820_post_pwr_hs_cfg[] = {
	PHY_WAIT_CDR_CFG(0x1ee, 0x08),		/* :576  0x7b8 */
	PHY_TRSV_CFG(0x13a, 0x01),		/* :577  0x4e8 */

	PHY_CFG_TABLE_END,
};

/*
 * Waiting for the PHY to report that its own calibration has finished.  The
 * vendor polls a hundred times, forty microseconds apart, ufs-cal-9820.c:969
 * to :984, function ufs30_cal_done_wait.
 *
 * That function returns success even when the bit never appears, :983
 * "return UFS_CAL_NO_ERROR;" on the way out of the loop, so the vendor treats
 * this as advisory rather than a reason to give up on the link.  The same is
 * done here, and the timeout is only reported, because refusing to boot from
 * storage over a bit the vendor itself does not insist on would be a worse
 * failure than carrying on.  A first bring-up on real hardware should watch
 * for this message.
 */
#define EXYNOS9820_CAL_TRIES			100
#define EXYNOS9820_CAL_POLL_US			40

static int exynos9820_phy_wait_for_cal(struct samsung_ufs_phy *phy, u8 lane,
				       u32 off, u32 mask)
{
	unsigned int i;
	u32 reg;

	for (i = 0; i < EXYNOS9820_CAL_TRIES; i++) {
		udelay(EXYNOS9820_CAL_POLL_US);

		reg = samsung_ufs_phy_trsv_read(phy, lane, off);
		if ((reg & mask) == mask)
			return 0;
	}

	dev_warn(phy->dev, "lane %u did not report calibration done\n", lane);

	return 0;
}

/*
 * Waiting for the receiver of one lane to lock onto the incoming data.  The
 * vendor polls a hundred times, forty microseconds apart, and after each miss
 * takes the clock recovery block down and back up, ufs-cal-9820.c:915 to :940,
 * function ufs30_cal_wait_cdr_lock, whose retry writes 0x10 and then 0x18 to
 * byte 0x460, register 0x118.
 *
 * Unlike the calibration wait above, this one really does fail: :939
 * "return UFS_CAL_ERROR;" once the tries run out.
 */
#define EXYNOS9820_CDR_TRIES			100
#define EXYNOS9820_CDR_POLL_US			40
#define EXYNOS9820_CDR_SETTLE_US		1
#define EXYNOS9820_CDR_RESTART_REG		0x118
#define EXYNOS9820_CDR_RESTART_DOWN		0x10
#define EXYNOS9820_CDR_RESTART_UP		0x18

static int exynos9820_phy_wait_for_cdr(struct samsung_ufs_phy *phy, u8 lane,
				       u32 off, u32 mask)
{
	unsigned int i;
	u32 reg;

	for (i = 0; i < EXYNOS9820_CDR_TRIES; i++) {
		udelay(EXYNOS9820_CDR_POLL_US);

		reg = samsung_ufs_phy_trsv_read(phy, lane, off);
		if ((reg & mask) == mask)
			return 0;

		udelay(EXYNOS9820_CDR_SETTLE_US);

		samsung_ufs_phy_trsv_write(phy, lane,
					   EXYNOS9820_CDR_RESTART_REG,
					   EXYNOS9820_CDR_RESTART_DOWN);
		samsung_ufs_phy_trsv_write(phy, lane,
					   EXYNOS9820_CDR_RESTART_REG,
					   EXYNOS9820_CDR_RESTART_UP);
	}

	dev_err(phy->dev, "lane %u never locked onto the data\n", lane);

	return -ETIMEDOUT;
}

const struct samsung_ufs_phy_drvdata exynos9820_ufs_phy = {
	.cfg = {
		[UFS_PHY_PRE_LINK]	= exynos9820_pre_link_cfg,
		[UFS_PHY_POST_LINK]	= exynos9820_post_link_cfg,
		[UFS_PHY_PRE_PWR_HS]	= exynos9820_pre_pwr_hs_cfg,
		[UFS_PHY_POST_PWR_HS]	= exynos9820_post_pwr_hs_cfg,
	},
	.isol = {
		.offset	= EXYNOS9820_PHY_CTRL,
		.mask	= EXYNOS9820_PHY_CTRL_MASK,
		.en	= EXYNOS9820_PHY_CTRL_EN,
	},
	.lane_stride	= EXYNOS9820_LANE_STRIDE,
	.pma_span	= EXYNOS9820_PMA_SPAN,
	.wait_for_cal	= exynos9820_phy_wait_for_cal,
	.wait_for_cdr	= exynos9820_phy_wait_for_cdr,
};
