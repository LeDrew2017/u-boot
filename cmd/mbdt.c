// SPDX-License-Identifier: GPL-2.0+
/*
 * mbdt, mbarena - hand the first loader's memory description over to another tree.
 *
 * The primary boot loader of these phones (S-BOOT) merges the board tree with
 * the overlay of the board revision and then patches the result at run time:
 * it fills /chosen, rewrites the memory map and adds reserved regions.  The
 * tree it hands to this loader therefore describes the machine as it really
 * is.  An operating system that brings its own tree and overlay has to be
 * given the same facts, or it uses memory the first loader has already
 * spent.  This command does the transfer, and nothing else:
 *
 *   mbdt <built-tree-address> <first-loader-tree-address>
 *
 *   1. every memory node of the built tree is removed, every memory node of
 *      the first loader's tree is copied in;
 *   2. every child of /reserved-memory of the first loader's tree that the
 *      built tree does not have (by node name) is copied;
 *   3. the properties of /chosen of the first loader's tree (command line,
 *      initrd range, whatever else it adds) replace those of the built tree.
 *
 * The rule in 2 is generic on purpose: it carries over whatever a future
 * loader adds, not a fixed list of names.  The built tree needs room to grow;
 * the command opens it up by 128 KiB, so the memory behind it must be free.
 */
#include <blk.h>
#include <command.h>
#include <env.h>
#include <errno.h>
#include <fdt_support.h>
#include <fdtdec.h>
#include <lmb.h>
#include <log.h>
#include <linux/libfdt.h>
#include <linux/sizes.h>
#include <malloc.h>
#include <mapmem.h>
#include <part.h>
#include <vsprintf.h>
#include <cyclic.h>
#include <asm/global_data.h>

DECLARE_GLOBAL_DATA_PTR;

#define MBDT_GROW	SZ_128K

static int mbdt_is_memory(const void *fdt, int node)
{
	const char *name = fdt_get_name(fdt, node, NULL);
	const char *type = fdt_getprop(fdt, node, "device_type", NULL);

	return (type && !strcmp(type, "memory")) ||
	       (name && !strncmp(name, "memory@", 7)) ||
	       (name && !strcmp(name, "memory"));
}

/* Copy every property of src_node to dst_node, replacing equal names. */
static int mbdt_copy_props(void *dst, int dst_node, const void *src,
			   int src_node)
{
	int prop, len, ret;

	fdt_for_each_property_offset(prop, src, src_node) {
		const char *name;
		const void *val;

		val = fdt_getprop_by_offset(src, prop, &name, &len);
		if (!val)
			return len;
		ret = fdt_setprop(dst, dst_node, name, val, len);
		if (ret)
			return ret;
	}
	return 0;
}

/* Copy a node with all its properties and children below dst_parent. */
static int mbdt_copy_node(void *dst, int dst_parent, const void *src,
			  int src_node)
{
	const char *name = fdt_get_name(src, src_node, NULL);
	int child, node, ret;

	node = fdt_add_subnode(dst, dst_parent, name);
	if (node < 0)
		return node;
	ret = mbdt_copy_props(dst, node, src, src_node);
	if (ret)
		return ret;
	fdt_for_each_subnode(child, src, src_node) {
		ret = mbdt_copy_node(dst, node, src, child);
		if (ret)
			return ret;
	}
	return 0;
}

/* Remove every memory node below the root; returns the number removed. */
static int mbdt_drop_memory(void *fdt)
{
	int node, removed = 0;

restart:
	fdt_for_each_subnode(node, fdt, 0) {
		if (mbdt_is_memory(fdt, node)) {
			if (fdt_del_node(fdt, node))
				return -1;
			removed++;
			goto restart;
		}
	}
	return removed;
}

int mbdt_transfer(void *dst, const void *src, int *mem, int *res)
{
	int node, ret, rd, rs, dchosen, schosen;

	*mem = 0;
	*res = 0;
	if (fdt_check_header(dst) || fdt_check_header(src))
		return -FDT_ERR_BADMAGIC;

	ret = fdt_open_into(dst, dst, fdt_totalsize(dst) + MBDT_GROW);
	if (ret)
		return ret;

	/* 1. memory map */
	ret = mbdt_drop_memory(dst);
	if (ret < 0)
		return -FDT_ERR_INTERNAL;
	fdt_for_each_subnode(node, src, 0) {
		if (!mbdt_is_memory(src, node))
			continue;
		ret = mbdt_copy_node(dst, 0, src, node);
		if (ret)
			return ret;
		(*mem)++;
	}

	/* 2. reserved regions the target does not have */
	rs = fdt_path_offset(src, "/reserved-memory");
	if (rs >= 0) {
		rd = fdt_path_offset(dst, "/reserved-memory");
		if (rd < 0) {
			rd = fdt_add_subnode(dst, 0, "reserved-memory");
			if (rd < 0)
				return rd;
			ret = mbdt_copy_props(dst, rd, src, rs);
			if (ret)
				return ret;
		}
		fdt_for_each_subnode(node, src, rs) {
			const char *name = fdt_get_name(src, node, NULL);

			if (fdt_subnode_offset(dst, rd, name) >= 0)
				continue;
			ret = mbdt_copy_node(dst, rd, src, node);
			if (ret)
				return ret;
			(*res)++;
		}
	}

	/* 3. /chosen */
	schosen = fdt_path_offset(src, "/chosen");
	if (schosen >= 0) {
		dchosen = fdt_path_offset(dst, "/chosen");
		if (dchosen < 0)
			dchosen = fdt_add_subnode(dst, 0, "chosen");
		if (dchosen < 0)
			return dchosen;
		ret = mbdt_copy_props(dst, dchosen, src, schosen);
		if (ret)
			return ret;
	}
	return 0;
}

static int do_mbdt(struct cmd_tbl *cmdtp, int flag, int argc, char *const argv[])
{
	ulong dst_addr, src_addr;
	int ret, mem, res;

	if (argc != 3)
		return CMD_RET_USAGE;
	dst_addr = hextoul(argv[1], NULL);
	src_addr = hextoul(argv[2], NULL);

	ret = mbdt_transfer(map_sysmem(dst_addr, 0), map_sysmem(src_addr, 0),
			    &mem, &res);
	if (ret) {
		printf("mbdt: failed: %s\n", fdt_strerror(ret));
		return CMD_RET_FAILURE;
	}
	printf("mbdt: %d memory nodes, %d reserved regions added, /chosen copied\n",
	       mem, res);
	return CMD_RET_SUCCESS;
}

U_BOOT_CMD(mbdt, 3, 0, do_mbdt,
	   "copy memory map, reserved regions and /chosen between trees",
	   "<built-tree-addr> <first-loader-tree-addr>\n"
	   "    - make the built tree describe the machine as the first loader's\n"
	   "      tree does; the built tree needs 128 KiB of free memory behind it");

/*
 * mbarena - find free staging areas from what the first loader reported.
 *
 *   mbarena <first-loader-tree-addr> <name>:<size> [<name>:<size> ...]
 *
 * Each area is placed as high as possible below 4 GiB (the USB and storage
 * controllers of these SoCs address 32 bits, and a CPU started above that
 * line resets the SoC), clear of
 *   - every static child of /reserved-memory and every /memreserve/ entry,
 *   - the initrd range and the tree itself,
 *   - the frame buffer the first loader left running (named on its command
 *     line as s3cfb.bootloaderfb, or a simple-framebuffer node), which is
 *     assumed to be at most FB_SPAN bytes long,
 *   - whatever the memory allocator already holds (this loader, its stack).
 * The result of each area is put in the environment variable <name> as a hex
 * address.  Nothing is kept allocated: the areas are probed, then released,
 * so the boot command that follows may claim them itself.
 *
 * Nothing in here is specific to one phone: it reads the tree of the phone it
 * runs on, so a device whose tree has other reserved windows gets other
 * addresses.
 */
#define MBA_FB_SPAN	SZ_32M
#define MBA_MAX_EXCL	96
#define MBA_MAX_AREAS	12
#define MBA_STEP	SZ_2M
#define MBA_TRIES	4096

struct mba_range {
	u64 start;
	u64 end;
};

struct mba_ctx {
	struct mba_range r[MBA_MAX_EXCL];
	int n;
	const void *fdt;	/* the first loader's tree: what is RAM */
};

/* Is [start, start + size) inside one memory node of the tree? */
static bool mba_in_memory(const void *fdt, u64 start, u64 size)
{
	int node;

	fdt_for_each_subnode(node, fdt, 0) {
		const char *type = fdt_getprop(fdt, node, "device_type", NULL);
		const fdt32_t *reg;
		int len, ac, sc, cells, i;

		if (!type || strcmp(type, "memory"))
			continue;
		ac = fdt_address_cells(fdt, 0);
		sc = fdt_size_cells(fdt, 0);
		if (ac < 1 || ac > 2 || sc < 1 || sc > 2)
			continue;
		cells = ac + sc;
		reg = fdt_getprop(fdt, node, "reg", &len);
		for (i = 0; reg && (i + 1) * cells * 4 <= len; i++) {
			const fdt32_t *r = reg + i * cells;
			u64 a = ac == 2 ? ((u64)fdt32_to_cpu(r[0]) << 32) | fdt32_to_cpu(r[1])
					: fdt32_to_cpu(r[0]);
			u64 l = sc == 2 ? ((u64)fdt32_to_cpu(r[ac]) << 32) | fdt32_to_cpu(r[ac + 1])
					: fdt32_to_cpu(r[ac]);

			if (start >= a && start + size <= a + l)
				return true;
		}
	}
	return false;
}

static void mba_add(struct mba_ctx *c, u64 start, u64 size)
{
	if (!size || c->n >= MBA_MAX_EXCL)
		return;
	c->r[c->n].start = start;
	c->r[c->n].end = start + size;
	c->n++;
}

static void mba_collect(struct mba_ctx *c, const void *fdt)
{
	int parent, node, i, len;
	const char *args, *p;
	const fdt32_t *prop;

	/* /memreserve/ block */
	for (i = 0; i < fdt_num_mem_rsv(fdt); i++) {
		uint64_t a, sz;

		if (!fdt_get_mem_rsv(fdt, i, &a, &sz))
			mba_add(c, a, sz);
	}

	/* static reserved-memory children (those with a reg) */
	parent = fdt_path_offset(fdt, "/reserved-memory");
	if (parent >= 0) {
		fdt_for_each_subnode(node, fdt, parent) {
			fdt_size_t size;
			fdt_addr_t start;

			start = fdtdec_get_addr_size_auto_parent(fdt, parent, node,
								 "reg", 0, &size,
								 false);
			if (start != FDT_ADDR_T_NONE && size)
				mba_add(c, start, size);
		}
	}

	/* the tree itself */
	mba_add(c, (ulong)fdt, fdt_totalsize(fdt));

	node = fdt_path_offset(fdt, "/chosen");
	if (node < 0)
		return;

	/* initrd (32 or 64 bit cells) */
	{
		u64 s = 0, e = 0;

		prop = fdt_getprop(fdt, node, "linux,initrd-start", &len);
		if (prop)
			s = len == 8 ? fdt64_to_cpu(*(fdt64_t *)prop) : fdt32_to_cpu(*prop);
		prop = fdt_getprop(fdt, node, "linux,initrd-end", &len);
		if (prop)
			e = len == 8 ? fdt64_to_cpu(*(fdt64_t *)prop) : fdt32_to_cpu(*prop);
		if (s && e > s)
			mba_add(c, s, e - s);
	}

	/* frame buffer named on the command line */
	args = fdt_getprop(fdt, node, "bootargs", NULL);
	p = args ? strstr(args, "s3cfb.bootloaderfb=") : NULL;
	if (p)
		mba_add(c, simple_strtoull(p + 19, NULL, 0), MBA_FB_SPAN);
}

static void mba_collect_fb(struct mba_ctx *c, const void *fdt)
{
	int node = -1;

	if (!fdt)
		return;
	while ((node = fdt_node_offset_by_compatible(fdt, node,
						     "simple-framebuffer")) >= 0) {
		fdt_size_t size;
		fdt_addr_t start;

		start = fdtdec_get_addr_size_auto_parent(fdt, fdt_parent_offset(fdt, node),
							 node, "reg", 0, &size,
							 false);
		if (start != FDT_ADDR_T_NONE && size)
			mba_add(c, start, size);
	}
}

static int mba_place(struct mba_ctx *c, u64 *top, u64 size, u64 *base)
{
	int tries, pass, i;
	u64 t = *top;

	for (tries = 0; tries < MBA_TRIES; tries++) {
		phys_addr_t b;

		t &= ~(u64)(MBA_STEP - 1);
		for (pass = 0; pass < MBA_MAX_EXCL + 1; pass++) {
			u64 was = t;

			for (i = 0; i < c->n; i++) {
				if (c->r[i].start < t && c->r[i].end > t - size)
					t = c->r[i].start & ~(u64)(MBA_STEP - 1);
			}
			if (t == was)
				break;
		}
		if (t < size)
			return -ENOSPC;

		b = t - size;
		if (!mba_in_memory(c->fdt, b, size)) {
			t -= MBA_STEP;
			continue;
		}
		/* the allocator knows what is RAM and what is this loader's own */
		if (!lmb_alloc_mem(LMB_MEM_ALLOC_ADDR, 0, &b, size, LMB_NONE)) {
			*base = b;
			*top = b;
			return 0;
		}
		t -= MBA_STEP;
	}
	return -ENOSPC;
}

/*
 * Lowest 2 MiB aligned place above the start of RAM, for a kernel.  An arm64
 * Image that says it may sit anywhere is started where it is put, and the first
 * loader of these phones starts kernels low; a kernel that says nothing is
 * moved to the start of RAM by booti anyway.
 */
static int mba_place_low(struct mba_ctx *c, u64 size, u64 *base)
{
	u64 t = ~0ULL;
	int node, i;

	fdt_for_each_subnode(node, c->fdt, 0) {
		const char *type = fdt_getprop(c->fdt, node, "device_type", NULL);
		const fdt32_t *reg = fdt_getprop(c->fdt, node, "reg", NULL);
		int ac = fdt_address_cells(c->fdt, 0);
		u64 a;

		if (!type || strcmp(type, "memory") || !reg || ac < 1 || ac > 2)
			continue;
		a = ac == 2 ? ((u64)fdt32_to_cpu(reg[0]) << 32) | fdt32_to_cpu(reg[1])
			    : fdt32_to_cpu(reg[0]);
		if (a < t)
			t = a;
	}
	if (t == ~0ULL)
		return -ENOSPC;

	t = ALIGN(t, SZ_2M);
	for (i = 0; i < MBA_TRIES && t + size <= SZ_4G; i++, t += SZ_2M) {
		phys_addr_t b = t;
		int j;
		bool hit = false;

		for (j = 0; j < c->n; j++)
			if (c->r[j].start < t + size && c->r[j].end > t) {
				hit = true;
				break;
			}
		if (hit || !mba_in_memory(c->fdt, t, size))
			continue;
		if (!lmb_alloc_mem(LMB_MEM_ALLOC_ADDR, 0, &b, size, LMB_NONE)) {
			*base = t;
			return 0;
		}
	}
	return -ENOSPC;
}

static int do_mbarena(struct cmd_tbl *cmdtp, int flag, int argc,
		      char *const argv[])
{
	struct mba_ctx *c;
	u64 base[MBA_MAX_AREAS], size[MBA_MAX_AREAS];
	const void *fdt;
	u64 top = SZ_4G;
	int i, n = argc - 2, ret = CMD_RET_SUCCESS;

	if (n < 1 || n > MBA_MAX_AREAS)
		return CMD_RET_USAGE;

	fdt = map_sysmem(hextoul(argv[1], NULL), 0);
	if (fdt_check_header(fdt)) {
		printf("mbarena: no valid tree at %s\n", argv[1]);
		return CMD_RET_FAILURE;
	}

	c = calloc(1, sizeof(*c));
	if (!c)
		return CMD_RET_FAILURE;
	c->fdt = fdt;
	mba_collect(c, fdt);
	mba_collect_fb(c, gd->fdt_blob);

	for (i = 0; i < n; i++) {
		char *colon = strchr(argv[i + 2], ':');
		bool low = colon && strstr(colon, ":low");

		size[i] = colon ? hextoul(colon + 1, NULL) : 0;
		if (!size[i]) {
			printf("mbarena: bad area '%s' (want name:hexsize)\n",
			       argv[i + 2]);
			ret = CMD_RET_USAGE;
			n = i;
			goto out;
		}
		size[i] = ALIGN(size[i], SZ_1M);
		if (low ? mba_place_low(c, size[i], &base[i])
			: mba_place(c, &top, size[i], &base[i])) {
			printf("mbarena: no room for %llu MiB\n", size[i] >> 20);
			ret = CMD_RET_FAILURE;
			n = i;
			goto out;
		}
	}
out:
	for (i = 0; i < n; i++) {
		char name[32];
		int len = strchr(argv[i + 2], ':') - argv[i + 2];

		lmb_free(base[i], size[i], LMB_NONE);
		if (ret != CMD_RET_SUCCESS)
			continue;
		if (len <= 0 || len >= (int)sizeof(name)) {
			ret = CMD_RET_FAILURE;
			continue;
		}
		memcpy(name, argv[i + 2], len);
		name[len] = 0;
		env_set_hex(name, base[i]);
		printf("mbarena: %-10s %#010llx - %#010llx (%llu MiB)\n", name,
		       base[i], base[i] + size[i], size[i] >> 20);
	}
	free(c);
	return ret;
}

U_BOOT_CMD(mbarena, MBA_MAX_AREAS + 2, 0, do_mbarena,
	   "find free staging areas below 4 GiB from the first loader's tree",
	   "<first-loader-tree-addr> <name>:<hexsize>[:low] [...]\n"
	   "    - sets the variable <name> to the address of each area; ':low'\n"
	   "      asks for the lowest 2 MiB aligned place instead of the highest;\n"
	   "      the areas\n"
	   "      avoid reserved regions, the initrd, the tree, the frame buffer\n"
	   "      and this loader, and are released again when the command ends");

/*
 * mbread: read a byte range of a partition into memory.
 *
 * The scripts know where a file is in a partition in bytes (the fallback copy
 * of ROM 1 inside the boot partition); the block size depends on the storage
 * (4 KiB on UFS, 512 bytes on a card).  The offset must be a multiple of the
 * block size; the read is rounded up to whole blocks, so up to one block
 * minus one byte past <size> is written at <addr>.
 */
static int do_mbread(struct cmd_tbl *cmdtp, int flag, int argc,
		     char *const argv[])
{
	struct disk_partition info;
	struct blk_desc *desc;
	ulong off, size, addr, start, blks, n;
	void *buf;

	if (argc != 6)
		return CMD_RET_USAGE;
	if (part_get_info_by_dev_and_name_or_num(argv[1], argv[2], &desc,
						 &info, 0) < 0) {
		printf("mbread: no partition %s %s\n", argv[1], argv[2]);
		return CMD_RET_FAILURE;
	}
	off = hextoul(argv[3], NULL);
	size = hextoul(argv[4], NULL);
	addr = hextoul(argv[5], NULL);
	if (!size || !desc->blksz || off % desc->blksz) {
		printf("mbread: offset %#lx is not a multiple of the block size %lu\n",
		       off, desc->blksz);
		return CMD_RET_FAILURE;
	}
	start = off / desc->blksz;
	blks = DIV_ROUND_UP(size, desc->blksz);
	if (start + blks > info.size) {
		printf("mbread: %#lx bytes at %#lx run past the end of %s %s\n",
		       size, off, argv[1], argv[2]);
		return CMD_RET_FAILURE;
	}
	buf = map_sysmem(addr, blks * desc->blksz);
	n = blk_dread(desc, info.start + start, blks, buf);
	unmap_sysmem(buf);
	if (n != blks) {
		printf("mbread: read %lu of %lu blocks\n", n, blks);
		return CMD_RET_FAILURE;
	}
	printf("mbread: %#lx bytes from %s %s at %#lx\n", size, argv[1],
	       argv[2], off);
	return CMD_RET_SUCCESS;
}

U_BOOT_CMD(mbread, 6, 0, do_mbread,
	   "read a byte range of a partition into memory",
	   "<interface> <dev>#<partname> <hex offset> <hex size> <addr>\n"
	   "    - the offset must be a multiple of the block size; the read is\n"
	   "      rounded up to whole blocks");

/*
 * mbpart: succeed quietly if a partition exists, fail quietly if not.  The
 * menu uses it to offer an OS only once its partitions are there.  With a
 * variable name, that variable is set to the partition's size in bytes (hex).
 */
static int do_mbpart(struct cmd_tbl *cmdtp, int flag, int argc,
		     char *const argv[])
{
	struct disk_partition info;
	struct blk_desc *desc;

	if (argc != 3 && argc != 4)
		return CMD_RET_USAGE;
	if (part_get_info_by_dev_and_name_or_num(argv[1], argv[2], &desc,
						 &info, 0) < 0)
		return CMD_RET_FAILURE;
	if (argc == 4)
		env_set_hex(argv[3], (ulong)info.size * info.blksz);
	return CMD_RET_SUCCESS;
}

U_BOOT_CMD(mbpart, 4, 0, do_mbpart,
	   "test whether a partition exists (no output)",
	   "<interface> <dev>#<partname> [<size var>]\n"
	   "    - with a variable, set it to the partition size in bytes (hex)");

/*
 * mbdtsel: choose the tree for this board from an Android DT table (dtb and
 * dtbo partitions, magic d7b7ab1e, all fields big endian).  Samsung's tables
 * give each entry a range of board revisions in custom[0] and custom[1], the
 * revision in the top byte: the entry for revision r is the first one with
 * custom[0] <= r << 24 <= custom[1].  With "-" the revision is read from
 * androidboot.revision= in the first loader's command line.  This is the entry the first loader
 * picks too (androidboot.dtbo_idx on the S10+, revision 26: index 9, range
 * 0x1a000000..0xff000000).  Sets <addr var> and <size var> to the entry's
 * tree inside the table and, if given, <index var> to its index (decimal,
 * for androidboot.dtbo_idx).
 */
#define MB_DTT_MAGIC	0xd7b7ab1e

/* androidboot.revision= from /chosen/bootargs of the first loader's tree */
static int mb_first_loader_revision(ulong *rev)
{
	const char *args, *p, *key = "androidboot.revision=";
	ulong fdt = env_get_hex("prevbl_fdt_addr", 0);
	const void *blob;
	int node, len;

	if (!fdt)
		return -ENOENT;
	blob = map_sysmem(fdt, 0);
	node = fdt_path_offset(blob, "/chosen");
	args = node < 0 ? NULL : fdt_getprop(blob, node, "bootargs", &len);
	p = args ? strstr(args, key) : NULL;
	if (p)
		*rev = dectoul(p + strlen(key), NULL);
	unmap_sysmem(blob);
	return p ? 0 : -ENOENT;
}

static int do_mbdtsel(struct cmd_tbl *cmdtp, int flag, int argc,
		      char *const argv[])
{
	const fdt32_t *h, *e;
	ulong addr, rev, want;
	u32 total, hsize, esize, count, eoff, i;
	char buf[24];

	if (argc != 5 && argc != 6)
		return CMD_RET_USAGE;
	addr = hextoul(argv[1], NULL);
	if (!strcmp(argv[2], "-")) {
		if (mb_first_loader_revision(&rev)) {
			printf("mbdtsel: no androidboot.revision from the first loader\n");
			return CMD_RET_FAILURE;
		}
	} else {
		rev = dectoul(argv[2], NULL);
	}
	if (rev > 0xff) {
		printf("mbdtsel: revision %lu out of range\n", rev);
		return CMD_RET_FAILURE;
	}
	want = rev << 24;

	h = map_sysmem(addr, 32);
	if (fdt32_to_cpu(h[0]) != MB_DTT_MAGIC) {
		printf("mbdtsel: no DT table at %#lx\n", addr);
		unmap_sysmem(h);
		return CMD_RET_FAILURE;
	}
	total = fdt32_to_cpu(h[1]);
	hsize = fdt32_to_cpu(h[2]);
	esize = fdt32_to_cpu(h[3]);
	count = fdt32_to_cpu(h[4]);
	eoff = fdt32_to_cpu(h[5]);
	unmap_sysmem(h);
	if (hsize < 32 || esize < 32 || eoff < hsize || count > 256 ||
	    eoff + (u64)count * esize > total) {
		printf("mbdtsel: damaged DT table at %#lx\n", addr);
		return CMD_RET_FAILURE;
	}

	for (i = 0; i < count; i++) {
		u32 dsize, doff, c0, c1;

		e = map_sysmem(addr + eoff + i * esize, 32);
		dsize = fdt32_to_cpu(e[0]);
		doff = fdt32_to_cpu(e[1]);
		c0 = fdt32_to_cpu(e[4]);
		c1 = fdt32_to_cpu(e[5]);
		unmap_sysmem(e);
		if (want < c0 || want > c1)
			continue;
		if (!dsize || (u64)doff + dsize > total) {
			printf("mbdtsel: entry %u runs past the table\n", i);
			return CMD_RET_FAILURE;
		}
		env_set_hex(argv[3], addr + doff);
		env_set_hex(argv[4], dsize);
		if (argc == 6) {
			snprintf(buf, sizeof(buf), "%u", i);
			env_set(argv[5], buf);
		}
		printf("mbdtsel: revision %lu: entry %u of %u\n", rev, i, count);
		return CMD_RET_SUCCESS;
	}
	printf("mbdtsel: no entry for revision %lu in %u entries\n", rev, count);
	return CMD_RET_FAILURE;
}

U_BOOT_CMD(mbdtsel, 6, 0, do_mbdtsel,
	   "choose the tree for a board revision from an Android DT table",
	   "<table addr> <decimal revision | -> <addr var> <size var> [<index var>]\n"
	   "    - the entry whose custom[0]..custom[1] range holds revision << 24;\n"
	   "      '-' takes androidboot.revision from the first loader's tree");

/*
 * mbtext: print the text in a range of memory, such as a log the first
 * loader leaves behind.  Bytes that are not printable ASCII, tab or newline
 * are left out.  With a needle, only the part ending at its last occurrence
 * (before bytes before it, 512 after) is printed.
 */
static int do_mbtext(struct cmd_tbl *cmdtp, int flag, int argc,
		     char *const argv[])
{
	ulong addr, len, before = SZ_16K, i, start, end;
	const char *needle = NULL, *buf;
	long last = -1;
	size_t nl = 0;

	if (argc < 3 || argc > 5)
		return CMD_RET_USAGE;
	addr = hextoul(argv[1], NULL);
	len = hextoul(argv[2], NULL);
	if (argc > 3) {
		needle = argv[3];
		nl = strlen(needle);
	}
	if (argc > 4)
		before = hextoul(argv[4], NULL);

	buf = map_sysmem(addr, len);
	start = 0;
	end = len;
	if (needle && nl && nl <= len) {
		for (i = 0; i + nl <= len; i++)
			if (buf[i] == needle[0] && !memcmp(buf + i, needle, nl))
				last = i;
		if (last < 0) {
			printf("mbtext: \"%s\" not found\n", needle);
			unmap_sysmem(buf);
			return CMD_RET_FAILURE;
		}
		start = (ulong)last > before ? last - before : 0;
		end = min(len, (ulong)last + 512);
		printf("mbtext: last \"%s\" at %#lx\n", needle, addr + last);
	}
	for (i = start; i < end; i++) {
		char c = buf[i];

		if (c == '\n' || c == '\t' || (c >= 0x20 && c < 0x7f))
			putc(c);
		if (!(i & 0xfff))
			schedule();
	}
	putc('\n');
	unmap_sysmem(buf);
	return CMD_RET_SUCCESS;
}

U_BOOT_CMD(mbtext, 5, 0, do_mbtext,
	   "print the text in a range of memory",
	   "<addr> <hex len> [<needle> [<hex bytes before>]]\n"
	   "    - with a needle, only the part around its last occurrence");
