// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (c) 2026 Artur Szafraniec <ganggg111@gmail.com>
 *
 * The reboot mode kept in a register of a system controller, which is where a
 * system on chip with no other scratch space that survives a reset leaves the
 * word saying where the next boot should go.  An operating system writes it
 * and asks for a reset; the boot loader reads it and obeys.
 *
 * The binding is the one Linux documents as syscon-reboot-mode: the node is a
 * child of the controller and has no register window of its own, "offset"
 * names the register inside the controller, an optional "mask" says which bits
 * of it belong to the mode, and every "mode-<name>" property gives the value
 * that stands for <name>.  Reading, matching and clearing are the uclass's
 * work; all this driver owes it is a way in and out of that register.
 */

#include <dm.h>
#include <dm/device_compat.h>
#include <linux/err.h>
#include <reboot-mode/reboot-mode.h>
#include <regmap.h>
#include <syscon.h>

struct syscon_reboot_mode_priv {
	struct regmap *map;
	u32 offset;
	u32 mask;
};

static int syscon_reboot_mode_get(struct udevice *dev, u32 *mode)
{
	struct syscon_reboot_mode_priv *priv = dev_get_priv(dev);
	int ret;

	ret = regmap_read(priv->map, priv->offset, mode);
	if (ret)
		return ret;

	/*
	 * Only the bits the tree claims are the mode.  Whatever else shares
	 * the register belongs to someone else and must not reach the
	 * comparison against the values from the tree.
	 */
	*mode &= priv->mask;

	return 0;
}

static int syscon_reboot_mode_set(struct udevice *dev, u32 mode)
{
	struct syscon_reboot_mode_priv *priv = dev_get_priv(dev);

	return regmap_update_bits(priv->map, priv->offset, priv->mask, mode);
}

static int syscon_reboot_mode_probe(struct udevice *dev)
{
	struct syscon_reboot_mode_priv *priv = dev_get_priv(dev);

	/*
	 * The controller is the parent and can be nothing else: this node
	 * carries no reg of its own, so the only window it can reach is the
	 * one it sits inside.
	 */
	priv->map = syscon_node_to_regmap(dev_ofnode(dev->parent));
	if (IS_ERR(priv->map)) {
		dev_dbg(dev, "the parent is not a system controller\n");
		return PTR_ERR(priv->map);
	}

	if (dev_read_u32(dev, "offset", &priv->offset)) {
		dev_dbg(dev, "no offset given\n");
		return -EINVAL;
	}

	/* Without a mask the whole word is the mode. */
	priv->mask = dev_read_u32_default(dev, "mask", ~0U);

	return 0;
}

static const struct reboot_mode_ops syscon_reboot_mode_ops = {
	.get = syscon_reboot_mode_get,
	.set = syscon_reboot_mode_set,
};

static const struct udevice_id syscon_reboot_mode_ids[] = {
	{ .compatible = "syscon-reboot-mode" },
	{ }
};

U_BOOT_DRIVER(syscon_reboot_mode) = {
	.name = "syscon-reboot-mode",
	.id = UCLASS_REBOOT_MODE,
	.of_match = syscon_reboot_mode_ids,
	.probe = syscon_reboot_mode_probe,
	.priv_auto = sizeof(struct syscon_reboot_mode_priv),
	.ops = &syscon_reboot_mode_ops,
};
