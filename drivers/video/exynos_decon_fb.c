// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (c) 2026 Artur Szafraniec <ganggg111@gmail.com>
 *
 * The screen these phones come up with, and the one thing that has to happen
 * for anything written to it to be seen.
 *
 * Whatever ran before leaves a picture on the panel and the framebuffer behind
 * it in memory, and describes both in the device tree the same way it
 * describes them to Linux. Reading that description is all the setting up
 * there is here: none of the display pipeline is programmed, and none of it
 * has to be, because it is already running.
 *
 * The panel is a command mode one, though. It holds the last frame it was
 * given and takes a new one only when the display controller is told to send
 * it, and nothing is telling it that by the time a boot loader runs. So
 * whatever is written to the framebuffer stays invisible and the screen keeps
 * the picture it came up with. Handing the controller its trigger on every
 * sync is what this driver is for, and it is why the generic
 * simple-framebuffer driver is not enough on this family: that one is for a
 * panel which refreshes itself.
 *
 * The register is this SoC's DECON_HW_SW_TRIG_CONTROL and the value is the one
 * uniLoader hands the sibling phone of this family,
 * board/samsung/board-beyond1lte.c of that project.
 */

#include <dm.h>
#include <exynos_decon_fb.h>
#include <dm/uclass-internal.h>
#include <linux/delay.h>
#include <log.h>
#include <video.h>
#include <asm/io.h>
#include <time.h>
#include <asm/system.h>
#include <dm/ofnode.h>
#include <linux/kernel.h>
#include <linux/sizes.h>
#include <linux/string.h>

#define EXYNOS_DECON_HW_SW_TRIG_CONTROL		0x70
#define EXYNOS_DECON_SW_TRIG_ON			0x1281
#define EXYNOS_DECON_GLOBAL_CONTROL		0x00
#define EXYNOS_DECON_IDLE_STATUS		BIT(5)
#define EXYNOS_DECON_HW_TRIG_MASK		BIT(4)

/*
 * The panel cannot take frames faster than it draws them, and the video uclass
 * calls the sync hook on every write to the screen as well as from a cyclic
 * every CONFIG_VIDEO_SYNC_CYCLIC_MS. Asking for more frames than the link
 * carries only makes everything wait, which is felt as a menu that answers a
 * keypress late.
 */
#define EXYNOS_DECON_MIN_FRAME_MS	16	/* about 60 per second */

struct exynos_decon_fb_priv {
	void __iomem *decon;
	ulong last_trigger;
	u32 found_trig;		/* the trigger control as the boot loader before left it */
	bool handed_over;
};

static int exynos_decon_fb_sync(struct udevice *dev)
{
	struct exynos_decon_fb_priv *priv = dev_get_priv(dev);

	if (!priv->decon || priv->handed_over)
		return 0;

	if (priv->last_trigger &&
	    get_timer(priv->last_trigger) < EXYNOS_DECON_MIN_FRAME_MS)
		return 0;

	writel(EXYNOS_DECON_SW_TRIG_ON,
	       priv->decon + EXYNOS_DECON_HW_SW_TRIG_CONTROL);
	priv->last_trigger = get_timer(0);

	return 0;
}

static int exynos_decon_fb_probe(struct udevice *dev)
{
	struct exynos_decon_fb_priv *priv = dev_get_priv(dev);
	struct video_uc_plat *plat = dev_get_uclass_plat(dev);
	struct video_priv *uc_priv = dev_get_uclass_priv(dev);
	struct ofnode_phandle_args args;
	const char *format;
	fdt_addr_t base, decon;
	fdt_size_t size;
	u32 width, height, stride;
	int ret;

	base = dev_read_addr_size(dev, &size);
	if (base == FDT_ADDR_T_NONE) {
		log_err("no framebuffer address\n");
		return -EINVAL;
	}

	plat->base = base;
	plat->size = size;

	/* The framebuffer is not part of what the board maps for itself. */
	if (IS_ENABLED(CONFIG_ARM64))
		mmu_map_region((phys_addr_t)plat->base,
			       (phys_addr_t)ALIGN(plat->size, SZ_4K), false);

	video_set_flush_dcache(dev, true);

	ret = dev_read_u32(dev, "width", &width);
	ret = ret ?: dev_read_u32(dev, "height", &height);
	if (ret || !width || !height) {
		log_err("no width or height\n");
		return ret ?: -EINVAL;
	}

	uc_priv->xsize = width;
	uc_priv->ysize = height;

	if (!dev_read_u32(dev, "stride", &stride) && stride)
		uc_priv->line_length = stride;

	format = dev_read_string(dev, "format");
	if (!format) {
		log_err("no format\n");
		return -EINVAL;
	}

	if (!strcmp(format, "a8r8g8b8") || !strcmp(format, "x8r8g8b8")) {
		uc_priv->bpix = VIDEO_BPP32;
		uc_priv->format = VIDEO_X8R8G8B8;
	} else if (!strcmp(format, "a8b8g8r8") ||
		   !strcmp(format, "x8b8g8r8")) {
		uc_priv->bpix = VIDEO_BPP32;
		uc_priv->format = VIDEO_X8B8G8R8;
	} else {
		log_err("format %s is not one this panel is left in\n", format);
		return -EINVAL;
	}

	/*
	 * Without the controller there is still a picture, only a still one:
	 * the console would be written and never sent. That is worth saying
	 * rather than failing over, because everything else here works.
	 */
	ret = dev_read_phandle_with_args(dev, "samsung,decon", NULL, 0, 0,
					 &args);
	if (ret) {
		log_warning("no display controller, the screen will not update\n");
		return 0;
	}

	decon = ofnode_get_addr(args.node);
	if (decon == FDT_ADDR_T_NONE) {
		log_warning("display controller has no address\n");
		return 0;
	}

	priv->decon = (void __iomem *)(uintptr_t)decon;
	priv->found_trig = readl(priv->decon + EXYNOS_DECON_HW_SW_TRIG_CONTROL);

	return 0;
}

/*
 * Hand the controller on with its tearing-effect trigger masked and the last
 * frame sent, as the mainline handover driver for this SoC does before every
 * command it gives the panel (decon_trig_idle). A command mode panel cannot
 * answer a read while the controller pushes a frame down the same link, and
 * the vendor kernel reads the panel id before its own DECON driver masks the
 * trigger: with frames still going, that read fails and the wrong panel
 * profile is loaded. The panel keeps showing the last frame meanwhile.
 *
 * Returns the microseconds until the controller was idle, -ETIMEDOUT if it
 * was not idle within 50 ms, or -ENODEV if there is no controller.
 */
int exynos_decon_fb_hand_over(void)
{
	struct exynos_decon_fb_priv *priv;
	struct udevice *dev;
	int us;

	if (uclass_find_first_device(UCLASS_VIDEO, &dev) || !dev ||
	    !device_active(dev) ||
	    dev->driver != DM_DRIVER_GET(exynos_decon_fb))
		return -ENODEV;

	priv = dev_get_priv(dev);
	if (!priv->decon)
		return -ENODEV;

	priv->handed_over = true;
	writel(priv->found_trig | EXYNOS_DECON_HW_TRIG_MASK,
	       priv->decon + EXYNOS_DECON_HW_SW_TRIG_CONTROL);

	for (us = 0; us < 50000; us++) {
		if (readl(priv->decon + EXYNOS_DECON_GLOBAL_CONTROL) &
		    EXYNOS_DECON_IDLE_STATUS)
			return us;
		udelay(1);
	}

	return -ETIMEDOUT;
}

static const struct video_ops exynos_decon_fb_ops = {
	.video_sync	= exynos_decon_fb_sync,
};

static const struct udevice_id exynos_decon_fb_ids[] = {
	{ .compatible = "samsung,exynos9820-fb" },
	{ }
};

U_BOOT_DRIVER(exynos_decon_fb) = {
	.name		= "exynos_decon_fb",
	.id		= UCLASS_VIDEO,
	.of_match	= exynos_decon_fb_ids,
	.ops		= &exynos_decon_fb_ops,
	.probe		= exynos_decon_fb_probe,
	.priv_auto	= sizeof(struct exynos_decon_fb_priv),
};
