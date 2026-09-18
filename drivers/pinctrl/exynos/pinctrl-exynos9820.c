// SPDX-License-Identifier: GPL-2.0+
/*
 * Exynos9820 pinctrl driver.
 *
 * Copyright (c) 2026 Artur Szafraniec <ganggg111@gmail.com>
 *
 * The bank layout is the one this project already established for the Linux
 * driver (drivers/pinctrl/samsung/pinctrl-exynos-arm64.c in our series): eight
 * pin controllers, sixty two banks.  Only the geometry is reused here, because
 * that is what the hardware dictates; U-Boot needs neither the external
 * interrupt offsets nor the suspend hooks the kernel driver carries.
 */

#include <dm.h>
#include <errno.h>
#include <asm/io.h>
#include <dm/pinctrl.h>
#include <dm/root.h>
#include <fdtdec.h>
#include <asm/arch/pinmux.h>
#include "pinctrl-exynos.h"

static const struct pinctrl_ops exynos9820_pinctrl_ops = {
	.set_state	= exynos_pinctrl_set_state
};

/* pin banks of exynos9820 pin-controller PERIC0 (0x10430000) */
static const struct samsung_pin_bank_data exynos9820_pin_banks_peric0[] = {
	EXYNOS_PIN_BANK(8, 0x000, "gpp0"),
	EXYNOS_PIN_BANK(8, 0x020, "gpp1"),
	EXYNOS_PIN_BANK(8, 0x040, "gpp2"),
	EXYNOS_PIN_BANK(5, 0x060, "gpp3"),
	EXYNOS_PIN_BANK(8, 0x080, "gpg0"),
	EXYNOS_PIN_BANK(8, 0x0a0, "gpg1"),
	EXYNOS_PIN_BANK(7, 0x0c0, "gpg2"),
	EXYNOS_PIN_BANK(4, 0x0e0, "gpg4"),
};

/* pin banks of exynos9820 pin-controller PERIC1 (0x10830000) */
static const struct samsung_pin_bank_data exynos9820_pin_banks_peric1[] = {
	EXYNOS_PIN_BANK(8, 0x000, "gpp4"),
	EXYNOS_PIN_BANK(8, 0x020, "gpp5"),
	EXYNOS_PIN_BANK(4, 0x040, "gpp6"),
	EXYNOS_PIN_BANK(8, 0x060, "gpc0"),
	EXYNOS_PIN_BANK(8, 0x080, "gpc1"),
	EXYNOS_PIN_BANK(4, 0x0a0, "gpd0"),
	EXYNOS_PIN_BANK(7, 0x0c0, "gpg3"),
	EXYNOS_PIN_BANK(8, 0x0e0, "gph0"),
	EXYNOS_PIN_BANK(5, 0x100, "gph1"),
};

/* pin banks of exynos9820 pin-controller FSYS0 (0x13030000) */
static const struct samsung_pin_bank_data exynos9820_pin_banks_fsys0[] = {
	EXYNOS_PIN_BANK(6, 0x000, "gpf0"),
};

/*
 * pin banks of exynos9820 pin-controller FSYS1 (0x13c40000).
 * This is the block the UFS lines live behind, so it is the one that has to be
 * right before storage can be read.
 */
static const struct samsung_pin_bank_data exynos9820_pin_banks_fsys1[] = {
	EXYNOS_PIN_BANK(6, 0x000, "gpf1"),
	EXYNOS_PIN_BANK(3, 0x020, "gpf2"),
	EXYNOS_PIN_BANK(3, 0x040, "gpf3"),
};

/* pin banks of exynos9820 pin-controller VTS (0x15580000) */
static const struct samsung_pin_bank_data exynos9820_pin_banks_vts[] = {
	EXYNOS_PIN_BANK(4, 0x000, "gpv0"),
};

/* pin banks of exynos9820 pin-controller ALIVE (0x15850000) */
static const struct samsung_pin_bank_data exynos9820_pin_banks_alive[] = {
	EXYNOS_PIN_BANK(8, 0x000, "gpa0"),
	EXYNOS_PIN_BANK(8, 0x020, "gpa1"),
	EXYNOS_PIN_BANK(8, 0x040, "gpa2"),
	EXYNOS_PIN_BANK(8, 0x060, "gpa3"),
	EXYNOS_PIN_BANK(2, 0x080, "gpa4"),
	EXYNOS_PIN_BANK(7, 0x0a0, "gpq0"),
	EXYNOS_PIN_BANK(6, 0x0c0, "etc0"),
};

/*
 * pin banks of exynos9820 pin-controller CMGP (0x15c30000).
 * Thirty two banks of a single pin each, evenly spaced by 0x20.
 */
static const struct samsung_pin_bank_data exynos9820_pin_banks_cmgp[] = {
	EXYNOS_PIN_BANK(1, 0x000, "gpm0"),
	EXYNOS_PIN_BANK(1, 0x020, "gpm1"),
	EXYNOS_PIN_BANK(1, 0x040, "gpm2"),
	EXYNOS_PIN_BANK(1, 0x060, "gpm3"),
	EXYNOS_PIN_BANK(1, 0x080, "gpm4"),
	EXYNOS_PIN_BANK(1, 0x0a0, "gpm5"),
	EXYNOS_PIN_BANK(1, 0x0c0, "gpm6"),
	EXYNOS_PIN_BANK(1, 0x0e0, "gpm7"),
	EXYNOS_PIN_BANK(1, 0x100, "gpm8"),
	EXYNOS_PIN_BANK(1, 0x120, "gpm9"),
	EXYNOS_PIN_BANK(1, 0x140, "gpm10"),
	EXYNOS_PIN_BANK(1, 0x160, "gpm11"),
	EXYNOS_PIN_BANK(1, 0x180, "gpm12"),
	EXYNOS_PIN_BANK(1, 0x1a0, "gpm13"),
	EXYNOS_PIN_BANK(1, 0x1c0, "gpm14"),
	EXYNOS_PIN_BANK(1, 0x1e0, "gpm15"),
	EXYNOS_PIN_BANK(1, 0x200, "gpm16"),
	EXYNOS_PIN_BANK(1, 0x220, "gpm17"),
	EXYNOS_PIN_BANK(1, 0x240, "gpm18"),
	EXYNOS_PIN_BANK(1, 0x260, "gpm19"),
	EXYNOS_PIN_BANK(1, 0x280, "gpm20"),
	EXYNOS_PIN_BANK(1, 0x2a0, "gpm21"),
	EXYNOS_PIN_BANK(1, 0x2c0, "gpm22"),
	EXYNOS_PIN_BANK(1, 0x2e0, "gpm23"),
	EXYNOS_PIN_BANK(1, 0x300, "gpm24"),
	EXYNOS_PIN_BANK(1, 0x320, "gpm25"),
	EXYNOS_PIN_BANK(1, 0x340, "gpm26"),
	EXYNOS_PIN_BANK(1, 0x360, "gpm27"),
	EXYNOS_PIN_BANK(1, 0x380, "gpm28"),
	EXYNOS_PIN_BANK(1, 0x3a0, "gpm29"),
	EXYNOS_PIN_BANK(1, 0x3c0, "gpm30"),
	EXYNOS_PIN_BANK(1, 0x3e0, "gpm31"),
};

/* pin banks of exynos9820 pin-controller AUD (0x18c60000) */
static const struct samsung_pin_bank_data exynos9820_pin_banks_aud[] = {
	EXYNOS_PIN_BANK(5, 0x000, "gpb0"),
	EXYNOS_PIN_BANK(8, 0x020, "gpb1"),
	EXYNOS_PIN_BANK(4, 0x040, "gpb2"),
};

/*
 * The entry a controller gets is picked by dev_seq(), and for nodes that have
 * an alias that is the alias number, so this array has to be in the order the
 * aliases give.  Our board tree numbers them alphabetically, pinctrl0 = ALIVE
 * through pinctrl7 = VTS, which is what the kernel tree for this SoC does as
 * well, so that is the order below.  It is worth stating because the two
 * orders that suggest themselves, the order the nodes appear in and the order
 * of their addresses, are both different, and picking either would hand every
 * controller another one's bank table without a word in the log.
 */
static const struct samsung_pin_ctrl exynos9820_pin_ctrl[] = {
	{
		/* pin-controller instance 0 ALIVE data */
		.pin_banks	= exynos9820_pin_banks_alive,
		.nr_banks	= ARRAY_SIZE(exynos9820_pin_banks_alive),
	}, {
		/* pin-controller instance 1 AUD data */
		.pin_banks	= exynos9820_pin_banks_aud,
		.nr_banks	= ARRAY_SIZE(exynos9820_pin_banks_aud),
	}, {
		/* pin-controller instance 2 CMGP data */
		.pin_banks	= exynos9820_pin_banks_cmgp,
		.nr_banks	= ARRAY_SIZE(exynos9820_pin_banks_cmgp),
	}, {
		/* pin-controller instance 3 FSYS0 data */
		.pin_banks	= exynos9820_pin_banks_fsys0,
		.nr_banks	= ARRAY_SIZE(exynos9820_pin_banks_fsys0),
	}, {
		/* pin-controller instance 4 FSYS1 data */
		.pin_banks	= exynos9820_pin_banks_fsys1,
		.nr_banks	= ARRAY_SIZE(exynos9820_pin_banks_fsys1),
	}, {
		/* pin-controller instance 5 PERIC0 data */
		.pin_banks	= exynos9820_pin_banks_peric0,
		.nr_banks	= ARRAY_SIZE(exynos9820_pin_banks_peric0),
	}, {
		/* pin-controller instance 6 PERIC1 data */
		.pin_banks	= exynos9820_pin_banks_peric1,
		.nr_banks	= ARRAY_SIZE(exynos9820_pin_banks_peric1),
	}, {
		/* pin-controller instance 7 VTS data */
		.pin_banks	= exynos9820_pin_banks_vts,
		.nr_banks	= ARRAY_SIZE(exynos9820_pin_banks_vts),
	},
	{/* list terminator */}
};



static const struct udevice_id exynos9820_pinctrl_ids[] = {
	{ .compatible = "samsung,exynos9820-pinctrl",
		.data = (ulong)exynos9820_pin_ctrl },
	{ }
};

U_BOOT_DRIVER(pinctrl_exynos9820) = {
	.name		= "pinctrl_exynos9820",
	.id		= UCLASS_PINCTRL,
	.of_match	= exynos9820_pinctrl_ids,
	.priv_auto	= sizeof(struct exynos_pinctrl_priv),
	.ops		= &exynos9820_pinctrl_ops,
	.probe		= exynos_pinctrl_probe,
	.bind		= exynos_pinctrl_bind,
};
