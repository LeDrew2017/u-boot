// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Exynos Generic Board Source (for mobile devices)
 *
 * Copyright (c) 2025 Kaustabh Chakraborty <kauschluss@disroot.org>
 */

#include <asm/armv8/mmu.h>
#include <asm/io.h>
#include <blk.h>
#include <bootflow.h>
#include <ctype.h>
#include <dm/ofnode.h>
#include <efi.h>
#include <efi_loader.h>
#include <env.h>
#include <errno.h>
#include <init.h>
#include <linux/sizes.h>
#include <lmb.h>
#include <part.h>
#include <stdbool.h>
#include <string.h>

DECLARE_GLOBAL_DATA_PTR;

#define lmb_alloc(size, addr) \
	lmb_alloc_mem(LMB_MEM_ALLOC_ANY, SZ_2M, addr, size, LMB_NONE)

struct efi_fw_image fw_images[] = {
	{
		.fw_name = u"UBOOT_BOOT_PARTITION",
		.image_index = 1,
	},
};

struct efi_capsule_update_info update_info = {
	.dfu_string = NULL,
	.images = fw_images,
	.num_images = ARRAY_SIZE(fw_images),
};

/*
 * The memory mapping includes all DRAM banks, along with the
 * peripheral block, and a sentinel at the end. This is filled in
 * dynamically.
 */
static struct mm_region exynos_mem_map[CONFIG_NR_DRAM_BANKS + 2] = {
	{
		/* Peripheral MMIO block */
		.virt = 0x10000000UL,
		.phys = 0x10000000UL,
		.size = 0x10000000UL,
		.attrs = PTE_BLOCK_MEMTYPE(MT_DEVICE_NGNRNE) |
			 PTE_BLOCK_NON_SHARE | PTE_BLOCK_PXN | PTE_BLOCK_UXN,
	},
};

struct mm_region *mem_map = exynos_mem_map;

static const char *exynos_prev_bl_get_bootargs(void)
{
	void *prev_bl_fdt_base = (void *)get_prev_bl_fdt_addr();
	int chosen_node_offset, ret;
	const struct fdt_property *bootargs_prop;

	ret = fdt_check_header(prev_bl_fdt_base);
	if (ret < 0) {
		log_err("%s: FDT is invalid (FDT_ERR %d)\n", __func__, ret);
		return NULL;
	}

	ret = fdt_path_offset(prev_bl_fdt_base, "/chosen");
	chosen_node_offset = ret;
	if (ret < 0) {
		log_err("%s: /chosen node not found (FDT_ERR %d)\n", __func__,
			ret);
		return NULL;
	}

	bootargs_prop = fdt_get_property(prev_bl_fdt_base, chosen_node_offset,
					 "bootargs", &ret);
	if (!bootargs_prop) {
		log_err("%s: /chosen/bootargs property not found (FDT_ERR %d)\n",
			__func__, ret);
		return NULL;
	}

	return bootargs_prop->data;
}

static void exynos_parse_dram_banks(const void *fdt_base)
{
	u64 mem_addr, mem_size = 0;
	u32 na, ns, i;
	int index = 1;
	int offset;

	if (fdt_check_header(fdt_base) < 0)
		return;

	/* #address-cells and #size-cells as defined in the fdt root. */
	na = fdt_address_cells(fdt_base, 0);
	ns = fdt_size_cells(fdt_base, 0);

	fdt_for_each_subnode(offset, fdt_base, 0) {
		if (strncmp(fdt_get_name(fdt_base, offset, NULL), "memory", 6))
			continue;

		for (i = 0; ; i++) {
			if (index > CONFIG_NR_DRAM_BANKS)
				break;

			mem_addr = fdtdec_get_addr_size_fixed(fdt_base, offset,
							      "reg", i, na, ns,
							      &mem_size, false);
			if (mem_addr == FDT_ADDR_T_NONE)
				break;

			if (!mem_size)
				continue;

			mem_map[index].phys = mem_addr;
			mem_map[index].virt = mem_addr;
			mem_map[index].size = mem_size;
			mem_map[index].attrs = PTE_BLOCK_MEMTYPE(MT_NORMAL) |
					       PTE_BLOCK_INNER_SHARE;
			index++;
		}
	}
}

static void exynos_env_setup(void)
{
	const char *bootargs = exynos_prev_bl_get_bootargs();
	const char *dev_compatible, *soc_compatible;
	char *ptr;
	char buf[128];
	int nr_compatibles;
	int offset;
	int ret;

	if (bootargs) {
		/* Read the cmdline property which stores the serial number. */
		ret = cmdline_get_arg(bootargs, "androidboot.serialno", &offset);
		if (ret > 0) {
			strlcpy(buf, bootargs + offset, ret);
			env_set("serial#", buf);
		}
	}

	nr_compatibles = ofnode_read_string_count(ofnode_root(), "compatible");
	if (nr_compatibles < 2) {
		log_warning("%s: expected 2 or more compatible strings\n",
			    __func__);
		return;
	}

	ret = ofnode_read_string_index(ofnode_root(), "compatible",
				       nr_compatibles - 1, &soc_compatible);
	if (ret) {
		log_warning("%s: failed to read SoC compatible\n",
			    __func__);
		return;
	}

	ret = ofnode_read_string_index(ofnode_root(), "compatible", 0,
				       &dev_compatible);
	if (ret) {
		log_warning("%s: failed to read device compatible\n",
			    __func__);
		return;
	}

	/* <manufacturer>,<soc> => platform = <soc> */
	ptr = strchr(soc_compatible, ',');
	if (ptr)
		soc_compatible = ptr + 1;
	env_set("platform", soc_compatible);

	/* <manufacturer>,<codename> => board = <manufacturer>-<codename> */
	strlcpy(buf, dev_compatible, sizeof(buf) - 1);
	ptr = strchr(buf, ',');
	if (ptr)
		*ptr = '-';
	env_set("board", buf);

	/*
	 * NOTE: Board name usually goes as <manufacturer>-<codename>, but
	 * upstream device trees for Exynos SoCs are <soc>-<codename>.
	 * Extraction of <codename> from the board name is required.
	 */
	ptr = strchr(dev_compatible, ',');
	if (ptr)
		dev_compatible = ptr + 1;

	/* EFI booting requires the path to correct DTB, specify it here. */
	snprintf(buf, sizeof(buf), "exynos/%s-%s.dtb", soc_compatible,
		 dev_compatible);
	env_set("fdtfile", buf);
}

/*
 * Where this phone keeps its storage.  Most of the family boots from eMMC, but
 * the newer ones have UFS instead, which the block layer reaches over SCSI, so
 * both are tried in turn rather than one being assumed.
 */
static struct blk_desc *exynos_get_boot_blk(const char **ifname, int devnum)
{
	static const char * const ifnames[] = { "mmc", "scsi" };
	struct blk_desc *desc;
	int i;

	for (i = 0; i < ARRAY_SIZE(ifnames); i++) {
		desc = blk_get_dev(ifnames[i], devnum);
		if (desc) {
			*ifname = ifnames[i];
			return desc;
		}
	}

	return NULL;
}

static int exynos_blk_env_setup(void)
{
	const char *blk_ifname;
	int blk_dev = 0;
	struct blk_desc *blk_desc;
	struct disk_partition info = {0};
	unsigned long largest_part_start = 0, largest_part_size = 0;
	static char dfu_string[32];
	int i;

	blk_desc = exynos_get_boot_blk(&blk_ifname, blk_dev);
	if (!blk_desc) {
		log_err("%s: no block device to boot from\n", __func__);
		return -ENODEV;
	}

	for (i = 1; i < CONFIG_EFI_PARTITION_ENTRIES_NUMBERS; i++) {
		if (part_get_info(blk_desc, i, &info))
			continue;

		if (!update_info.dfu_string &&
		    !strncasecmp(info.name, "boot", strlen("boot"))) {
			snprintf(dfu_string, sizeof(dfu_string),
				 "%s %d=u-boot.bin part %d %d", blk_ifname,
				 blk_dev, blk_dev, i);
			update_info.dfu_string = dfu_string;
		}

		if (info.start > largest_part_size) {
			largest_part_start = info.start;
			largest_part_size = info.size;
		}
	}

	if (largest_part_size) {
		env_set("blkmap_blk_ifname", blk_ifname);
		env_set_ulong("blkmap_blk_dev", blk_dev);
		env_set_ulong("blkmap_blk_nr", largest_part_start);
		env_set_hex("blkmap_size_r", largest_part_size);
	} else {
		log_warning("%s: no qualified partition for blkmap, skipping\n",
			    __func__);
	}

	return 0;
}

/*
 * Fastboot is optional here: a phone whose storage this board cannot
 * flash still has to boot, so the whole of it compiles away rather than
 * holding the configuration hostage.
 */
#if CONFIG_IS_ENABLED(FASTBOOT)
static int exynos_fastboot_setup(void)
{
	struct blk_desc *blk_dev;
	struct disk_partition info = {0};
	char buf[128];
	phys_addr_t addr;
	int offset, i, j;

	/* Allocate and define buffer address for fastboot interface. */
	if (lmb_alloc(CONFIG_FASTBOOT_BUF_SIZE, &addr)) {
		log_err("%s: failed to allocate fastboot buffer\n", __func__);
		return -ENOMEM;
	}
	env_set_hex("fastboot_addr_r", addr);

	/*
	 * Flashing over fastboot goes to eMMC, so a phone that has none gets
	 * fastboot without it rather than no boot at all.
	 */
	blk_dev = blk_get_dev("mmc", CONFIG_FASTBOOT_FLASH_MMC_DEV);
	if (!blk_dev) {
		log_warning("%s: no mmc device, fastboot cannot flash\n",
			    __func__);
		return 0;
	}

	strcpy(buf, "fastboot_partition_alias_");
	offset = strlen(buf);

	for (i = 1; i < CONFIG_EFI_PARTITION_ENTRIES_NUMBERS; i++) {
		if (part_get_info(blk_dev, i, &info))
			continue;

		/*
		 * The partition name must be lowercase (stored in buf[]),
		 * as is expected in all fastboot partitions ...
		 */
		strlcpy(buf + offset, info.name, sizeof(buf) - offset);
		for (j = offset; buf[j]; j++)
			buf[j] = tolower(buf[j]);
		if (!strcmp(buf + offset, info.name))
			continue;
		/*
		 * ... However, if that isn't the case, a fastboot
		 * partition alias must be defined to establish it.
		 */
		env_set(buf, info.name);
	}

	return 0;
}
#else
static int exynos_fastboot_setup(void)
{
	return 0;
}
#endif

int board_fdt_blob_setup(void **fdtp)
{
	/* If internal FDT is not available, use the external FDT instead. */
	if (fdt_check_header(*fdtp))
		*fdtp = (void *)get_prev_bl_fdt_addr();

	return 0;
}

int timer_init(void)
{
	ofnode timer_node;

	/*
	 * In a lot of Exynos devices, the previous bootloader does not
	 * set CNTFRQ_EL0 properly. However, the timer node in
	 * devicetree has the correct frequency, use that instead.
	 */
	timer_node = ofnode_by_compatible(ofnode_null(), "arm,armv8-timer");
	gd->arch.timer_rate_hz = ofnode_read_u32_default(timer_node,
							 "clock-frequency", 0);

	return 0;
}

/*
 * A sign of life, put on the screen before anything else has run.
 *
 * Two things are going on here, and both are for the same reason: on a phone
 * there is nowhere else for a boot loader to say that it got as far as running
 * at all.  There is no serial port to plug into, and whether the console comes
 * up depends on clocks, drivers and a device tree that may all be wrong.  So a
 * band of colour is painted along the bottom of the screen from the earliest
 * hook there is, before relocation, before any driver and before the console.
 * If the band shows and no text follows, the boot loader started and something
 * later hung; if nothing shows at all, it never ran or the screen is not where
 * this thinks it is.  Those two used to look exactly alike.
 *
 * The band goes at the bottom because the console starts writing at the top,
 * so the two do not overwrite each other and can be read together.
 *
 * Before any of that the display controller has to be told to push what is in
 * the framebuffer out to the panel.  The panel of these phones is a command
 * mode one: it shows a picture when it is triggered, and by the time a boot
 * loader runs nothing is triggering it any more, so whatever is written to the
 * framebuffer stays invisible and the screen keeps the picture it came up
 * with.  The register is this SoC's DECON_HW_SW_TRIG_CONTROL, and the address
 * of the controller comes out of the device tree, so nothing at all happens on
 * a board whose tree has no such controller.  The value written to it is the
 * one uniLoader hands the sibling phone of this family.
 *
 * UNVERIFIED: none of this has been tried on hardware.
 */
#define EXYNOS_DECON_HW_SW_TRIG_CONTROL		0x70
#define EXYNOS_DECON_SW_TRIG_ON			0x1281
#define EXYNOS_SIGN_OF_LIFE_ROWS		128
#define EXYNOS_SIGN_OF_LIFE_COLOUR		0xffff00ff	/* opaque magenta */

static void exynos_show_sign_of_life(const void *fdt)
{
	u32 height, stride, rows, *pixel;
	fdt_addr_t base;
	fdt_size_t size;
	int node, parent;
	u64 offset;
	u32 i, words;

	node = fdt_node_offset_by_compatible(fdt, -1, "samsung,exynos9820-decon");
	if (node >= 0) {
		parent = fdt_parent_offset(fdt, node);
		base = fdtdec_get_addr_size_auto_parent(fdt, parent, node, "reg",
							0, NULL, false);
		if (base != FDT_ADDR_T_NONE)
			writel(EXYNOS_DECON_SW_TRIG_ON,
			       (void __iomem *)(uintptr_t)base +
			       EXYNOS_DECON_HW_SW_TRIG_CONTROL);
	}

	node = fdt_node_offset_by_compatible(fdt, -1, "simple-framebuffer");
	if (node < 0)
		return;

	parent = fdt_parent_offset(fdt, node);
	base = fdtdec_get_addr_size_auto_parent(fdt, parent, node, "reg", 0,
						&size, false);
	if (base == FDT_ADDR_T_NONE)
		return;

	height = fdtdec_get_int(fdt, node, "height", 0);
	stride = fdtdec_get_int(fdt, node, "stride", 0);
	if (!height || !stride || stride % sizeof(*pixel))
		return;

	/* Do not write past what the tree says is there. */
	if ((u64)stride * height > size)
		return;

	rows = EXYNOS_SIGN_OF_LIFE_ROWS;
	if (height < rows)
		rows = height;
	offset = (u64)stride * (height - rows);
	words = rows * (stride / sizeof(*pixel));

	pixel = (u32 *)(uintptr_t)(base + offset);
	for (i = 0; i < words; i++)
		pixel[i] = EXYNOS_SIGN_OF_LIFE_COLOUR;
}

int board_early_init_f(void)
{
	exynos_show_sign_of_life(gd->fdt_blob);
	exynos_parse_dram_banks(gd->fdt_blob);

	return 0;
}

int dram_init(void)
{
	unsigned int i;

	/* Select the largest RAM bank for U-Boot. */
	for (i = 0; i < CONFIG_NR_DRAM_BANKS; i++) {
		if (gd->ram_size < mem_map[i + 1].size) {
			gd->ram_base = mem_map[i + 1].phys;
			gd->ram_size = mem_map[i + 1].size;
		}
	}

	return 0;
}

int dram_init_banksize(void)
{
	unsigned int i;

	for (i = 0; i < CONFIG_NR_DRAM_BANKS; i++) {
		gd->dram[i].start = mem_map[i + 1].phys;
		gd->dram[i].size = mem_map[i + 1].size;
	}

	return 0;
}

int board_init(void)
{
	return 0;
}

int misc_init_r(void)
{
	int ret;

	exynos_env_setup();

	ret = exynos_blk_env_setup();
	if (ret)
		return ret;

	return exynos_fastboot_setup();
}
