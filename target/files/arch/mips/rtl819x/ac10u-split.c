// SPDX-License-Identifier: GPL-2.0-only
/*
 * Split the AC10U "firmware" partition. The Tenda boot code starts the image
 * with a 16 byte big-endian header: "cs6c", load address, flash address, length.
 * The squashfs follows at the next 64 KiB boundary. In the image for the network
 * recovery the length covers the squashfs too, so it has to be searched there.
 */
#include <linux/init.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>
#include <linux/of.h>
#include <linux/slab.h>

#include "../../../drivers/mtd/mtdsplit/mtdsplit.h"

#define AC10U_BLOCK	0x10000

static int ac10u_split_parse(struct mtd_info *master,
			     const struct mtd_partition **pparts,
			     struct mtd_part_parser_data *data)
{
	enum mtdsplit_part_type type;
	struct mtd_partition *parts;
	size_t got = 0, off;
	__be32 hdr[4];
	u32 len;
	int ret;

	ret = mtd_read(master, 0, sizeof(hdr), &got, (void *)hdr);
	if (ret)
		return ret;
	if (got != sizeof(hdr))
		return -EIO;
	if (memcmp(hdr, "cs6c", 4))
		return -EINVAL;
	len = be32_to_cpu(hdr[3]);
	if (len > master->size - 2 * AC10U_BLOCK)
		return -EINVAL;
	off = ALIGN(sizeof(hdr) + len, AC10U_BLOCK);
	ret = mtd_check_rootfs_magic(master, off, &type);
	if (ret) {
		size_t end = off;

		for (off = AC10U_BLOCK; ret && off < end; off += AC10U_BLOCK)
			ret = mtd_check_rootfs_magic(master, off, &type);
		if (ret)
			return ret;
		off -= AC10U_BLOCK;
	}

	parts = kcalloc(2, sizeof(*parts), GFP_KERNEL);
	if (!parts)
		return -ENOMEM;
	parts[0].name = KERNEL_PART_NAME;
	parts[0].size = off;
	parts[1].name = ROOTFS_PART_NAME;
	parts[1].offset = off;
	parts[1].size = master->size - off;
	*pparts = parts;
	return 2;
}

static const struct of_device_id ac10u_split_match[] = {
	{ .compatible = "tenda,ac10u-firmware" },
	{}
};

static struct mtd_part_parser ac10u_split_parser = {
	.owner = THIS_MODULE,
	.name = "ac10u-fw",
	.of_match_table = ac10u_split_match,
	.parse_fn = ac10u_split_parse,
	.type = MTD_PARSER_TYPE_FIRMWARE,
};

static int __init ac10u_split_init(void)
{
	register_mtd_parser(&ac10u_split_parser);
	return 0;
}
subsys_initcall(ac10u_split_init);
