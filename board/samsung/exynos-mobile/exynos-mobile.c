// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung Exynos Generic Board Source (for mobile devices)
 *
 * Copyright (c) 2025 Kaustabh Chakraborty <kauschluss@disroot.org>
 */

#include <asm/armv8/mmu.h>
#include <asm/io.h>
#include <blk.h>
#include <charset.h>
#include <bootflow.h>
#include <cpu_func.h>
#include <ctype.h>
#include <dm.h>
#include <dm/ofnode.h>
#include <efi.h>
#include <efi_loader.h>
#include <env.h>
#include <errno.h>
#include <init.h>
#include <linux/sizes.h>
#include <lmb.h>
#include <part.h>
#include <scsi.h>
#include <stdbool.h>
#include <video_console.h>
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
 * Before any of it the display controller has to be told to push what is in
 * the framebuffer out to the panel.  The panel of these phones is a command
 * mode one: it shows a picture when it is triggered, and by the time a boot
 * loader runs nothing is triggering it any more, so whatever is written to
 * the framebuffer stays invisible and the screen keeps the picture it came up
 * with.  That is why the trigger is handed over again after every band and
 * not just once.  The controller's address comes out of the device tree, so
 * nothing at all happens on a board whose tree has no such controller; the
 * register offset and the value are constants, and the value is the one
 * uniLoader hands the sibling phone of this family.
 */
#define EXYNOS_DECON_HW_SW_TRIG_CONTROL		0x70
#define EXYNOS_DECON_SW_TRIG_ON			0x1281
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

static void exynos_decon_trigger(const void *fdt)
{
	fdt_addr_t base;
	int node, parent;

	node = fdt_node_offset_by_compatible(fdt, -1,
					     "samsung,exynos9820-decon");
	if (node < 0)
		return;

	parent = fdt_parent_offset(fdt, node);
	base = fdtdec_get_addr_size_auto_parent(fdt, parent, node, "reg", 0,
						NULL, false);
	if (base == FDT_ADDR_T_NONE)
		return;

	writel(EXYNOS_DECON_SW_TRIG_ON,
	       (void __iomem *)(uintptr_t)base +
	       EXYNOS_DECON_HW_SW_TRIG_CONTROL);
}

static void exynos_mark(enum exynos_mark_stage stage)
{
	const void *fdt = gd->fdt_blob;
	u32 height, stride, rows, *pixel;
	fdt_addr_t base;
	fdt_size_t size;
	int node, parent;
	u64 offset;
	u32 i, words;

	if (stage >= EXYNOS_MARK_COUNT)
		return;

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

	rows = EXYNOS_MARK_ROWS;
	if (height < rows * (stage + 1))
		return;

	offset = (u64)stride * (height - rows * (stage + 1));
	words = rows * (stride / sizeof(*pixel));

	pixel = (u32 *)(uintptr_t)(base + offset);
	for (i = 0; i < words; i++)
		pixel[i] = exynos_mark_colour[stage];

	/*
	 * Past the point where the caches come on this is mapped as ordinary
	 * memory, so without this the pixels would sit in the cache, where
	 * the display controller, which reads the memory itself, would never
	 * see them.  Every band but the first is painted after that point.
	 */
	flush_dcache_range((ulong)pixel, (ulong)(pixel + words));

	exynos_decon_trigger(fdt);
}

int board_early_init_f(void)
{
	exynos_mark(EXYNOS_MARK_ENTERED);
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
	exynos_mark(EXYNOS_MARK_DRIVERS);

	return 0;
}

int board_early_init_r(void)
{
	exynos_mark(EXYNOS_MARK_STDIO);

	return 0;
}

int board_late_init(void)
{
	exynos_mark(EXYNOS_MARK_CONSOLE);

	return 0;
}

/*
 * The menu this board draws: its own name, what it found, and where it can go,
 * in whichever of four languages is picked.
 *
 * The generic boot menu takes every line it draws from the environment, so all
 * of this is a matter of setting variables: bootmenu_hdr_<n> above the entries,
 * bootmenu_<n> for the entries themselves, bootmenu_ftr_<n> below them.
 * Changing language is then setting them again and asking for the menu once
 * more, which is what the bmenu command below does.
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
	const char *entry[8];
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
		.entry = { "System starten", "Fastboot-Modus", "UEFI-Wartung",
			   "Neustart", "Ausschalten", "Speicher-Diagnose",
			   "Treiberbaum", "Download-Modus" },
		.language = "Sprache", .back = "Zurück",
		.keys = "VOL+/-  bewegen   POWER  wählen",
		.banks = "%u MB in %u Bänken",
		.no_link = "Verbindung fehlt", .unknown = "unbekannt",
	}, {
		.code = "en", .own_name = "English",
		.entry = { "Continue boot", "Fastboot mode", "UEFI maintenance",
			   "Reboot", "Power off", "Storage diagnostics",
			   "Driver tree", "Download mode" },
		.language = "Language", .back = "Back",
		.keys = "VOL+/-  move      POWER  select",
		.banks = "%u MB in %u banks",
		.no_link = "link did not come up", .unknown = "unknown",
	}, {
		.code = "es", .own_name = "Español",
		.entry = { "Iniciar el sistema", "Modo Fastboot",
			   "Mantenimiento UEFI", "Reiniciar", "Apagar",
			   "Diagnóstico de disco", "Árbol de controladores",
			   "Modo Download" },
		.language = "Idioma", .back = "Volver",
		.keys = "VOL+/-  mover     POWER  elegir",
		.banks = "%u MB en %u bancos",
		.no_link = "sin enlace", .unknown = "desconocido",
	}, {
		.code = "pl", .own_name = "Polski",
		.entry = { "Uruchom system", "Tryb Fastboot", "Obsługa UEFI",
			   "Restart", "Wyłącz", "Diagnostyka pamięci",
			   "Drzewo sterowników", "Tryb Download" },
		.language = "Język", .back = "Wstecz",
		.keys = "VOL+/-  ruch      POWER  wybierz",
		.banks = "%u MB w %u bankach",
		.no_link = "łącze nie wstało", .unknown = "nieznany",
	},
};

/* What each entry does, in the same order, and the same in every language. */
static const char * const exynos_menu_cmd[8] = {
	/*
	 * Each of these ends by asking for the menu again, because selecting
	 * an entry leaves it: without that, a command which returns drops to
	 * a command line that two volume keys cannot type into, and the next
	 * keypress is read there as a command. The three that never return,
	 * reset, poweroff and the one that reboots into Download mode, have
	 * nothing to add.
	 */
	"boot; bootmenu",
	"run fastbootcmd; bootmenu",
	"eficonfig; bootmenu",
	"reset",
	"poweroff",
	"run diag_storage",
	"run diag_dm",
	"run dlmode",
};

#define EXYNOS_MENU_NAME	"B E Y O N D   B O O T"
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
		 label, colour, (int)strlen(value), value, room - len, "");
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

static void exynos_menu_hardware(const struct exynos_menu_text *txt, int cols)
{
	struct udevice *con;
	char buf[64];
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
}

/**
 * exynos_menu_build() - put the whole menu into the environment
 *
 * @lang_list:	true to offer the languages instead of the usual entries
 */
static void exynos_menu_build(bool lang_list)
{
	const struct exynos_menu_text *txt = exynos_menu_chosen();
	char buf[EXYNOS_MENU_MAX_COLS * 2];
	int cols = exynos_menu_cols();
	int i, n = 0;

	if (!cols)
		return;

	exynos_menu_rule("bootmenu_hdr", 0, cols);
	exynos_menu_middle("bootmenu_hdr", 1, cols, EXYNOS_MENU_NAME, "1;33");
	snprintf(buf, sizeof(buf), "%s  .  %s",
		 env_get("platform") ? : "", env_get("board") ? : "");
	exynos_menu_middle("bootmenu_hdr", 2, cols, buf, "33");
	exynos_menu_rule("bootmenu_hdr", 3, cols);
	exynos_menu_hardware(txt, cols);
	exynos_menu_rule("bootmenu_hdr", 8, cols);

	if (lang_list) {
		for (i = 0; i < EXYNOS_LANG_COUNT; i++) {
			snprintf(buf, sizeof(buf), "%s=setenv menu_lang %s; bmenu; bootmenu",
				 exynos_menu_lang[i].own_name,
				 exynos_menu_lang[i].code);
			exynos_menu_var("bootmenu", n++, buf);
		}
		snprintf(buf, sizeof(buf), "%s=bmenu; bootmenu", txt->back);
		exynos_menu_var("bootmenu", n++, buf);
	} else {
		for (i = 0; i < 8; i++) {
			snprintf(buf, sizeof(buf), "%s=%s", txt->entry[i],
				 exynos_menu_cmd[i]);
			exynos_menu_var("bootmenu", n++, buf);
		}
		snprintf(buf, sizeof(buf), "%s=bmenu lang; bootmenu",
			 txt->language);
		exynos_menu_var("bootmenu", n++, buf);
	}

	/* Whatever the longer list left behind has to go, or it stays on. */
	for (i = n; i < EXYNOS_LANG_COUNT + 9; i++)
		exynos_menu_var("bootmenu", i, NULL);

	exynos_menu_rule("bootmenu_ftr", 0, cols);
	exynos_menu_middle("bootmenu_ftr", 1, cols, txt->keys, "33");
	exynos_menu_rule("bootmenu_ftr", 2, cols);
}

static int do_bmenu(struct cmd_tbl *cmdtp, int flag, int argc,
		    char *const argv[])
{
	exynos_menu_build(argc > 1 && !strcmp(argv[1], "lang"));

	return 0;
}

U_BOOT_CMD(bmenu, 2, 1, do_bmenu,
	   "rebuild the board's boot menu",
	   "       - the usual entries\n"
	   "bmenu lang  - the list of languages"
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

	exynos_menu_build(false);

	return exynos_fastboot_setup();
}
