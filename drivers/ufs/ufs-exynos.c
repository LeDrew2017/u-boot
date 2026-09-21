// SPDX-License-Identifier: GPL-2.0+
/*
 * UFS host controller driver for the Samsung Exynos9820 SoC.
 *
 * Copyright (c) 2026 Artur Szafraniec <ganggg111@gmail.com>
 *
 * The link of this controller is brought up in four steps, and at each of them
 * a table of attributes has to be written.  Those tables come from the vendor's
 * calibration layer for this SoC, drivers/scsi/ufs/ufs-cal-9820.c of the
 * Samsung kernel, and each line below names the line it came from.
 *
 * That calibration layer writes two kinds of things at each step: attributes of
 * the link, which go out over DME or straight into the UniPro window, and
 * registers of the PHY's analogue block.  The second kind belongs to the PHY
 * driver, phy-exynos9820-ufs.c, and is reached from here through the generic
 * PHY configure call.  So a table entry of kind UFS_CFG_PHY stands exactly
 * where the vendor's own table has its block of PHY writes, which keeps the
 * order the hardware sees the same as the vendor's.
 *
 * Which of the vendor's tables apply is decided by the board: evt-ver = [01]
 * takes the second revision of the silicon, ufs,pmd-attr-gear = [03] the gear 3
 * variant of the post link table, and brd-for-cal = [01] is BRD_ALL, which
 * drops the lines meant for the emulator.  One such emulator line sits in the
 * middle of the pre link table, at ufs-cal-9820.c:237, and is absent here.
 */

#include <clk.h>
#include <dm.h>
#include <generic-phy.h>
#include <samsung-ufs-phy.h>
#include <asm/io.h>
#include <dm/device_compat.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/log2.h>

#include "ufs.h"
#include "ufshci.h"
#include "unipro.h"
#include "ufs-exynos.h"

/* Kind of a calibration table entry. */
enum {
	UFS_CFG_END = 0,	/* end of the table, must stay zero */
	UFS_CFG_DME,		/* attribute of the link, written once */
	UFS_CFG_DME_RX,		/* attribute of one receive lane */
	UFS_CFG_DME_TX,		/* attribute of one transmit lane */
	UFS_CFG_DME_RX_PRD,	/* receive lane, value is the clock period */
	UFS_CFG_DME_TX_PRD,	/* transmit lane, value is the clock period */
	UFS_CFG_DME_RX_LR,	/* receive lane, three bytes of a period */
	UFS_CFG_DME_TX_LR,	/* transmit lane, three bytes of a period */
	UFS_CFG_UNIPRO,		/* straight into the UniPro window */
	UFS_CFG_UNIPRO_PRD,	/* the same, value is the clock period */
	UFS_CFG_ADAPT_LEN,	/* read, round up, write back */
	UFS_CFG_PHY,		/* hand over to the PHY driver */
};

/**
 * struct exynos_ufs_cfg - one line of a calibration table
 *
 * @addr:	attribute or register the line is about; for UFS_CFG_PHY it is
 *		the calibration step being asked for
 * @val:	value to write, where the line carries one
 * @id:		kind of the entry, one of the UFS_CFG_* values above
 */
struct exynos_ufs_cfg {
	u32 addr;
	u32 val;
	u8 id;
};

#define UFS_CFG_TABLE_END	{ .id = UFS_CFG_END }
#define DME_CFG(a, v)		{ .addr = (a), .val = (v), .id = UFS_CFG_DME }
#define DME_RX_CFG(a, v)	{ .addr = (a), .val = (v), .id = UFS_CFG_DME_RX }
#define DME_TX_CFG(a, v)	{ .addr = (a), .val = (v), .id = UFS_CFG_DME_TX }
#define DME_RX_PRD_CFG(a)	{ .addr = (a), .id = UFS_CFG_DME_RX_PRD }
#define DME_TX_PRD_CFG(a)	{ .addr = (a), .id = UFS_CFG_DME_TX_PRD }
#define DME_RX_LR_CFG(a)	{ .addr = (a), .id = UFS_CFG_DME_RX_LR }
#define DME_TX_LR_CFG(a)	{ .addr = (a), .id = UFS_CFG_DME_TX_LR }
#define UNIPRO_CFG(a, v)	{ .addr = (a), .val = (v), .id = UFS_CFG_UNIPRO }
#define UNIPRO_PRD_CFG(a)	{ .addr = (a), .id = UFS_CFG_UNIPRO_PRD }
#define ADAPT_LEN_CFG(a)	{ .addr = (a), .id = UFS_CFG_ADAPT_LEN }
#define PHY_CFG(step)		{ .addr = (step), .id = UFS_CFG_PHY }

/*
 * Before the link is started.  Vendor table init_cfg_evt1, ufs-cal-9820.c:226.
 */
static const struct exynos_ufs_cfg exynos9820_pre_link_cfg[] = {
	UNIPRO_PRD_CFG(0x44),			/* :227 */

	DME_CFG(0x200, 0x40),			/* :229 */
	DME_RX_PRD_CFG(0x12),			/* :230 */
	DME_TX_PRD_CFG(0xaa),			/* :231 */
	DME_TX_CFG(0xa9, 0x02),			/* :232 */
	DME_TX_LR_CFG(0xab),			/* :233 */
	DME_RX_CFG(0x11, 0x00),			/* :234 */
	DME_RX_LR_CFG(0x1b),			/* :235 */
	DME_RX_CFG(0x2f, 0x79),			/* :236 */
	/* :237 is for the emulator only and is deliberately absent */
	DME_RX_CFG(0x84, 0x01),			/* :238 */
	DME_TX_CFG(0x04, 0x01),			/* :239 */
	DME_RX_CFG(0x25, 0xf6),			/* :240 */
	DME_CFG(0x200, 0x00),			/* :241 */

	DME_CFG(0x155e, 0x0),			/* :243 */
	DME_CFG(0x3000, 0x0),			/* :244 */
	DME_CFG(0x3001, 0x1),			/* :245 */
	DME_CFG(0x4021, 0x1),			/* :246 */
	DME_CFG(0x4020, 0x1),			/* :247 */

	/* The rest of the vendor table is the PHY's analogue block. */
	PHY_CFG(UFS_PHY_PRE_LINK),

	UFS_CFG_TABLE_END,
};

/*
 * After the link has come up.  Vendor table post_init_cfg_evt1_g3,
 * ufs-cal-9820.c:388.  The pair of writes to attribute 0xa006 brackets the
 * PHY's block, so the hand-over sits between them, exactly as it does there.
 */
static const struct exynos_ufs_cfg exynos9820_post_link_cfg[] = {
	ADAPT_LEN_CFG(0x15d2),			/* :389 */
	ADAPT_LEN_CFG(0x15d3),			/* :390 */

	DME_CFG(0x9529, 0x01),			/* :392 */
	DME_CFG(0x15a4, 0x3e8),			/* :393 */
	DME_CFG(0x9529, 0x00),			/* :394 */

	DME_CFG(0xa006, 0x80000000),		/* :396 */
	PHY_CFG(UFS_PHY_POST_LINK),
	DME_CFG(0xa006, 0x0),			/* :447 */

	UFS_CFG_TABLE_END,
};

/*
 * Before the link is moved to a high speed gear.  Vendor table
 * calib_of_hs_rate_b, ufs-cal-9820.c:549.  The six timer values are written
 * twice, once as link attributes and once straight into the UniPro window;
 * both halves are the vendor's and both are kept.
 */
static const struct exynos_ufs_cfg exynos9820_pre_pwr_cfg[] = {
	DME_CFG(0x15d4, 0x1),			/* :550 */

	DME_CFG(0x2041, 8064),			/* :552 */
	DME_CFG(0x2042, 28224),			/* :553 */
	DME_CFG(0x2043, 20160),			/* :554 */
	DME_CFG(0x15b0, 12000),			/* :555 */
	DME_CFG(0x15b1, 32000),			/* :556 */
	DME_CFG(0x15b2, 16000),			/* :557 */

	UNIPRO_CFG(0x7888, 8064),		/* :559 */
	UNIPRO_CFG(0x788c, 28224),		/* :560 */
	UNIPRO_CFG(0x7890, 20160),		/* :561 */
	UNIPRO_CFG(0x78b8, 12000),		/* :562 */
	UNIPRO_CFG(0x78bc, 32000),		/* :563 */
	UNIPRO_CFG(0x78c0, 16000),		/* :564 */

	PHY_CFG(UFS_PHY_PRE_PWR_HS),

	UFS_CFG_TABLE_END,
};

/*
 * After that move.  Vendor table post_calib_of_hs_rate_b, ufs-cal-9820.c:574,
 * which for this board holds nothing but the PHY's own work.
 */
static const struct exynos_ufs_cfg exynos9820_post_pwr_cfg[] = {
	PHY_CFG(UFS_PHY_POST_PWR_HS),

	UFS_CFG_TABLE_END,
};

/**
 * struct exynos_ufs - state of one Exynos UFS host
 *
 * @hba:	the controller this belongs to
 * @dev:	the host device
 * @reg_hci:	the vendor's own register block
 * @reg_unipro:	the UniPro register block
 * @reg_ufsp:	the protector block, whose security unit gates memory
 * @reg_iocc:	the one register that says whether the host snoops caches
 * @phy:	the PHY of the link
 * @clks:	every clock named on the node
 * @clk_unipro:	the UniPro clock, whose rate the periods are computed from
 * @mclk_rate:	that rate, in hertz
 * @lane_cnt:	lanes the link offers, learnt before the link is started
 */
/* No UniPro reference on this family runs anywhere near this. */
#define EXYNOS_UFS_MCLK_MAX	1000000000UL

struct exynos_ufs {
	struct ufs_hba *hba;
	struct udevice *dev;
	void __iomem *reg_hci;
	void __iomem *reg_unipro;
	void __iomem *reg_ufsp;
	void __iomem *reg_iocc;
	struct phy phy;
	struct clk_bulk clks;
	struct clk clk_unipro;
	u32 mclk_rate;
	u8 lane_cnt;
};

static inline void hci_writel(struct exynos_ufs *ufs, u32 val, u32 reg)
{
	writel(val, ufs->reg_hci + reg);
}

static inline u32 hci_readl(struct exynos_ufs *ufs, u32 reg)
{
	return readl(ufs->reg_hci + reg);
}

static inline void ufsp_writel(struct exynos_ufs *ufs, u32 val, u32 reg)
{
	writel(val, ufs->reg_ufsp + reg);
}

static inline u32 ufsp_readl(struct exynos_ufs *ufs, u32 reg)
{
	return readl(ufs->reg_ufsp + reg);
}

static inline void hci_rmw(struct exynos_ufs *ufs, u32 reg, u32 clr, u32 set)
{
	hci_writel(ufs, (hci_readl(ufs, reg) & ~clr) | set, reg);
}

static inline void unipro_writel(struct exynos_ufs *ufs, u32 val, u32 reg)
{
	writel(val, ufs->reg_unipro + reg);
}

/*
 * The four periods the link is told about are all derived from the rate of the
 * UniPro clock.  The vendor spells them out twice, once for a boot loader and
 * once for an operating system, in floating point and in integers; the two
 * come to the same number, so only the integer form is here.
 *
 * ufs-cal-9820.c:38 gives the clock period in nanoseconds, :42 the same rounded
 * to nearest, :47 the period a sixteenth of a nanosecond at a time, and :56 to
 * :62 the two line reset periods, whose constants are 32 and 10 tenths of a
 * microsecond.
 */
static u32 exynos_ufs_mclk_period(struct exynos_ufs *ufs)
{
	return DIV_ROUND_CLOSEST(1000000000L, ufs->mclk_rate);
}

static u32 exynos_ufs_unipro18_period(struct exynos_ufs *ufs)
{
	return 16 * 1000 * 1000000L / ufs->mclk_rate;
}

static u32 exynos_ufs_tx_line_reset_period(struct exynos_ufs *ufs)
{
	return DIV_ROUND_CLOSEST(32 * (ufs->mclk_rate / 10), 1000);
}

static u32 exynos_ufs_rx_line_reset_period(struct exynos_ufs *ufs)
{
	return DIV_ROUND_CLOSEST(10 * (ufs->mclk_rate / 10), 1000);
}

/*
 * A line reset period does not fit an attribute, so it goes out a byte at a
 * time into three attributes in a row, most significant first.
 */
static int exynos_ufs_set_lr_period(struct exynos_ufs *ufs, u32 attr, u8 lane,
				    u32 period)
{
	unsigned int i;
	int err;

	for (i = 0; i < 3; i++) {
		err = ufshcd_dme_set(ufs->hba,
				     UIC_ARG_MIB_SEL(attr + i, lane),
				     (period >> (16 - 8 * i)) & 0xff);
		if (err)
			return err;
	}

	return 0;
}

/*
 * The vendor rounds this attribute up so that one more than it divides by
 * four, unless the hardware has already reported a value of its own, in which
 * case only a too small one is corrected.  ufs-cal-9820.c:1015 to :1031.
 */
static int exynos_ufs_set_adapt_length(struct exynos_ufs *ufs, u32 attr)
{
	u32 val;
	int err;

	err = ufshcd_dme_get(ufs->hba, UIC_ARG_MIB(attr), &val);
	if (err)
		return err;

	if (val & 0x80) {
		if ((val & 0x7f) >= 2)
			return 0;
		val = 0x82;
	} else {
		while (((val + 1) % 4) != 0)
			val++;
	}

	return ufshcd_dme_set(ufs->hba, UIC_ARG_MIB(attr), val);
}

static int exynos_ufs_phy_step(struct exynos_ufs *ufs,
			       enum samsung_ufs_phy_step step, unsigned int gear)
{
	struct samsung_ufs_phy_params param = {
		.step		= step,
		.lane_cnt	= ufs->lane_cnt,
		.gear		= gear,
	};

	return generic_phy_configure(&ufs->phy, &param);
}

/* The kinds of entry that are written once per lane of the link. */
static int exynos_ufs_cfg_lane(struct exynos_ufs *ufs,
			       const struct exynos_ufs_cfg *cfg, u8 lane)
{
	struct ufs_hba *hba = ufs->hba;
	u32 rx = UIC_ARG_MIB_SEL(cfg->addr, RX_LANE_0 + lane);
	u32 tx = UIC_ARG_MIB_SEL(cfg->addr, TX_LANE_0 + lane);

	switch (cfg->id) {
	case UFS_CFG_DME_RX:
		return ufshcd_dme_set(hba, rx, cfg->val);
	case UFS_CFG_DME_TX:
		return ufshcd_dme_set(hba, tx, cfg->val);
	case UFS_CFG_DME_RX_PRD:
		return ufshcd_dme_set(hba, rx, exynos_ufs_mclk_period(ufs));
	case UFS_CFG_DME_TX_PRD:
		return ufshcd_dme_set(hba, tx, exynos_ufs_mclk_period(ufs));
	case UFS_CFG_DME_RX_LR:
		return exynos_ufs_set_lr_period(ufs, cfg->addr,
				RX_LANE_0 + lane,
				exynos_ufs_rx_line_reset_period(ufs));
	case UFS_CFG_DME_TX_LR:
		return exynos_ufs_set_lr_period(ufs, cfg->addr,
				TX_LANE_0 + lane,
				exynos_ufs_tx_line_reset_period(ufs));
	default:
		dev_err(ufs->dev, "unknown calibration entry %u\n", cfg->id);
		return -EINVAL;
	}
}

static int exynos_ufs_calibrate(struct exynos_ufs *ufs,
				const struct exynos_ufs_cfg *cfg,
				unsigned int gear)
{
	struct ufs_hba *hba = ufs->hba;
	u8 lane;
	int err;

	for (; cfg->id != UFS_CFG_END; cfg++) {
		switch (cfg->id) {
		case UFS_CFG_DME:
			err = ufshcd_dme_set(hba, UIC_ARG_MIB(cfg->addr),
					     cfg->val);
			break;
		case UFS_CFG_UNIPRO:
			unipro_writel(ufs, cfg->val, cfg->addr);
			err = 0;
			break;
		case UFS_CFG_UNIPRO_PRD:
			unipro_writel(ufs, exynos_ufs_unipro18_period(ufs),
				      cfg->addr);
			err = 0;
			break;
		case UFS_CFG_ADAPT_LEN:
			err = exynos_ufs_set_adapt_length(ufs, cfg->addr);
			break;
		case UFS_CFG_PHY:
			err = exynos_ufs_phy_step(ufs, cfg->addr, gear);
			break;
		default:
			err = 0;
			for (lane = 0; lane < ufs->lane_cnt && !err; lane++)
				err = exynos_ufs_cfg_lane(ufs, cfg, lane);
			break;
		}

		if (err) {
			dev_err(ufs->dev,
				"calibration entry %u for 0x%x failed: %d\n",
				cfg->id, cfg->addr, err);
			return err;
		}
	}

	return 0;
}

/*
 * How many lanes there are has to be known before the link is started, because
 * the tables above are written per lane.  The controller reports it over DME
 * once it is enabled, which is early enough; the core only reads the connected
 * count, and only after the link is up.
 */
static int exynos_ufs_read_lane_count(struct exynos_ufs *ufs)
{
	u32 rx, tx;
	int err;

	if (ufs->lane_cnt)
		return 0;

	err = ufshcd_dme_get(ufs->hba, UIC_ARG_MIB(PA_AVAILRXDATALANES), &rx);
	if (err)
		return err;

	err = ufshcd_dme_get(ufs->hba, UIC_ARG_MIB(PA_AVAILTXDATALANES), &tx);
	if (err)
		return err;

	ufs->lane_cnt = min_t(u32, rx, tx);
	if (!ufs->lane_cnt) {
		dev_err(ufs->dev, "the link reports no lanes at all\n");
		return -ENODEV;
	}

	return 0;
}

static void exynos_ufs_config_host(struct exynos_ufs *ufs)
{
	/* Let nothing gate a clock away while the link is being brought up. */
	hci_rmw(ufs, HCI_FORCE_HCS, HCI_CORECLK_STOP_EN, 0);
	hci_rmw(ufs, HCI_CLKSTOP_CTRL, CLK_STOP_MASK, 0);
	hci_rmw(ufs, HCI_UFS_ACG_DISABLE, 0, HCI_UFS_ACG_DISABLE_EN);
	hci_rmw(ufs, HCI_IOP_ACG_DISABLE, HCI_IOP_ACG_DISABLE_EN, 0);

	/*
	 * The counter the controller measures microseconds with, and the
	 * choice to feed interrupt aggregation from it.
	 */
	hci_rmw(ufs, HCI_UFSHCI_V2P1_CTRL, 0, IA_TICK_SEL);
	hci_writel(ufs, (ufs->mclk_rate / 1000000) & CNT_VAL_1US_MASK,
		   HCI_1US_TO_CNT_VAL);
}

static int exynos_ufs_sw_reset(struct exynos_ufs *ufs)
{
	unsigned int i;

	hci_rmw(ufs, HCI_FORCE_HCS, HCI_CORECLK_STOP_EN, 0);
	hci_writel(ufs, UFS_SW_RST_MASK, HCI_SW_RST);

	/* The vendor gives this one millisecond, ufs-exynos.c:656. */
	for (i = 0; i < 1000; i++) {
		if (!(hci_readl(ufs, HCI_SW_RST) & UFS_SW_RST_MASK))
			return 0;
		udelay(1);
	}

	dev_err(ufs->dev, "the host did not come out of reset\n");

	return -ETIMEDOUT;
}

/* Bit 0 of this register is the reset pin of the storage device. */
static void exynos_ufs_dev_hw_reset(struct exynos_ufs *ufs)
{
	hci_writel(ufs, 0, HCI_GPIO_OUT);
	udelay(5);
	hci_writel(ufs, 1, HCI_GPIO_OUT);
}

/*
 * The core asks for this before it asks for anything else, which on this host
 * is too early to be of any use: the software reset of the controller, done
 * from the notifier below, clears the very register this pulse is made with.
 * The pulse is therefore repeated there, once the host is configured, and the
 * vendor driver does the same thing in the same order.
 */
static int exynos_ufs_device_reset(struct ufs_hba *hba)
{
	exynos_ufs_dev_hw_reset(dev_get_priv(hba->dev));

	return 0;
}

/* The two bits of the system register that make the host snoop the caches. */
#define EXYNOS_UFS_IOCC_MASK	0x00c00000

/*
 * Take the host off the coherent path.
 *
 * This loader keeps its descriptors in ordinary cacheable memory and cleans
 * and invalidates them around every request by hand, which is the arrangement
 * for a host that does not snoop.  Whatever runs before us leaves the host
 * snooping, because the system it starts is built the other way round, and the
 * two arrangements do not mix: a host that writes its completion status
 * coherently has that write thrown away by the invalidate that follows, and
 * what is read back is the value this side wrote before the request.
 *
 * Upstream Linux draws the same line, disabling these bits whenever the device
 * tree does not claim the controller is coherent.
 */
static void exynos_ufs_config_iocc(struct exynos_ufs *ufs)
{
	u32 reg = readl(ufs->reg_iocc);

	writel(reg & ~EXYNOS_UFS_IOCC_MASK, ufs->reg_iocc);

	dev_info(ufs->dev, "coherency: %08x -> %08x\n", reg,
		 readl(ufs->reg_iocc));
}

/*
 * Report the state of the protector, and leave it alone.
 *
 * The region descriptors of this block, which say what of memory the
 * controller may reach, are not ours to write.  Measured on this phone: the
 * security register at the bottom of the block reads and writes without
 * complaint, and the first write to a region descriptor comes back as an
 * SError, which is how a write the bus refuses arrives.  The window the
 * vendor's device tree declares, a bare 0x100, is therefore not an
 * understatement but an exact description of the part we may touch, and the
 * vendor's own driver goes through firmware for the rest.
 *
 * Nothing here needs them opened anyway: whatever ran before us left the
 * regions set the way it reads storage itself.
 */
static void exynos_ufs_report_smu(struct exynos_ufs *ufs)
{
	dev_dbg(ufs->dev, "protector: security %08x, region %08x..%08x\n",
		ufsp_readl(ufs, UFSPRSECURITY), ufsp_readl(ufs, UFSPSBEGIN0),
		ufsp_readl(ufs, UFSPSEND0));
}

static int exynos_ufs_hce_enable_notify(struct ufs_hba *hba,
					enum ufs_notify_change_status status)
{
	struct exynos_ufs *ufs = dev_get_priv(hba->dev);
	int err;

	if (status != PRE_CHANGE)
		return 0;

	err = exynos_ufs_sw_reset(ufs);
	if (err)
		return err;

	exynos_ufs_config_host(ufs);
	exynos_ufs_report_smu(ufs);
	exynos_ufs_config_iocc(ufs);

	/*
	 * Last, not first.  The software reset above clears the register this
	 * pulse is made with, so a reset given where the core asks for one is
	 * undone a moment later and the device stays held for the whole link
	 * start-up.  The vendor driver resets the device at the end of its own
	 * host reset, after the host is configured, which is what this is.
	 *
	 * Measured both ways on this phone: with the pulse the link comes up
	 * and the device answers, without it the start-up ends with the
	 * device-present bit clear and -ENXIO.  It is not optional, and the
	 * unit attention it makes the device report afterwards is simply part
	 * of the bargain.
	 */
	exynos_ufs_dev_hw_reset(ufs);

	return 0;
}

/*
 * The settings the data path runs on, written once the link is up.
 *
 * They are not written earlier because the core enables the controller after
 * it asks for the configuration before it, and taking the enable bit from
 * zero to one resets the controller, which is where anything written before
 * it goes.  Upstream Linux writes the same set in its own post-link step for
 * the same reason.  What has to be in place before the link can come up at
 * all, the clock gating and the microsecond counter, stays where it was.
 */
static void exynos_ufs_config_data_path(struct exynos_ufs *ufs)
{
	hci_writel(ufs, 0xa, HCI_DATA_REORDER);

	/*
	 * Descriptor entries count bytes rather than blocks, which is what the
	 * matching quirk tells the core.  The two have to be set together.
	 */
	/*
	 * The size here is the data unit the host counts in, as a power of
	 * two: twelve is four kilobytes.
	 *
	 * Prefetching of the descriptor table is deliberately left off.  The
	 * host only prefetches correctly when the hardware encryption unit is
	 * in use, because that unit gives the table a wider entry than the
	 * standard one, and a host prefetching wide entries out of a table
	 * written with narrow ones finds no usable segment at all.  Upstream
	 * Linux ties the bit to encryption being enabled for the same reason.
	 * Nothing here enables encryption, and the descriptor type field of
	 * the protector reads as zero on this phone, which is the narrow
	 * entry, so the bit has to stay clear.
	 */
	hci_writel(ufs, PRDT_SET_SIZE(ilog2(DATA_UNIT_SIZE)), HCI_TXPRDT_ENTRY_SIZE);
	hci_writel(ufs, PRDT_SET_SIZE(ilog2(DATA_UNIT_SIZE)), HCI_RXPRDT_ENTRY_SIZE);

	hci_writel(ufs, 0xffffffff, HCI_UTRL_NEXUS_TYPE);
	hci_writel(ufs, 0xffffffff, HCI_UTMRL_NEXUS_TYPE);

	hci_writel(ufs, WLU_EN | BURST_LEN(3), HCI_AXIDMA_RWDATA_BURST_LEN);
}

static int exynos_ufs_link_startup_notify(struct ufs_hba *hba,
					  enum ufs_notify_change_status status)
{
	struct exynos_ufs *ufs = dev_get_priv(hba->dev);
	u32 status_reg, val;
	int err;

	if (status == PRE_CHANGE) {
		/*
		 * The core calls this again for every retry of the link
		 * start-up, so everything below has to survive being done
		 * twice.  Reading the lane count is the one part that does
		 * not, because the second time round the link may already be
		 * partly up, so it is kept from the first pass.
		 */
		err = exynos_ufs_read_lane_count(ufs);
		if (err)
			return err;

		err = exynos_ufs_calibrate(ufs, exynos9820_pre_link_cfg, 0);
		if (err)
			return err;

		/*
		 * The one reading that tells the two possible faults apart.
		 * A timed out UIC command says only that the controller never
		 * reported the command done; it does not say whether the
		 * controller was ready to take one at all.  That is what the
		 * ready bit below is: clear means this side is not running,
		 * which is a clock or a reset, and set means the command was
		 * taken and the fault lies further out, in the link, the PHY
		 * or the device.
		 */
		status_reg = ufshcd_readl(hba, REG_CONTROLLER_STATUS);
		dev_info(ufs->dev,
			 "link start-up: status %08x, UIC ready %u, irq %08x, PA error %08x\n",
			 status_reg, !!(status_reg & UIC_COMMAND_READY),
			 ufshcd_readl(hba, REG_INTERRUPT_STATUS),
			 ufshcd_readl(hba,
				      REG_UIC_ERROR_CODE_PHY_ADAPTER_LAYER));

		return 0;
	}

	err = exynos_ufs_calibrate(ufs, exynos9820_post_link_cfg, 0);
	if (err)
		return err;

	exynos_ufs_config_data_path(ufs);

	/*
	 * Whatever ran before this loader left the link free to put itself to
	 * sleep after a spell of doing nothing, and there is nothing here that
	 * would wake it again.  A request handed to a sleeping link is simply
	 * not taken up: no error, no interrupt, and the slot stays claimed
	 * until somebody takes it back.  The first request after the power
	 * mode change still goes through, because the link has not had time to
	 * drop off yet, which is exactly the shape of the fault seen here.
	 */
	val = ufshcd_readl(hba, REG_AUTO_HIBERNATE_IDLE_TIMER);
	dev_info(ufs->dev, "idle timer %08x, switching it off\n", val);
	ufshcd_writel(hba, 0, REG_AUTO_HIBERNATE_IDLE_TIMER);

	return 0;
}

/*
 * The last thing the core does before it asks the link to change speed, and so
 * the only place the table for that change can be written from: this driver
 * has no hook of its own after the change, and the core has none either.
 */
static int exynos_ufs_get_max_pwr_mode(struct ufs_hba *hba,
				       struct ufs_pwr_mode_info *max_pwr_info)
{
	struct exynos_ufs *ufs = dev_get_priv(hba->dev);

	return exynos_ufs_calibrate(ufs, exynos9820_pre_pwr_cfg,
				    max_pwr_info->info.gear_rx);
}

static int exynos_ufs_init(struct ufs_hba *hba)
{
	struct exynos_ufs *ufs = dev_get_priv(hba->dev);

	ufs->hba = hba;

	/*
	 * Descriptor offsets and lengths are counted in bytes here, and the
	 * host reports a fatal error of its own on commands that the device
	 * answered perfectly well.  Both are what upstream Linux marks on
	 * every member of this family.  The core reads this while it sets the
	 * controller up, which is after this call and before anything is
	 * transferred.
	 */
	hba->quirks |= UFSHCD_QUIRK_PRDT_BYTE_GRAN |
		       UFSHCD_QUIRK_BROKEN_OCS_FATAL_ERROR;

	/*
	 * This host counts a transfer in units of four kilobytes: the size of
	 * a descriptor entry is given to it as a power of two and it works in
	 * whole units of that.  So no entry may cover more than one unit, and
	 * the buffer itself has to begin on a unit boundary.  Upstream Linux
	 * states both, and says of the second that it follows directly from
	 * the first.  A buffer that begins elsewhere is not refused: the host
	 * keeps the slot, raises no interrupt, and the command never returns.
	 */
	hba->max_segment_size = DATA_UNIT_SIZE;
	hba->dma_alignment = DATA_UNIT_SIZE;

	return 0;
}

/*
 * Tell the host what kind of request is sitting in a slot.
 *
 * This register is not a one time setting.  A bit set marks its slot as
 * carrying a command for a logical unit, a bit clear marks it as carrying a
 * request for the device itself, and the host will not finish a request whose
 * bit says the wrong thing.  Setting every bit once, which is what this driver
 * did at first, therefore stops the very first request the core sends, a NOP
 * OUT, which is a request of the second kind.  Measured on this phone: the
 * link came up, the device-present bit was set, both lists reported ready and
 * the descriptors sat in memory the controller could reach, and the NOP OUT
 * still ran out of time.  The vendor driver rewrites this register for every
 * request, which is what this does.
 */
static void exynos_ufs_setup_xfer_req(struct ufs_hba *hba, int tag,
				      bool is_scsi_cmd)
{
	struct exynos_ufs *ufs = dev_get_priv(hba->dev);
	u32 type;

	type = hci_readl(ufs, HCI_UTRL_NEXUS_TYPE);

	if (is_scsi_cmd)
		type |= BIT(tag);
	else
		type &= ~BIT(tag);

	hci_writel(ufs, type, HCI_UTRL_NEXUS_TYPE);
}

static struct ufs_hba_ops exynos_ufs_hba_ops = {
	.init			= exynos_ufs_init,
	.device_reset		= exynos_ufs_device_reset,
	.hce_enable_notify	= exynos_ufs_hce_enable_notify,
	.link_startup_notify	= exynos_ufs_link_startup_notify,
	.get_max_pwr_mode	= exynos_ufs_get_max_pwr_mode,
	.setup_xfer_req		= exynos_ufs_setup_xfer_req,
};

static int exynos_ufs_probe(struct udevice *dev)
{
	struct exynos_ufs *ufs = dev_get_priv(dev);
	ulong rate;
	int err;

	ufs->dev = dev;

	/*
	 * The first window is the standard controller one and belongs to the
	 * UFS core, which takes it itself.  The other three are the vendor's
	 * own block, the UniPro block and the protector.
	 *
	 * The protector was read here at first as nothing but a hardware
	 * encryption unit, and left alone on the grounds that a boot loader
	 * has no use for one.  That was wrong: the same block holds the unit
	 * that decides what of memory the controller may reach, and with it
	 * shut the link comes up and then every transfer request times out,
	 * because the controller cannot fetch the request from memory.
	 */
	ufs->reg_hci = dev_read_addr_index_ptr(dev, 1);
	ufs->reg_unipro = dev_read_addr_index_ptr(dev, 2);
	ufs->reg_ufsp = dev_read_addr_index_ptr(dev, 3);
	ufs->reg_iocc = dev_read_addr_index_ptr(dev, 4);
	if (!ufs->reg_hci || !ufs->reg_unipro || !ufs->reg_ufsp ||
	    !ufs->reg_iocc) {
		dev_err(dev, "not all four windows of the node are there\n");
		return -EINVAL;
	}

	err = clk_get_bulk(dev, &ufs->clks);
	if (err) {
		dev_err(dev, "no clocks for the controller: %d\n", err);
		return err;
	}

	err = clk_enable_bulk(&ufs->clks);
	if (err) {
		dev_err(dev, "failed to enable the clocks: %d\n", err);
		return err;
	}

	/*
	 * Everything the link is told about time is computed from this one
	 * rate, so a wrong value here does not fail loudly, it just produces a
	 * link that does not work.  It is printed for that reason.
	 */
	err = clk_get_by_name(dev, "unipro", &ufs->clk_unipro);
	if (err) {
		dev_err(dev, "no UniPro clock to take the rate from: %d\n", err);
		return err;
	}

	rate = clk_get_rate(&ufs->clk_unipro);

	/*
	 * Checked for being an error and not only for being zero: the rate
	 * comes back as an unsigned long, so a failure arrives as a value
	 * near the top of the range, which would otherwise be taken for a
	 * frequency and quietly ruin every period computed from it.
	 */
	if (IS_ERR_VALUE(rate) || !rate || rate > EXYNOS_UFS_MCLK_MAX) {
		dev_err(dev, "the UniPro clock has no usable rate: %#lx\n",
			rate);
		return -EINVAL;
	}

	ufs->mclk_rate = rate;
	dev_info(dev, "clocks: controller %lu Hz, UniPro %u Hz\n",
		 ufs->clks.count ? clk_get_rate(&ufs->clks.clks[0]) : 0,
		 ufs->mclk_rate);

	err = generic_phy_get_by_name(dev, "ufs-phy", &ufs->phy);
	if (err) {
		dev_err(dev, "no PHY on this node: %d\n", err);
		return err;
	}

	err = generic_phy_init(&ufs->phy);
	if (err)
		return err;

	/* Both series call for the same calibration on this SoC. */
	err = generic_phy_set_mode(&ufs->phy, PHY_MODE_UFS_HS_B, 0);
	if (err)
		return err;

	err = generic_phy_power_on(&ufs->phy);
	if (err)
		return err;

	err = ufshcd_probe(dev, &exynos_ufs_hba_ops);
	if (err)
		return err;

	/*
	 * The core has no hook after the change of speed, so the last step of
	 * the calibration is done here.  It only applies if the link really did
	 * move to a high speed gear: when the core fails to work out the best
	 * mode it says so, skips the change and still reports success, which
	 * would otherwise leave storage running at the slowest speed with
	 * nothing in the log to say so.
	 */
	if (ufs->hba->pwr_info.pwr_rx != FAST_MODE &&
	    ufs->hba->pwr_info.pwr_rx != FASTAUTO_MODE) {
		dev_err(dev, "the link stayed in a slow mode, gear %u\n",
			ufs->hba->pwr_info.gear_rx);
		return -EIO;
	}

	return exynos_ufs_calibrate(ufs, exynos9820_post_pwr_cfg,
				    ufs->hba->pwr_info.gear_rx);
}

static const struct udevice_id exynos_ufs_ids[] = {
	{ .compatible = "samsung,exynos9820-ufs" },
	{ /* sentinel */ }
};

U_BOOT_DRIVER(exynos_ufs) = {
	.name		= "exynos-ufs",
	.id		= UCLASS_UFS,
	.of_match	= exynos_ufs_ids,
	.probe		= exynos_ufs_probe,
	.priv_auto	= sizeof(struct exynos_ufs),
};
