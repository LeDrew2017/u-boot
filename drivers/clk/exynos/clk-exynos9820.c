// SPDX-License-Identifier: GPL-2.0+
/*
 * Samsung Exynos9820 clock driver.
 *
 * Copyright (c) 2026 Artur Szafraniec <ganggg111@gmail.com>
 *
 * A boot loader needs far less of this SoC's clock tree than an operating
 * system does: a console and a way to read storage.  So only three of the eight
 * CMUs are described here, and only the paths that lead to those two things:
 *
 *   CMU_TOP     the PLLs and the dividers every other block is fed from
 *   CMU_PERIC0  the debug UART, which is the console
 *   CMU_FSYS1   the embedded UFS, which is where the kernel is read from
 *
 * Every offset below was taken from the Linux driver this project wrote for the
 * same SoC, where each one is checked against the vendor's own register map
 * (cmucal) by a gate.  The card UFS, MMC, PCIe, USB, display and audio paths are
 * deliberately absent: nothing in the boot path touches them.
 */

#include <dm.h>
#include <asm/io.h>
#include <dt-bindings/clock/samsung,exynos9820.h>
#include "clk.h"

/* The order here only has to be stable; it is not tied to the device tree. */
enum exynos9820_cmu_id {
	CMU_TOP,
	CMU_PERIC0,
	CMU_FSYS1,
};

/*
 * The oscillator is looked up by the name of its device tree node, which in
 * this project's board tree is "osc-clock".  Upstream Exynos trees tend to call
 * it "clock-oscclk"; a tree that does so needs this string changed to match, or
 * every mux below loses its first parent.
 */
#define OSCCLK	"osc-clock"

/* ---- CMU_TOP (0x1a330000) ------------------------------------------------ */

/*
 * PLL_CON3 holds the M, P and S fields; PLL_CON0 next to it is the control and
 * mux register.  The PLL driver reads the coefficients straight from the offset
 * it is given, so passing CON0 here silently produces nonsense rates.  The
 * vendor map shows the pairing on a PLL where it names both registers:
 * PLL_CON0_PLL_AUD0 is 0x120 and PLL_CON3_PLL_AUD0 is 0x12c.
 */
#define PLL_CON3_APLL_SHARED0			0x010c
#define PLL_CON3_APLL_SHARED1			0x012c
#define PLL_CON3_PLL_G3D			0x014c
#define PLL_CON3_PLL_SHARED0			0x016c
#define PLL_CON3_PLL_SHARED1			0x018c
#define PLL_CON3_PLL_SHARED2			0x01ac
#define PLL_CON3_PLL_SHARED3			0x01cc
#define PLL_CON3_PLL_SHARED4			0x01ec
#define CLK_CON_MUX_MUX_CLKCMU_FSYS1_BUS	0x1068
#define CLK_CON_MUX_MUX_CLKCMU_FSYS1_UFS_EMBD	0x1078
#define CLK_CON_MUX_MUX_CLKCMU_PERIC0_BUS	0x10b8
#define CLK_CON_MUX_MUX_CLKCMU_PERIC0_IP	0x10bc
#define CLK_CON_MUX_MUX_PLL_SHARED0		0x10dc
#define CLK_CON_MUX_MUX_PLL_SHARED1		0x10e0
#define CLK_CON_DIV_CLKCMU_FSYS1_UFS_EMBD	0x1864
#define CLK_CON_DIV_CLKCMU_PERIC0_BUS		0x18a4
#define CLK_CON_DIV_CLKCMU_PERIC0_IP		0x18a8
#define CLK_CON_DIV_PLL_SHARED0_DIV2		0x18cc
#define CLK_CON_DIV_PLL_SHARED0_DIV4		0x18d4
#define CLK_CON_DIV_PLL_SHARED2_DIV2		0x18e4
#define CLK_CON_DIV_PLL_SHARED3_DIV2		0x18e8
#define CLK_CON_DIV_PLL_SHARED4_DIV2		0x18ec
#define CLK_CON_GAT_CLKCMU_FSYS1_BUS		0x2000
#define CLK_CON_GAT_GATE_CLKCMU_FSYS1_UFS_EMBD	0x2080
#define CLK_CON_GAT_GATE_CLKCMU_PERIC0_BUS	0x20bc
#define CLK_CON_GAT_GATE_CLKCMU_PERIC0_IP	0x20c0

static const struct samsung_pll_clock top_pll_clks[] = {
	PLL(pll_0822x, CLK_FOUT_APLL_SHARED0, "fout_apll_shared0", OSCCLK,
	    PLL_CON3_APLL_SHARED0),
	PLL(pll_0822x, CLK_FOUT_APLL_SHARED1, "fout_apll_shared1", OSCCLK,
	    PLL_CON3_APLL_SHARED1),
	PLL(pll_0818x, CLK_FOUT_PLL_G3D, "fout_pll_g3d", OSCCLK,
	    PLL_CON3_PLL_G3D),
	PLL(pll_0817x, CLK_FOUT_PLL_SHARED0, "fout_pll_shared0", OSCCLK,
	    PLL_CON3_PLL_SHARED0),
	PLL(pll_0817x, CLK_FOUT_PLL_SHARED1, "fout_pll_shared1", OSCCLK,
	    PLL_CON3_PLL_SHARED1),
	PLL(pll_0818x, CLK_FOUT_PLL_SHARED2, "fout_pll_shared2", OSCCLK,
	    PLL_CON3_PLL_SHARED2),
	PLL(pll_0818x, CLK_FOUT_PLL_SHARED3, "fout_pll_shared3", OSCCLK,
	    PLL_CON3_PLL_SHARED3),
	PLL(pll_1018x, CLK_FOUT_PLL_SHARED4, "fout_pll_shared4", OSCCLK,
	    PLL_CON3_PLL_SHARED4),
};

PNAME(mout_pll_shared0_p)	= { "fout_pll_shared0", "fout_apll_shared0" };
PNAME(mout_pll_shared1_p)	= { "fout_pll_shared1", "fout_apll_shared1" };
PNAME(mout_cmu_fsys1_bus_p)	= { "dout_pll_shared0_div4",
				    "dout_pll_shared2_div2",
				    "dout_pll_shared4_div2",
				    "dout_pll_shared3_div2" };
PNAME(mout_cmu_fsys1_ufs_embd_p) = { OSCCLK, "dout_pll_shared0_div4",
				     "dout_pll_shared2_div2",
				     "dout_pll_shared4_div2" };
PNAME(mout_cmu_peric0_bus_p)	= { "dout_pll_shared0_div4",
				    "dout_pll_shared2_div2" };

static const struct samsung_mux_clock top_mux_clks[] = {
	MUX(CLK_MOUT_PLL_SHARED0, "mout_pll_shared0", mout_pll_shared0_p,
	    CLK_CON_MUX_MUX_PLL_SHARED0, 0, 1),
	MUX(CLK_MOUT_PLL_SHARED1, "mout_pll_shared1", mout_pll_shared1_p,
	    CLK_CON_MUX_MUX_PLL_SHARED1, 0, 1),
	MUX(CLK_MOUT_CMU_FSYS1_BUS, "mout_cmu_fsys1_bus", mout_cmu_fsys1_bus_p,
	    CLK_CON_MUX_MUX_CLKCMU_FSYS1_BUS, 0, 2),
	MUX(CLK_MOUT_CMU_FSYS1_UFS_EMBD, "mout_cmu_fsys1_ufs_embd",
	    mout_cmu_fsys1_ufs_embd_p, CLK_CON_MUX_MUX_CLKCMU_FSYS1_UFS_EMBD,
	    0, 2),
	MUX(CLK_MOUT_CMU_PERIC0_BUS, "mout_cmu_peric0_bus",
	    mout_cmu_peric0_bus_p, CLK_CON_MUX_MUX_CLKCMU_PERIC0_BUS, 0, 1),
	MUX(CLK_MOUT_CMU_PERIC0_IP, "mout_cmu_peric0_ip",
	    mout_cmu_peric0_bus_p, CLK_CON_MUX_MUX_CLKCMU_PERIC0_IP, 0, 1),
};

static const struct samsung_div_clock top_div_clks[] = {
	DIV(CLK_DOUT_PLL_SHARED0_DIV2, "dout_pll_shared0_div2",
	    "mout_pll_shared0", CLK_CON_DIV_PLL_SHARED0_DIV2, 0, 1),
	DIV(CLK_DOUT_PLL_SHARED0_DIV4, "dout_pll_shared0_div4",
	    "dout_pll_shared0_div2", CLK_CON_DIV_PLL_SHARED0_DIV4, 0, 1),
	DIV(CLK_DOUT_PLL_SHARED2_DIV2, "dout_pll_shared2_div2",
	    "fout_pll_shared2", CLK_CON_DIV_PLL_SHARED2_DIV2, 0, 1),
	DIV(CLK_DOUT_PLL_SHARED3_DIV2, "dout_pll_shared3_div2",
	    "fout_pll_shared3", CLK_CON_DIV_PLL_SHARED3_DIV2, 0, 1),
	DIV(CLK_DOUT_PLL_SHARED4_DIV2, "dout_pll_shared4_div2",
	    "fout_pll_shared4", CLK_CON_DIV_PLL_SHARED4_DIV2, 0, 1),
	DIV(CLK_DOUT_CMU_FSYS1_UFS_EMBD, "dout_cmu_fsys1_ufs_embd",
	    "gout_cmu_fsys1_ufs_embd", CLK_CON_DIV_CLKCMU_FSYS1_UFS_EMBD, 0, 3),
	DIV(CLK_DOUT_CMU_PERIC0_BUS, "dout_cmu_peric0_bus",
	    "gout_cmu_peric0_bus", CLK_CON_DIV_CLKCMU_PERIC0_BUS, 0, 4),
	DIV(CLK_DOUT_CMU_PERIC0_IP, "dout_cmu_peric0_ip",
	    "gout_cmu_peric0_ip", CLK_CON_DIV_CLKCMU_PERIC0_IP, 0, 4),
};

static const struct samsung_gate_clock top_gate_clks[] = {
	GATE(CLK_GOUT_CMU_FSYS1_BUS, "gout_cmu_fsys1_bus", "mout_cmu_fsys1_bus",
	     CLK_CON_GAT_CLKCMU_FSYS1_BUS, 21, CLK_IS_CRITICAL, 0),
	GATE(CLK_GOUT_CMU_FSYS1_UFS_EMBD, "gout_cmu_fsys1_ufs_embd",
	     "mout_cmu_fsys1_ufs_embd", CLK_CON_GAT_GATE_CLKCMU_FSYS1_UFS_EMBD,
	     21, CLK_IS_CRITICAL, 0),
	GATE(CLK_GOUT_CMU_PERIC0_BUS, "gout_cmu_peric0_bus",
	     "mout_cmu_peric0_bus", CLK_CON_GAT_GATE_CLKCMU_PERIC0_BUS, 21,
	     CLK_IS_CRITICAL, 0),
	GATE(CLK_GOUT_CMU_PERIC0_IP, "gout_cmu_peric0_ip", "mout_cmu_peric0_ip",
	     CLK_CON_GAT_GATE_CLKCMU_PERIC0_IP, 21, CLK_IS_CRITICAL, 0),
};

static const struct samsung_clk_group top_cmu_clks[] = {
	{ S_CLK_PLL, top_pll_clks, ARRAY_SIZE(top_pll_clks) },
	{ S_CLK_MUX, top_mux_clks, ARRAY_SIZE(top_mux_clks) },
	{ S_CLK_DIV, top_div_clks, ARRAY_SIZE(top_div_clks) },
	{ S_CLK_GATE, top_gate_clks, ARRAY_SIZE(top_gate_clks) },
};

static int exynos9820_cmu_top_probe(struct udevice *dev)
{
	return samsung_cmu_register_one(dev, CMU_TOP, top_cmu_clks,
					ARRAY_SIZE(top_cmu_clks));
}

static const struct udevice_id exynos9820_cmu_top_ids[] = {
	{ .compatible = "samsung,exynos9820-cmu-top" },
	{ }
};

SAMSUNG_CLK_OPS(exynos9820_cmu_top, CMU_TOP);

U_BOOT_DRIVER(exynos9820_cmu_top) = {
	.name		= "exynos9820-cmu-top",
	.id		= UCLASS_CLK,
	.of_match	= exynos9820_cmu_top_ids,
	.ops		= &exynos9820_cmu_top_clk_ops,
	.probe		= exynos9820_cmu_top_probe,
	.flags		= DM_FLAG_PRE_RELOC,
};

/* ---- CMU_PERIC0 (0x10400000) --------------------------------------------- */

#define PLL_CON0_MUX_CLKCMU_PERIC0_BUS_USER	0x0100
#define PLL_CON0_MUX_CLKCMU_PERIC0_UART_DBG	0x0120
#define CLK_CON_DIV_DIV_CLK_PERIC0_UART_DBG	0x1800
#define CLK_CON_GAT_UART_DBG_IPCLK		0x205c
#define CLK_CON_GAT_UART_DBG_PCLK		0x2060

PNAME(mout_peric0_bus_user_p)	= { OSCCLK, "dout_cmu_peric0_bus" };
PNAME(mout_peric0_uart_dbg_p)	= { OSCCLK, "dout_cmu_peric0_ip" };

static const struct samsung_mux_clock peric0_mux_clks[] = {
	MUX(CLK_MOUT_PERIC0_BUS_USER, "mout_peric0_bus_user",
	    mout_peric0_bus_user_p, PLL_CON0_MUX_CLKCMU_PERIC0_BUS_USER, 4, 1),
	MUX(CLK_MOUT_PERIC0_UART_DBG, "mout_peric0_uart_dbg",
	    mout_peric0_uart_dbg_p, PLL_CON0_MUX_CLKCMU_PERIC0_UART_DBG, 4, 1),
};

static const struct samsung_div_clock peric0_div_clks[] = {
	DIV_F(CLK_DOUT_PERIC0_UART_DBG, "dout_peric0_uart_dbg",
	      "mout_peric0_uart_dbg", CLK_CON_DIV_DIV_CLK_PERIC0_UART_DBG, 0, 4,
	      CLK_SET_RATE_PARENT, 0),
};

static const struct samsung_gate_clock peric0_gate_clks[] = {
	GATE(CLK_GOUT_PERIC0_UART_DBG_IPCLK, "gout_peric0_uart_dbg_ipclk",
	     "dout_peric0_uart_dbg", CLK_CON_GAT_UART_DBG_IPCLK, 21,
	     CLK_SET_RATE_PARENT, 0),
	GATE(CLK_GOUT_PERIC0_UART_DBG_PCLK, "gout_peric0_uart_dbg_pclk",
	     "mout_peric0_bus_user", CLK_CON_GAT_UART_DBG_PCLK, 21, 0, 0),
};

static const struct samsung_clk_group peric0_cmu_clks[] = {
	{ S_CLK_MUX, peric0_mux_clks, ARRAY_SIZE(peric0_mux_clks) },
	{ S_CLK_DIV, peric0_div_clks, ARRAY_SIZE(peric0_div_clks) },
	{ S_CLK_GATE, peric0_gate_clks, ARRAY_SIZE(peric0_gate_clks) },
};

static int exynos9820_cmu_peric0_probe(struct udevice *dev)
{
	return samsung_register_cmu(dev, CMU_PERIC0, peric0_cmu_clks,
				    exynos9820_cmu_top);
}

static const struct udevice_id exynos9820_cmu_peric0_ids[] = {
	{ .compatible = "samsung,exynos9820-cmu-peric0" },
	{ }
};

SAMSUNG_CLK_OPS(exynos9820_cmu_peric0, CMU_PERIC0);

U_BOOT_DRIVER(exynos9820_cmu_peric0) = {
	.name		= "exynos9820-cmu-peric0",
	.id		= UCLASS_CLK,
	.of_match	= exynos9820_cmu_peric0_ids,
	.ops		= &exynos9820_cmu_peric0_clk_ops,
	.probe		= exynos9820_cmu_peric0_probe,
	.flags		= DM_FLAG_PRE_RELOC,
};

/* ---- CMU_FSYS1 (0x13c00000) ---------------------------------------------- */

#define PLL_CON0_MUX_CLKCMU_FSYS1_BUS_USER	0x0100
#define PLL_CON0_MUX_CLKCMU_FSYS1_UFS_EMBD_USER	0x0180
#define PLL_CON3_PLL_MMC			0x01ac
#define CLK_CON_MUX_MUX_CLK_FSYS1_BUS		0x1000
#define CLK_CON_DIV_DIV_CLK_FSYS1_BUS		0x1800
#define CLK_CON_GAT_UFS_EMBD_I_ACLK		0x2094
#define CLK_CON_GAT_UFS_EMBD_I_CLK_UNIPRO	0x2098
#define CLK_CON_GAT_UFS_EMBD_I_FMP_CLK		0x209c

static const struct samsung_pll_clock fsys1_pll_clks[] = {
	PLL(pll_0831x, CLK_FOUT_PLL_MMC, "fout_pll_mmc", OSCCLK,
	    PLL_CON3_PLL_MMC),
};

PNAME(mout_fsys1_bus_user_p)	= { OSCCLK, "gout_cmu_fsys1_bus" };
PNAME(mout_fsys1_bus_p)		= { "mout_fsys1_bus_user", "fout_pll_mmc" };
PNAME(mout_fsys1_ufs_embd_user_p) = { OSCCLK, "dout_cmu_fsys1_ufs_embd" };

static const struct samsung_mux_clock fsys1_mux_clks[] = {
	MUX(CLK_MOUT_FSYS1_BUS_USER, "mout_fsys1_bus_user",
	    mout_fsys1_bus_user_p, PLL_CON0_MUX_CLKCMU_FSYS1_BUS_USER, 4, 1),
	MUX(CLK_MOUT_FSYS1_BUS, "mout_fsys1_bus", mout_fsys1_bus_p,
	    CLK_CON_MUX_MUX_CLK_FSYS1_BUS, 0, 1),
	MUX(CLK_MOUT_FSYS1_UFS_EMBD_USER, "mout_fsys1_ufs_embd_user",
	    mout_fsys1_ufs_embd_user_p,
	    PLL_CON0_MUX_CLKCMU_FSYS1_UFS_EMBD_USER, 4, 1),
};

static const struct samsung_div_clock fsys1_div_clks[] = {
	DIV(CLK_DOUT_FSYS1_BUS, "dout_fsys1_bus", "mout_fsys1_bus",
	    CLK_CON_DIV_DIV_CLK_FSYS1_BUS, 0, 4),
};

/*
 * The three clocks the UFS host needs: the bus clock it is driven by, the
 * UniPro link clock, and the clock of the inline encryption block, which sits
 * in the same power island and is gated separately.
 */
static const struct samsung_gate_clock fsys1_gate_clks[] = {
	GATE(CLK_GOUT_FSYS1_UFS_EMBD_I_ACLK, "gout_fsys1_ufs_embd_i_aclk",
	     "dout_fsys1_bus", CLK_CON_GAT_UFS_EMBD_I_ACLK, 21, 0, 0),
	GATE(CLK_GOUT_FSYS1_UFS_EMBD_I_CLK_UNIPRO,
	     "gout_fsys1_ufs_embd_i_clk_unipro", "mout_fsys1_ufs_embd_user",
	     CLK_CON_GAT_UFS_EMBD_I_CLK_UNIPRO, 21, 0, 0),
	GATE(CLK_GOUT_FSYS1_UFS_EMBD_I_FMP_CLK, "gout_fsys1_ufs_embd_i_fmp_clk",
	     "dout_fsys1_bus", CLK_CON_GAT_UFS_EMBD_I_FMP_CLK, 21, 0, 0),
};

static const struct samsung_clk_group fsys1_cmu_clks[] = {
	{ S_CLK_PLL, fsys1_pll_clks, ARRAY_SIZE(fsys1_pll_clks) },
	{ S_CLK_MUX, fsys1_mux_clks, ARRAY_SIZE(fsys1_mux_clks) },
	{ S_CLK_DIV, fsys1_div_clks, ARRAY_SIZE(fsys1_div_clks) },
	{ S_CLK_GATE, fsys1_gate_clks, ARRAY_SIZE(fsys1_gate_clks) },
};

static int exynos9820_cmu_fsys1_probe(struct udevice *dev)
{
	return samsung_register_cmu(dev, CMU_FSYS1, fsys1_cmu_clks,
				    exynos9820_cmu_top);
}

static const struct udevice_id exynos9820_cmu_fsys1_ids[] = {
	{ .compatible = "samsung,exynos9820-cmu-fsys1" },
	{ }
};

SAMSUNG_CLK_OPS(exynos9820_cmu_fsys1, CMU_FSYS1);

U_BOOT_DRIVER(exynos9820_cmu_fsys1) = {
	.name		= "exynos9820-cmu-fsys1",
	.id		= UCLASS_CLK,
	.of_match	= exynos9820_cmu_fsys1_ids,
	.ops		= &exynos9820_cmu_fsys1_clk_ops,
	.probe		= exynos9820_cmu_fsys1_probe,
	.flags		= DM_FLAG_PRE_RELOC,
};
