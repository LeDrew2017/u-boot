// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Exynos Generic Board Source (for mobile devices)
 *
 * Copyright (c) 2025 Kaustabh Chakraborty <kauschluss@disroot.org>
 */

#include <timestamp.h>
#include <asm/armv8/mmu.h>
#include <asm/io.h>
#include <bcb.h>
#include <blk.h>
#include <charset.h>
#include <bootflow.h>
#include <clk.h>
#include <cpu_func.h>
#include <ctype.h>
#include <cyclic.h>
#include <dm.h>
#include <dm/ofnode.h>
#include <efi.h>
#include <efi_loader.h>
#include <exynos_decon_fb.h>
#include <exynos_usbdrd_phy.h>
#include <env.h>
#include <errno.h>
#include <fastboot.h>
#include <fdtdec.h>
#include <init.h>
#include <linux/err.h>
#include <linux/libfdt.h>
#include <linux/sizes.h>
#include <lmb.h>
#include <part.h>
#include <reboot-mode/reboot-mode.h>
#include <scsi.h>
#include <stdbool.h>
#include <video_console.h>
#include <string.h>

DECLARE_GLOBAL_DATA_PTR;


/* How many times the ceiling may be lowered before the tree is wrong. */
#define EXYNOS_RESERVED_PASSES	8

#define lmb_alloc(size, addr) \
	lmb_alloc_mem(LMB_MEM_ALLOC_ANY, SZ_2M, addr, size, LMB_NONE)

/*
 * The highest address this loader may end on, given how much room it needs.
 *
 * Stopping at 4 GiB is not enough by itself.  This phone reserves several
 * windows just under that line, and the loader relocates itself, its heap and
 * its stack downwards from wherever it is told to stop, so with the stop at
 * the line it lands on top of them.  One of those windows is the one the
 * kernel logs its last words into, which is the whole point of that window:
 * a reset is supposed to leave it behind for the next boot to read.
 *
 * Measured, and this is how the hole was found: with the stop at 4 GiB a
 * deliberate kernel panic left /sys/fs/pstore empty after the reboot, and the
 * fastboot buffer, which is handed the highest free memory below the line,
 * came back at 0xeee00000, so the loader had already taken everything above
 * that, some 144 MiB reaching well into the reserved windows.
 *
 * So every window the tree reserves is walked, and the stop is pulled down
 * below any of them that the loader would otherwise reach.  Pulling it down
 * can uncover another one, hence the loop; it ends because each pass either
 * lowers the stop or finishes.
 */
static phys_addr_t exynos_ram_top_below_reserved(phys_addr_t top,
						 phys_size_t needed)
{
	const void *fdt = gd->fdt_blob;
	int parent, node, pass;

	if (!fdt)
		return top;

	parent = fdt_path_offset(fdt, "/reserved-memory");
	if (parent < 0)
		return top;

	for (pass = 0; pass < EXYNOS_RESERVED_PASSES; pass++) {
		phys_addr_t was = top;

		fdt_for_each_subnode(node, fdt, parent) {
			fdt_size_t size;
			fdt_addr_t start;

			start = fdtdec_get_addr_size_auto_parent(fdt, parent,
								 node, "reg", 0,
								 &size, false);
			if (start == FDT_ADDR_T_NONE || !size)
				continue;

			/* Does what the loader would take reach this window? */
			if (start < top && start + size > top - needed)
				top = start;
		}

		if (top == was)
			break;
	}

	return top;
}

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

	/* The device's name for people (the menu header), e.g. "Samsung Galaxy S10+ (SM-G975F)" */
	if (!ofnode_read_string_index(ofnode_root(), "model", 0, &dev_compatible))
		env_set("model", dev_compatible);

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

	/*
	 * Nothing has scanned the SCSI bus by the time this runs.  The MMC
	 * bus is scanned on the way here, but a SCSI bus is only ever scanned
	 * by the command of that name, and what is looked up below is the
	 * list of block devices that a scan is what creates.  On a phone
	 * whose storage hangs off UFS that would mean never finding it at
	 * all, so the scan is done here.
	 */
	if (IS_ENABLED(CONFIG_SCSI))
		scsi_scan(false);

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

	/*
	 * Allocate and define buffer address for fastboot interface.
	 *
	 * The ceiling is not decoration: this SoC drives USB through a
	 * controller that addresses 32 bits, which is the same reason
	 * board_get_usable_ram_top() stops at 4 GiB.  Asking for any memory
	 * at all hands back the top of the highest bank, which on a phone
	 * with 8 GiB sits above that line, and every transfer then has an
	 * address the controller cannot reach.
	 */
	addr = exynos_ram_top_below_reserved(SZ_4G,
					     CONFIG_FASTBOOT_BUF_SIZE);
	if (lmb_alloc_mem(LMB_MEM_ALLOC_MAX, SZ_2M, &addr,
			  CONFIG_FASTBOOT_BUF_SIZE, LMB_NONE)) {
		log_err("%s: failed to allocate fastboot buffer\n", __func__);
		return -ENOMEM;
	}
	env_set_hex("fastboot_addr_r", addr);
	log_info("%s: fastboot buffer at %pa\n", __func__, &addr);

	/*
	 * Flashing goes to whatever the configuration names.  A phone with
	 * UFS rather than eMMC has its storage behind the SCSI interface,
	 * so the block backend is the one that reaches it; boards with a
	 * card keep the eMMC backend.  Either way a phone whose device is
	 * not there gets fastboot without flashing rather than no boot at
	 * all.
	 */
#if CONFIG_IS_ENABLED(FASTBOOT_FLASH_BLOCK)
	blk_dev = blk_get_dev(CONFIG_FASTBOOT_FLASH_BLOCK_INTERFACE_NAME,
			      CONFIG_FASTBOOT_FLASH_BLOCK_DEVICE_ID);
#elif CONFIG_IS_ENABLED(FASTBOOT_FLASH_MMC)
	blk_dev = blk_get_dev("mmc", CONFIG_FASTBOOT_FLASH_MMC_DEV);
#else
	blk_dev = NULL;
#endif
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
 * The framebuffer the first stage left behind.
 *
 * Two things on this board draw into it without going through the video
 * uclass: the bands below, which have to work before the driver model
 * exists, and the ring further down, which has to be small enough to run
 * from schedule().  Both write into the buffer the device tree describes as
 * a simple framebuffer, the one the first stage filled with the vendor
 * picture and the one the display controller reads, so both find it here.
 */
struct exynos_fb {
	u8 *base;
	u32 width;
	u32 height;
	u32 stride;
};

static int exynos_fb_get(struct exynos_fb *fb)
{
	fdt_addr_t base;
	fdt_size_t size;
	ofnode node;

	node = ofnode_by_compatible(ofnode_null(), "simple-framebuffer");
	if (!ofnode_valid(node))
		return -ENODEV;

	base = ofnode_get_addr_size_index_notrans(node, 0, &size);
	if (base == FDT_ADDR_T_NONE)
		return -ENODEV;

	fb->width = ofnode_read_u32_default(node, "width", 0);
	fb->height = ofnode_read_u32_default(node, "height", 0);
	fb->stride = ofnode_read_u32_default(node, "stride", 0);
	if (!fb->width || !fb->height || !fb->stride ||
	    fb->stride % sizeof(u32))
		return -EINVAL;

	/* Do not write past what the tree says is there. */
	if ((u64)fb->stride * fb->height > size)
		return -EINVAL;

	fb->base = (u8 *)(uintptr_t)base;

	return 0;
}

/*
 * Hand the panel what is in the framebuffer.
 *
 * The panel of these phones is a command mode one: it shows a picture when
 * it is triggered, and by the time a boot loader runs nothing is triggering
 * it any more, so whatever is written to the framebuffer stays invisible and
 * the screen keeps the picture it came up with.  That is why everything
 * which draws outside the video uclass has to come here afterwards.  The
 * controller's address comes out of the device tree, so nothing at all
 * happens on a board whose tree has no such controller; the register offset
 * and the value are constants, and the value is the one uniLoader hands the
 * sibling phone of this family.
 */
#define EXYNOS_DECON_HW_SW_TRIG_CONTROL		0x70
#define EXYNOS_DECON_SW_TRIG_ON			0x1281

static void exynos_decon_trigger(void)
{
	fdt_addr_t base;
	fdt_size_t size;
	ofnode node;

	node = ofnode_by_compatible(ofnode_null(),
				    "samsung,exynos9820-decon");
	if (!ofnode_valid(node))
		return;

	base = ofnode_get_addr_size_index_notrans(node, 0, &size);
	if (base == FDT_ADDR_T_NONE)
		return;

	writel(EXYNOS_DECON_SW_TRIG_ON,
	       (void __iomem *)(uintptr_t)base +
	       EXYNOS_DECON_HW_SW_TRIG_CONTROL);
}

/*
 * Marks of life, painted on the screen as the start up gets on.
 *
 * On a phone there is nowhere else for a boot loader to say how far it got.
 * There is no serial port to plug into, and whether the console comes up at
 * all depends on clocks, drivers and a device tree that may every one of them
 * be wrong.  So each of four points of the start up paints its own band of
 * colour, stacked up from the bottom of the screen, and what is on the screen
 * when it stops is a map of how far it came:
 *
 *	nothing		it never ran, or the screen is not where this thinks
 *	magenta		it entered the image and could read the device tree
 *	and cyan	the memory, the relocation and the driver model
 *	and yellow	the tables the console is built on
 *	and green	the console itself, and the command line behind it
 *
 * The bands go at the bottom because the console starts writing at the top,
 * so the two can be read together rather than over each other.
 *
 * All of this is for bringing a phone up and none of it for a phone that
 * boots: a picture its owner is meant to look at is no place for four bands
 * of debugging.  So it is left out of the build unless the port is being
 * worked on, and board/samsung/exynos-mobile/debug-exynos9820.config is what
 * puts it back.
 */
#define EXYNOS_MARK_ROWS			64

enum exynos_mark_stage {
	EXYNOS_MARK_ENTERED,	/* before the memory, before relocation  */
	EXYNOS_MARK_DRIVERS,	/* memory, relocation, the driver model  */
	EXYNOS_MARK_STDIO,	/* the tables the console is built on    */
	EXYNOS_MARK_CONSOLE,	/* the console, and the command line     */
	EXYNOS_MARK_COUNT,
};

static const u32 exynos_mark_colour[EXYNOS_MARK_COUNT] = {
	0xffff00ff,	/* magenta */
	0xff00ffff,	/* cyan    */
	0xffffff00,	/* yellow  */
	0xff00ff00,	/* green   */
};

static void exynos_mark(enum exynos_mark_stage stage)
{
	struct exynos_fb fb;
	u32 rows = EXYNOS_MARK_ROWS;
	u32 *pixel, i, words;

	if (!IS_ENABLED(CONFIG_EXYNOS_MOBILE_BOOT_MARKS))
		return;

	if (stage >= EXYNOS_MARK_COUNT)
		return;

	if (exynos_fb_get(&fb))
		return;

	if (fb.height < rows * (stage + 1))
		return;

	pixel = (u32 *)(fb.base + (u64)fb.stride *
			(fb.height - rows * (stage + 1)));
	words = rows * (fb.stride / sizeof(*pixel));

	for (i = 0; i < words; i++)
		pixel[i] = exynos_mark_colour[stage];

	/*
	 * Past the point where the caches come on this is mapped as ordinary
	 * memory, so without this the pixels would sit in the cache, where
	 * the display controller, which reads the memory itself, would never
	 * see them.  Every band but the first is painted after that point.
	 */
	flush_dcache_range((ulong)pixel, (ulong)(pixel + words));

	exynos_decon_trigger();
}

/*
 * A ring turning on the panel while the loader reads a system off the flash.
 *
 * Between the first stage handing over and the kernel painting its own
 * picture this phone spends over ten seconds reading, and for all of it the
 * screen holds one unchanging picture, because the panel only takes a frame
 * when it is handed one.  A phone that looks dead for ten seconds is a phone
 * whose owner reaches for the power key, so it says instead that something
 * is going on: a dim ring with a brighter arc travelling around it, in the
 * green of the system being loaded.
 *
 * The ring is laid out as overlapping discs along a circle, which keeps the
 * whole of it to a table and integer multiplication: no angle has to be
 * taken an arctangent of, and no pixel outside a disc is ever touched.  What
 * is around the ring is left as it was, so the picture underneath stays.
 *
 * It is driven from the cyclic framework, which U-Boot runs out of
 * schedule(), and the EFI layer calls that on every block it reads
 * (lib/efi_loader/efi_disk.c, efi_disk_rw_blocks).  The ring therefore turns
 * exactly while the reading it reports on is going on, and stands still when
 * nothing is happening, which is the truth rather than an animation.  A
 * cyclic function running longer than CONFIG_CYCLIC_MAX_CPU_TIME_US is
 * dropped with a warning, so a step writes only the discs, flushes only the
 * rows they sit in, and hands the panel a single trigger.
 *
 * Whatever puts text on the panel has to stop it first, or the ring is drawn
 * over the text; that is what "spinner off" is for, and the environment runs
 * it wherever the panel is taken over.
 */
#define EXYNOS_SPIN_STEPS	128	/* discs around the ring          */
#define EXYNOS_SPIN_ARC		36	/* discs in the travelling arc    */
#define EXYNOS_SPIN_RADIUS	144	/* pixels, centre to disc centre  */
#define EXYNOS_SPIN_DISC	8	/* pixels, radius of one disc     */
#define EXYNOS_SPIN_ADVANCE	4	/* discs the arc moves in a step  */
#define EXYNOS_SPIN_PERIOD_US	60000
#define EXYNOS_SPIN_SCALE	1024

/* Where each disc sits on the unit circle, from twelve o'clock clockwise. */
static const s16 exynos_spin_at[EXYNOS_SPIN_STEPS][2] = {
	{     0, -1024 }, {    50, -1023 }, {   100, -1019 }, {   150, -1013 },
	{   200, -1004 }, {   249,  -993 }, {   297,  -980 }, {   345,  -964 },
	{   392,  -946 }, {   438,  -926 }, {   483,  -903 }, {   526,  -878 },
	{   569,  -851 }, {   610,  -822 }, {   650,  -792 }, {   688,  -759 },
	{   724,  -724 }, {   759,  -688 }, {   792,  -650 }, {   822,  -610 },
	{   851,  -569 }, {   878,  -526 }, {   903,  -483 }, {   926,  -438 },
	{   946,  -392 }, {   964,  -345 }, {   980,  -297 }, {   993,  -249 },
	{  1004,  -200 }, {  1013,  -150 }, {  1019,  -100 }, {  1023,   -50 },
	{  1024,     0 }, {  1023,    50 }, {  1019,   100 }, {  1013,   150 },
	{  1004,   200 }, {   993,   249 }, {   980,   297 }, {   964,   345 },
	{   946,   392 }, {   926,   438 }, {   903,   483 }, {   878,   526 },
	{   851,   569 }, {   822,   610 }, {   792,   650 }, {   759,   688 },
	{   724,   724 }, {   688,   759 }, {   650,   792 }, {   610,   822 },
	{   569,   851 }, {   526,   878 }, {   483,   903 }, {   438,   926 },
	{   392,   946 }, {   345,   964 }, {   297,   980 }, {   249,   993 },
	{   200,  1004 }, {   150,  1013 }, {   100,  1019 }, {    50,  1023 },
	{     0,  1024 }, {   -50,  1023 }, {  -100,  1019 }, {  -150,  1013 },
	{  -200,  1004 }, {  -249,   993 }, {  -297,   980 }, {  -345,   964 },
	{  -392,   946 }, {  -438,   926 }, {  -483,   903 }, {  -526,   878 },
	{  -569,   851 }, {  -610,   822 }, {  -650,   792 }, {  -688,   759 },
	{  -724,   724 }, {  -759,   688 }, {  -792,   650 }, {  -822,   610 },
	{  -851,   569 }, {  -878,   526 }, {  -903,   483 }, {  -926,   438 },
	{  -946,   392 }, {  -964,   345 }, {  -980,   297 }, {  -993,   249 },
	{ -1004,   200 }, { -1013,   150 }, { -1019,   100 }, { -1023,    50 },
	{ -1024,     0 }, { -1023,   -50 }, { -1019,  -100 }, { -1013,  -150 },
	{ -1004,  -200 }, {  -993,  -249 }, {  -980,  -297 }, {  -964,  -345 },
	{  -946,  -392 }, {  -926,  -438 }, {  -903,  -483 }, {  -878,  -526 },
	{  -851,  -569 }, {  -822,  -610 }, {  -792,  -650 }, {  -759,  -688 },
	{  -724,  -724 }, {  -688,  -759 }, {  -650,  -792 }, {  -610,  -822 },
	{  -569,  -851 }, {  -526,  -878 }, {  -483,  -903 }, {  -438,  -926 },
	{  -392,  -946 }, {  -345,  -964 }, {  -297,  -980 }, {  -249,  -993 },
	{  -200, -1004 }, {  -150, -1013 }, {  -100, -1019 }, {   -50, -1023 },
};

/* The green of the system this loader is there to start, and the ring. */
static const u8 exynos_spin_lit[3] = { 0x12, 0xdc, 0x1e };
static const u8 exynos_spin_dim[3] = { 0x12, 0x3a, 0x16 };

static struct cyclic_info exynos_spin_cyclic;
static struct exynos_fb exynos_spin_fb;
static bool exynos_spin_on;
static u32 exynos_spin_head;

static u32 exynos_spin_colour(u32 behind)
{
	u32 colour = 0xff000000;
	int i;

	for (i = 0; i < 3; i++) {
		int lit = exynos_spin_lit[i];
		int dim = exynos_spin_dim[i];
		int part = dim;

		if (behind < EXYNOS_SPIN_ARC)
			part += (lit - dim) * (int)(EXYNOS_SPIN_ARC - behind) /
				EXYNOS_SPIN_ARC;

		colour |= (u32)part << (16 - 8 * i);
	}

	return colour;
}

static void exynos_spin_disc(u32 cx, u32 cy, u32 colour)
{
	const struct exynos_fb *fb = &exynos_spin_fb;
	int dx, dy;

	for (dy = -EXYNOS_SPIN_DISC; dy <= EXYNOS_SPIN_DISC; dy++) {
		u32 *row = (u32 *)(fb->base + (u64)fb->stride * (cy + dy));

		for (dx = -EXYNOS_SPIN_DISC; dx <= EXYNOS_SPIN_DISC; dx++)
			if (dx * dx + dy * dy <=
			    EXYNOS_SPIN_DISC * EXYNOS_SPIN_DISC)
				row[cx + dx] = colour;
	}
}

static void exynos_spin_step(struct cyclic_info *c)
{
	const struct exynos_fb *fb = &exynos_spin_fb;
	u32 cx = fb->width / 2;
	u32 cy = fb->height / 2;
	u32 i, top, bottom;

	for (i = 0; i < EXYNOS_SPIN_STEPS; i++) {
		u32 behind = (exynos_spin_head + EXYNOS_SPIN_STEPS - i) %
			     EXYNOS_SPIN_STEPS;
		int dx = EXYNOS_SPIN_RADIUS * exynos_spin_at[i][0] /
			 EXYNOS_SPIN_SCALE;
		int dy = EXYNOS_SPIN_RADIUS * exynos_spin_at[i][1] /
			 EXYNOS_SPIN_SCALE;

		exynos_spin_disc(cx + dx, cy + dy, exynos_spin_colour(behind));
	}

	top = cy - EXYNOS_SPIN_RADIUS - EXYNOS_SPIN_DISC;
	bottom = cy + EXYNOS_SPIN_RADIUS + EXYNOS_SPIN_DISC + 1;
	flush_dcache_range((ulong)(fb->base + (u64)fb->stride * top),
			   (ulong)(fb->base + (u64)fb->stride * bottom));

	exynos_decon_trigger();

	exynos_spin_head = (exynos_spin_head + EXYNOS_SPIN_ADVANCE) %
			   EXYNOS_SPIN_STEPS;
}

static void exynos_spin_start(void)
{
	u32 reach = EXYNOS_SPIN_RADIUS + EXYNOS_SPIN_DISC;

	if (exynos_spin_on)
		return;

	if (exynos_fb_get(&exynos_spin_fb))
		return;

	/* Half of the ring has to fit above the centre, and half below. */
	if (exynos_spin_fb.width < 2 * reach ||
	    exynos_spin_fb.height < 2 * reach)
		return;

	exynos_spin_head = 0;
	cyclic_register(&exynos_spin_cyclic, exynos_spin_step,
			EXYNOS_SPIN_PERIOD_US, "exynos-spin");
	exynos_spin_on = true;
}

static void exynos_spin_stop(void)
{
	if (!exynos_spin_on)
		return;

	cyclic_unregister(&exynos_spin_cyclic);
	exynos_spin_on = false;
}

static int do_spinner(struct cmd_tbl *cmdtp, int flag, int argc,
		      char *const argv[])
{
	if (argc != 2)
		return CMD_RET_USAGE;

	if (!strcmp(argv[1], "on"))
		exynos_spin_start();
	else if (!strcmp(argv[1], "off"))
		exynos_spin_stop();
	else
		return CMD_RET_USAGE;

	return 0;
}

U_BOOT_CMD(spinner, 2, 1, do_spinner,
	   "turn the ring on the panel",
	   "on   - draw it, and keep it turning\n"
	   "spinner off  - stop it, and leave the panel to what draws next"
);

int board_early_init_f(void)
{
	exynos_mark(EXYNOS_MARK_ENTERED);
	exynos_parse_dram_banks(gd->fdt_blob);

	return 0;
}

/*
 * Keep this loader, and with it its heap, under the four gigabyte line.
 *
 * The storage controller of this phone reaches no further: the vendor driver
 * gives it a thirty two bit addressing mask.  Left to itself U-Boot settles at
 * the top of the highest memory bank, which on this phone is well above that
 * line, and then the controller cannot fetch a transfer descriptor from the
 * memory the loader allocated it.  The link comes up, because that needs no
 * memory at all, and every transfer that follows runs out of time.
 *
 * The third bank of this phone ends exactly on the line, so there is real
 * memory immediately below it and nothing is wasted by stopping here.
 */
phys_addr_t board_get_usable_ram_top(phys_size_t total_size)
{
	/*
	 * What is passed in is the length of the monitor alone, under a
	 * megabyte, and the monitor is not what ends up below the line:
	 * the heap and the stack are reserved after this, downwards from
	 * the same place, and on this board the heap by itself is 128 MiB.
	 * Measured with the line at 4 GiB: the highest free memory under
	 * it began at 0xeee00000, so the loader had taken some 146 MiB.
	 * The margin covers what is reserved besides the heap: the page
	 * tables, the frame buffer and the stack.
	 */
	return exynos_ram_top_below_reserved(SZ_4G, total_size +
					     CONFIG_SYS_MALLOC_LEN + SZ_32M);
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
	exynos_mark(EXYNOS_MARK_DRIVERS);

	return 0;
}

int board_early_init_r(void)
{
	exynos_mark(EXYNOS_MARK_STDIO);

	/*
	 * Here, and not later, because what takes the time is below this
	 * point: the storage controller coming up, the partitions being
	 * scanned and the system being read.  All the ring needs is the
	 * framebuffer the tree describes and a timer, and the initcall
	 * before this one is where the timer starts.
	 */
	exynos_spin_start();

	return 0;
}

/*
 * Where the last reset asked to go.
 *
 * The power management unit of this phone holds a word that outlives a reset,
 * and an operating system writes into it before asking for one: that is what
 * "reboot bootloader" does under Linux.  Reading it here is what puts this
 * loader within reach of a phone nobody is standing next to, because entering
 * fastboot otherwise takes a finger on the volume key.
 *
 * Matching the word against the values the tree names, and clearing the
 * register afterwards, are the uclass's work.  The clearing is not a detail:
 * a word left in place would send every later boot to the same place.
 *
 * Setting bootcmd rather than running fastboot from here is deliberate.  This
 * runs before the main loop, so the command would take it over with the
 * console and the environment only half in service, and nothing would say
 * why.  A bootcmd is also visible: printenv answers where the boot is going.
 */
static void exynos_reboot_mode(void)
{
	struct udevice *dev;
	const char *mode;
	int ret;

	ret = uclass_first_device_err(UCLASS_REBOOT_MODE, &dev);
	if (ret) {
		log_debug("%s: nothing holds a reboot mode (%d)\n",
			  __func__, ret);
		return;
	}

	ret = dm_reboot_mode_update(dev);
	if (ret) {
		log_warning("%s: could not read the reboot mode (%d)\n",
			    __func__, ret);
		return;
	}

	/* Nothing is set when the word matched none of the known values. */
	mode = env_get("reboot-mode");
	if (!mode)
		return;

	log_info("The last reset asked for: %s\n", mode);

	if (!strcmp(mode, "bootloader"))
		env_set("bootcmd", "run fastbootcmd; bootmenu");
}

/*
 * Where the last reset asked to go, the second place to look: the block
 * Android keeps on the misc partition.
 *
 * The word in the power management unit does not reach this loader on this
 * phone, which is measured rather than assumed.  The kernel writes 0x1234567d
 * for "reboot bootloader" into the register the vendor tree calls
 * SEC_DEBUG_PANIC_INFORM; the first stage reads that register before it hands
 * over, knows the value as one of its own and goes to its download mode, and
 * the cable then shows 04e8:685d instead of fastboot.  Every other name that
 * tree carries, download, upload, charging and recovery, belongs to the same
 * stage, so there is none left to borrow.
 *
 * The block on the misc partition it does not touch: the whole megabyte of it
 * reads as zeros on this phone.  So the request comes from there instead, in
 * the shape Android has used for it for years, and one word from a running
 * system is enough to bring the next boot up on the cable.
 */
static void exynos_boot_control_block(void)
{
	char partition[] = "misc";
	char command[32];
	int ret;

	ret = bcb_find_partition_and_load("scsi", 0, partition);
	if (ret) {
		log_debug("%s: no block to read (%d)\n",
			  __func__, ret);
		return;
	}

	ret = bcb_get(BCB_FIELD_COMMAND, command, sizeof(command));
	if (ret) {
		log_debug("%s: the block has no command (%d)\n",
			  __func__, ret);
		return;
	}

	if (!command[0])
		return;

	log_info("The misc partition asks for: %s\n", command);

	if (strcmp(command, "bootonce-bootloader"))
		return;

	/*
	 * Once, as the name of the command says: the field goes back to empty
	 * before the cable is up, or every later reset would come here too.
	 */
	if (bcb_clear(BCB_FIELD_COMMAND) || bcb_store())
		log_warning("%s: the block still asks for fastboot\n",
			    __func__);

	env_set("bootcmd", "run fastbootcmd; bootmenu");
}

int board_late_init(void)
{
	exynos_mark(EXYNOS_MARK_CONSOLE);

	exynos_reboot_mode();
	exynos_boot_control_block();

	return 0;
}

/*
 * The menu this board draws: its own name, what it found, and where it can go,
 * in whichever of four languages is picked.
 *
 * The generic boot menu takes every line it draws from the environment, so all
 * of this is a matter of setting variables: bootmenu_hdr_<n> above the entries,
 * bootmenu_<n> for the entries themselves, bootmenu_ftr_<n> below them.
 *
 * The board draws the frame, header and footer, the same on every screen, and
 * names every item in the chosen language (mb_t_* in the environment).  The
 * items themselves, which systems there are and what each does, are made by
 * the multi-OS script (include/env/samsung/multiboot.env) from those names.
 * Changing language is setting them again and asking for the menu once more.
 *
 * Nothing here mixes languages: a line is either wholly in the chosen one or
 * it is a name, a number or a unit, which are the same everywhere.
 */

enum exynos_lang {
	EXYNOS_LANG_DE,
	EXYNOS_LANG_EN,
	EXYNOS_LANG_ES,
	EXYNOS_LANG_PL,
	EXYNOS_LANG_COUNT,
};

struct exynos_menu_text {
	const char *code;	/* what to write in the environment	*/
	const char *own_name;	/* what the language calls itself	*/
	const char *boot_menu;	/* titles of the two screens		*/
	const char *tools;
	const char *recovery;	/* "ROM 2 Recovery"			*/
	const char *card;	/* "SD card: <entry>"			*/
	const char *scan_card;
	const char *reboot;
	const char *power_off;
	const char *fastboot;
	const char *download;
	const char *uefi_boot;
	const char *uefi_maint;
	const char *storage;
	const char *driver_tree;
	const char *language;
	const char *back;
	const char *keys;
	const char *banks;	/* "%u MB ..." with the count of banks	*/
	const char *no_link;
	const char *unknown;
};

/*
 * In the order each language names itself, which is the order they are offered
 * in: Deutsch, English, Espanol, Polski.
 */
static const struct exynos_menu_text exynos_menu_lang[EXYNOS_LANG_COUNT] = {
	{
		.code = "de", .own_name = "Deutsch",
		.boot_menu = "Startmenü", .tools = "Werkzeuge",
		.recovery = "Recovery", .card = "SD-Karte",
		.scan_card = "SD-Karte einlesen",
		.reboot = "Neustart", .power_off = "Ausschalten",
		.fastboot = "Fastboot-Modus", .download = "Download-Modus",
		.uefi_boot = "UEFI-Bootmanager", .uefi_maint = "UEFI-Wartung",
		.storage = "Speicher-Diagnose", .driver_tree = "Treiberbaum",
		.language = "Sprache", .back = "Zurück",
		.keys = "VOL+/-  bewegen   POWER  wählen",
		.banks = "%u MB in %u Bänken",
		.no_link = "Verbindung fehlt", .unknown = "unbekannt",
	}, {
		.code = "en", .own_name = "English",
		.boot_menu = "Boot menu", .tools = "Tools",
		.recovery = "Recovery", .card = "SD card",
		.scan_card = "Scan SD card",
		.reboot = "Reboot", .power_off = "Power off",
		.fastboot = "Fastboot mode", .download = "Download mode",
		.uefi_boot = "UEFI boot manager", .uefi_maint = "UEFI maintenance",
		.storage = "Storage diagnostics", .driver_tree = "Driver tree",
		.language = "Language", .back = "Back",
		.keys = "VOL+/-  move      POWER  select",
		.banks = "%u MB in %u banks",
		.no_link = "link did not come up", .unknown = "unknown",
	}, {
		.code = "es", .own_name = "Español",
		.boot_menu = "Menú de arranque", .tools = "Herramientas",
		.recovery = "Recovery", .card = "Tarjeta SD",
		.scan_card = "Leer la tarjeta SD",
		.reboot = "Reiniciar", .power_off = "Apagar",
		.fastboot = "Modo Fastboot", .download = "Modo Download",
		.uefi_boot = "Gestor de arranque UEFI",
		.uefi_maint = "Mantenimiento UEFI",
		.storage = "Diagnóstico de disco",
		.driver_tree = "Árbol de controladores",
		.language = "Idioma", .back = "Volver",
		.keys = "VOL+/-  mover     POWER  elegir",
		.banks = "%u MB en %u bancos",
		.no_link = "sin enlace", .unknown = "desconocido",
	}, {
		.code = "pl", .own_name = "Polski",
		.boot_menu = "Menu startowe", .tools = "Narzędzia",
		.recovery = "Recovery", .card = "Karta SD",
		.scan_card = "Odczytaj kartę SD",
		.reboot = "Restart", .power_off = "Wyłącz",
		.fastboot = "Tryb Fastboot", .download = "Tryb Download",
		.uefi_boot = "Menedżer rozruchu UEFI", .uefi_maint = "Obsługa UEFI",
		.storage = "Diagnostyka pamięci",
		.driver_tree = "Drzewo sterowników",
		.language = "Język", .back = "Wstecz",
		.keys = "VOL+/-  ruch      POWER  wybierz",
		.banks = "%u MB w %u bankach",
		.no_link = "łącze nie wstało", .unknown = "nieznany",
	},
};

/*
 * The loader's name at the top of every screen.  The same on every device;
 * a build or a user can set its own in menu_name.
 */
#define EXYNOS_MENU_NAME	"FrEeRuNnEr4EvEr multi-boot"
#define EXYNOS_MENU_MAX_COLS	96

static const struct exynos_menu_text *exynos_menu_chosen(void)
{
	const char *code = env_get("menu_lang");
	int i;

	if (code) {
		for (i = 0; i < EXYNOS_LANG_COUNT; i++) {
			if (!strcmp(code, exynos_menu_lang[i].code))
				return &exynos_menu_lang[i];
		}
	}

	return &exynos_menu_lang[EXYNOS_LANG_EN];
}

/*
 * How wide the console is, in characters. Everything framed below is drawn to
 * that width, so a different panel or font needs no changes here.
 */
static int exynos_menu_cols(void)
{
	struct vidconsole_priv *priv;
	struct udevice *con;

	if (uclass_first_device_err(UCLASS_VIDEO_CONSOLE, &con))
		return 0;

	priv = dev_get_uclass_priv(con);
	if (priv->cols < 24)
		return 0;

	return min_t(int, priv->cols, EXYNOS_MENU_MAX_COLS);
}

/*
 * Length in characters rather than in bytes: the accented letters of three of
 * these languages take more than one byte each, and counting bytes would pull
 * every frame around them out of true. A byte that is not a continuation byte
 * starts a character.
 */
static int exynos_menu_len(const char *s)
{
	int n = 0;

	for (; *s; s++) {
		if ((*s & 0xc0) != 0x80)
			n++;
	}

	return n;
}

static void exynos_menu_var(const char *prefix, int n, const char *value)
{
	char name[24];

	snprintf(name, sizeof(name), "%s_%d", prefix, n);
	env_set(name, value);
}

/* A line of the frame, in the colour the rest of the frame is drawn in. */
static void exynos_menu_rule(const char *prefix, int n, int cols)
{
	char buf[EXYNOS_MENU_MAX_COLS + 16];
	int i, at = 0;

	at += snprintf(buf + at, sizeof(buf) - at, "\033[33m+");
	for (i = 0; i < cols - 2; i++)
		buf[at++] = '-';
	snprintf(buf + at, sizeof(buf) - at, "+\033[0m");
	exynos_menu_var(prefix, n, buf);
}

static void exynos_menu_middle(const char *prefix, int n, int cols,
			       const char *text, const char *colour)
{
	char buf[EXYNOS_MENU_MAX_COLS * 2];
	int len = exynos_menu_len(text);
	int pad = (cols - 2 - len) / 2;


	if (pad < 0)
		pad = 0;

	snprintf(buf, sizeof(buf), "\033[33m|%*s\033[%sm%s\033[0;33m%*s|\033[0m",
		 pad, "", colour, text, cols - 2 - pad - len, "");
	exynos_menu_var(prefix, n, buf);
}

/**
 * exynos_menu_bytes() - how many bytes the first @chars characters take
 *
 * The field is cut to the width of the frame, but the cut has to fall on a
 * character boundary, or a value in a language with accents would be chopped
 * in the middle of one and the rest of the line would be nonsense.
 */
static int exynos_menu_bytes(const char *s, int chars)
{
	int n = 0;

	while (*s && chars) {
		int step = 1;

		while ((s[step] & 0xc0) == 0x80)
			step++;

		s += step;
		n += step;
		chars--;
	}

	return n;
}

static void exynos_menu_field(const char *prefix, int n, int cols,
			      const char *label, const char *value,
			      const char *colour)
{
	char buf[EXYNOS_MENU_MAX_COLS * 2];
	int len = exynos_menu_len(value);
	int room = cols - 10;

	if (len > room)
		len = room;

	snprintf(buf, sizeof(buf), "\033[33m| %-6s \033[%sm%.*s%*s\033[0;33m|\033[0m",
		 label, colour, exynos_menu_bytes(value, len), value,
		 room - len, "");
	exynos_menu_var(prefix, n, buf);
}

/*
 * What the storage probe found, kept from the first time it ran.
 *
 * It is the one expensive thing on this screen: looking for a block device
 * scans the SCSI bus, and on a phone whose link does not come up that is four
 * timeouts. Doing it again every time the menu is rebuilt, which is what
 * changing language does, is felt as a menu that takes seconds to answer.
 */
static struct {
	bool probed;
	bool found;
	char text[40];
} exynos_storage;

static void exynos_storage_probe(void)
{
	const struct blk_desc *blk;
	const char *ifname;

	if (exynos_storage.probed)
		return;

	exynos_storage.probed = true;

	blk = exynos_get_boot_blk(&ifname, 0);
	if (!blk)
		return;

	exynos_storage.found = true;
	snprintf(exynos_storage.text, sizeof(exynos_storage.text),
		 "%s  %llu MB", ifname, ((u64)blk->lba * blk->blksz) >> 20);
}

/**
 * exynos_menu_rate() - write a clock rate out in a form fit to read
 *
 * A rate that is really an error code is shown as the code, because that is
 * the interesting case here: a clock registered before its parent is bound
 * without one, and every rate taken from it afterwards is an error dressed
 * up as a frequency.
 */
/* Past this the number is not a frequency, whatever it claims. */
#define EXYNOS_RATE_CEILING	10000000000UL	/* 10 GHz */

static void exynos_menu_rate(char *buf, size_t len, ulong rate)
{
	/*
	 * A rate that is really an error code does not always look like one.
	 * The value this port kept meeting, 0x7ffffffffffffff7, is -ENODEV
	 * after a divider halved it, which puts it far outside the narrow band
	 * IS_ERR_VALUE looks at.  So anything past what this chip could
	 * plausibly run at counts as no rate at all, and is shown as the raw
	 * number, cut to the thirty two bits the serial driver keeps of it.
	 */
	if (IS_ERR_VALUE(rate) || !rate || rate > EXYNOS_RATE_CEILING)
		snprintf(buf, len, "err %08x", (u32)rate);
	else if (rate >= 1000000)
		snprintf(buf, len, "%lu.%02lu MHz", rate / 1000000,
			 (rate % 1000000) / 10000);
	else if (rate >= 1000)
		snprintf(buf, len, "%lu kHz", rate / 1000);
	else
		snprintf(buf, len, "%lu Hz", rate);
}

/* The rate of a clock this driver registered, found by the name it carries. */
static ulong exynos_clk_rate(const char *name)
{
	struct udevice *dev;
	struct clk *clk;
	int ret;

	ret = uclass_get_device_by_name(UCLASS_CLK, name, &dev);
	if (ret)
		return ret;

	clk = dev_get_uclass_priv(dev);
	if (!clk)
		return -ENODEV;

	return clk_get_rate(clk);
}

/*
 * The rate the console works its divider out from, read the same way the port
 * reads it, so that what is shown is what the port was handed and not a second
 * guess at it.
 */
static ulong exynos_console_rate(void)
{
	struct udevice *dev;
	struct clk clk;
	int ret;

	ret = uclass_first_device_err(UCLASS_SERIAL, &dev);
	if (ret)
		return ret;

	ret = clk_get_by_index(dev, 1, &clk);
	if (ret)
		return ret;

	return clk_get_rate(&clk);
}

static void exynos_menu_hardware(const struct exynos_menu_text *txt, int cols)
{
	struct udevice *con;
	char buf[64];
	char ufs[24];
	char con_rate[24];
	u64 total = 0;
	u32 banks = 0;
	int i;

	/*
	 * Summed rather than taken from gd->ram_size, which is the one region
	 * U-Boot picked to live in, not what the phone has.
	 */
	for (i = 0; i < CONFIG_NR_DRAM_BANKS; i++) {
		if (gd->dram[i].size) {
			total += gd->dram[i].size;
			banks++;
		}
	}

	exynos_menu_field("bootmenu_hdr", 4, cols, "SoC",
			  env_get("platform") ? : txt->unknown, "1;33");

	snprintf(buf, sizeof(buf), txt->banks, (u32)(total >> 20), banks);
	exynos_menu_field("bootmenu_hdr", 5, cols, "DRAM", buf, "1;33");

	if (!uclass_first_device_err(UCLASS_VIDEO_CONSOLE, &con)) {
		struct vidconsole_priv *vc = dev_get_uclass_priv(con);
		struct video_priv *vid = dev_get_uclass_priv(con->parent);

		snprintf(buf, sizeof(buf), "%dx%d  %dx%d", vid->xsize,
			 vid->ysize, vc->cols, vc->rows);
		exynos_menu_field("bootmenu_hdr", 6, cols, "Panel", buf, "1;33");
	}

	exynos_storage_probe();
	if (exynos_storage.found)
		exynos_menu_field("bootmenu_hdr", 7, cols, "UFS",
				  exynos_storage.text, "1;32");
	else
		exynos_menu_field("bootmenu_hdr", 7, cols, "UFS", txt->no_link,
				  "1;31");

	exynos_menu_rate(ufs, sizeof(ufs),
			 exynos_clk_rate("dout_cmu_fsys1_ufs_embd"));
	exynos_menu_field("bootmenu_hdr", 8, cols, "UniPro", ufs, "1;33");

	exynos_menu_rate(con_rate, sizeof(con_rate), exynos_console_rate());
	exynos_menu_field("bootmenu_hdr", 9, cols, "UART", con_rate, "1;33");
}

/* The names the multi-OS script gives its items, in the chosen language. */
static void exynos_menu_texts(const struct exynos_menu_text *txt)
{
	env_set("mb_t_menu", txt->boot_menu);
	env_set("mb_t_tools", txt->tools);
	env_set("mb_t_recovery", txt->recovery);
	env_set("mb_t_card", txt->card);
	env_set("mb_t_scan", txt->scan_card);
	env_set("mb_t_reboot", txt->reboot);
	env_set("mb_t_poweroff", txt->power_off);
	env_set("mb_t_fastboot", txt->fastboot);
	env_set("mb_t_download", txt->download);
	env_set("mb_t_efiboot", txt->uefi_boot);
	env_set("mb_t_eficonfig", txt->uefi_maint);
	env_set("mb_t_storage", txt->storage);
	env_set("mb_t_dm", txt->driver_tree);
	env_set("mb_t_lang", txt->language);
	env_set("mb_t_back", txt->back);
}

enum exynos_menu_page {
	EXYNOS_PAGE_MAIN,
	EXYNOS_PAGE_TOOLS,
	EXYNOS_PAGE_LANG,
};

/**
 * exynos_menu_build() - put the frame of one screen into the environment
 *
 * @page:	which screen: its title, and for the languages its entries too
 *
 * The header names the loader and the phone, then what was found, then the
 * screen; the footer the keys and the build.  It is the same on every screen
 * but for the title, so moving between them does not move the entries.
 */
static void exynos_menu_build(enum exynos_menu_page page)
{
	const struct exynos_menu_text *txt = exynos_menu_chosen();
	char buf[EXYNOS_MENU_MAX_COLS * 2];
	int cols = exynos_menu_cols();
	const char *title;
	int i, n = 0;

	exynos_menu_texts(txt);
	if (!cols)
		return;

	exynos_menu_rule("bootmenu_hdr", 0, cols);
	exynos_menu_middle("bootmenu_hdr", 1, cols,
			   env_get("menu_name") ? : EXYNOS_MENU_NAME, "1;33");
	if (env_get("model"))
		snprintf(buf, sizeof(buf), "%s", env_get("model"));
	else
		snprintf(buf, sizeof(buf), "%s  .  %s",
			 env_get("platform") ? : "", env_get("board") ? : "");
	exynos_menu_middle("bootmenu_hdr", 2, cols, buf, "33");
	exynos_menu_rule("bootmenu_hdr", 3, cols);
	exynos_menu_hardware(txt, cols);
	exynos_menu_rule("bootmenu_hdr", 10, cols);

	title = page == EXYNOS_PAGE_TOOLS ? txt->tools :
		page == EXYNOS_PAGE_LANG ? txt->language : txt->boot_menu;
	exynos_menu_middle("bootmenu_hdr", 11, cols, title, "1;37");
	exynos_menu_rule("bootmenu_hdr", 12, cols);
	exynos_menu_var("bootmenu_hdr", 13, NULL);

	exynos_menu_rule("bootmenu_ftr", 0, cols);
	exynos_menu_middle("bootmenu_ftr", 1, cols, txt->keys, "33");
	/*
	 * When this was built, so that a screen can say which loader it
	 * belongs to.  Without it two builds look the same on the panel
	 * and a report about one can be read as a report about the other,
	 * which has already cost a round of guessing.
	 */
	exynos_menu_middle("bootmenu_ftr", 2, cols,
			   U_BOOT_DATE " " U_BOOT_TIME, "33");
	exynos_menu_rule("bootmenu_ftr", 3, cols);
	exynos_menu_var("bootmenu_ftr", 4, NULL);

	if (page != EXYNOS_PAGE_LANG)
		return;

	/*
	 * The languages, each back to the main screen in itself, and the way
	 * back to Tools.  The script's screens end their own lists; this one
	 * ends its own.
	 */
	for (i = 0; i < EXYNOS_LANG_COUNT; i++) {
		snprintf(buf, sizeof(buf),
			 "%s=setenv menu_lang %s; run mb_menu; bootmenu",
			 exynos_menu_lang[i].own_name, exynos_menu_lang[i].code);
		exynos_menu_var("bootmenu", n++, buf);
	}
	snprintf(buf, sizeof(buf), "%s=run mb_menu_tools; bootmenu", txt->back);
	exynos_menu_var("bootmenu", n++, buf);
	exynos_menu_var("bootmenu", n, NULL);
}

static int do_bmenu(struct cmd_tbl *cmdtp, int flag, int argc,
		    char *const argv[])
{
	enum exynos_menu_page page = EXYNOS_PAGE_MAIN;

	if (argc > 1 && !strcmp(argv[1], "tools"))
		page = EXYNOS_PAGE_TOOLS;
	else if (argc > 1 && !strcmp(argv[1], "lang"))
		page = EXYNOS_PAGE_LANG;
	else if (argc > 1 && strcmp(argv[1], "main"))
		return CMD_RET_USAGE;

	exynos_menu_build(page);

	return 0;
}

U_BOOT_CMD(bmenu, 2, 1, do_bmenu,
	   "draw the frame of the board's boot menu",
	   "[main]  - the frame of the main screen\n"
	   "bmenu tools   - the frame of the Tools screen\n"
	   "bmenu lang    - the list of languages, frame and entries"
);

int misc_init_r(void)
{
	int ret;

	exynos_env_setup();

	/*
	 * A boot loader that cannot find storage should still bring up its
	 * command line: that is the one tool there is for working out why it
	 * could not.  Returning the error here would instead hang the board,
	 * because that is what a failed initcall does.
	 */
	ret = exynos_blk_env_setup();
	if (ret)
		log_warning("%s: carrying on without storage (%d)\n",
				    __func__, ret);

	exynos_menu_build(EXYNOS_PAGE_MAIN);

	return exynos_fastboot_setup();
}

/* --- diagnostyka modemu: kanal zwrotny fastboot oem peek --- */
// SPDX-License-Identifier: GPL-2.0
/*
 * Diagnostyka modemu: odczyt rejestrow z U-Boota i podanie wartosci do PC
 * kanalem zwrotnym fastboota.  Powod: z Linuksa dostep do tych blokow konczy
 * sie "synchronous external abort" (trzy niezalezne bloki, patrz
 * docs/R15-modem.md), a U-Boot chodzi w innym kontekscie - bez zarzadzania
 * energia i bez ioremap.  To jedyny tani sposob, zeby rozstrzygnac, czy blok
 * odpowiada w ogole, czy dopiero po przygotowaniu przez firmware.
 *
 * Polecenie:  fastboot oem peek
 * Odpowiedz:  linie INFO (nazwa, potem wartosc) zakonczone OKAY.
 *
 * Tylko ODCZYT.  Zaden zapis nie jest tu wykonywany.
 */

#define MODEM_AP2CP_CFG		0x15020000
#define MODEM_MCU_IPC		0x15920000
#define MODEM_PMU_CP		0x15860000

struct modem_peek {
	u32 adres;
	u32 offset;
	const char *nazwa;
};

static const struct modem_peek modem_peek_lista[] = {
	/* punkt odniesienia: bramka APM, ktora w Linuksie czytala sie bez bledu */
	{ MODEM_PMU_CP,   0x2018, "CMU_APM gate PMU_ALIVE" },
	/* wyzwalacz rozruchu modemu na tej plycie */
	{ MODEM_AP2CP_CFG, 0x0000, "ap2cp_cfg" },
	/* skrzynka MCU_IPC */
	{ MODEM_MCU_IPC,  0x0000, "MCU_IPC MCUCTLR" },
	{ MODEM_MCU_IPC,  0x0014, "MCU_IPC INTSR0" },
	/* rejestry domeny modemu w PMU */
	{ MODEM_PMU_CP,   0x3000, "PMU CP_CONFIGURATION" },
	{ MODEM_PMU_CP,   0x3004, "PMU CP_STATUS" },
	{ MODEM_PMU_CP,   0x3014, "PMU CP_CTRL_S" },
	{ MODEM_PMU_CP,   0x3024, "PMU CP_IN" },
};

void fastboot_oem_board(char *cmd_parameter, void *data, u32 size, char *response)
{
	char linia[64];
	int i;

	if (!cmd_parameter || strcmp(cmd_parameter, "peek")) {
		fastboot_fail("uzycie: fastboot oem peek", response);
		return;
	}

	fastboot_response(FASTBOOT_MULTIRESPONSE_START, response, NULL);

	for (i = 0; i < ARRAY_SIZE(modem_peek_lista); i++) {
		const struct modem_peek *p = &modem_peek_lista[i];
		void __iomem *mapa;

		snprintf(linia, sizeof(linia), "%s @%x+%x", p->nazwa,
			 p->adres, p->offset);
		fastboot_response("INFO", response, "%s", linia);

		mapa = map_physmem(p->adres, 0x1000, MAP_NOCACHE);
		if (!mapa)
			snprintf(linia, sizeof(linia), "  brak mapowania");
		else
			snprintf(linia, sizeof(linia), "  = 0x%08x",
				 readl(mapa + p->offset));
		fastboot_response("INFO", response, "%s", linia);
	}

	fastboot_okay("koniec odczytu", response);
}

/*
 * Last thing before an OS starts: hand the display and the USB PHY over in the
 * state a kernel that S-Boot would have started expects them in.
 */
void board_quiesce_devices(void)
{
	if (exynos_decon_fb_hand_over() == -ETIMEDOUT)
		log_warning("display controller still busy at hand over\n");

	exynos_usbdrd_phy_give_back();
}
