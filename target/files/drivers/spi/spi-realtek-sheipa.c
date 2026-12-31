// SPDX-License-Identifier: GPL-2.0-only
/*
 * Realtek RTL8197F "Sheipa" SPI flash controller (a Synopsys DesignWare SSI).
 *
 * BSP_SPIC_BASE = 0x18143000 (KSEG1 0xb8143000). The boot SPI-NOR is wired to
 * this controller. Read sequencing follows the RTL8197F SDK
 * (drivers/spi/sheipa/spi-sheipa.c), reimplemented from the register-level
 * hardware facts: for a read the command + address are pushed into the TX FIFO
 * FIRST, and only then is the controller enabled (SSIENR = 1). Enabling before
 * loading the FIFO -- as an earlier version did -- starts the transfer with the
 * wrong framing and wedges the controller.
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/spi/spi.h>
#include <linux/spi/spi-mem.h>
#include <linux/string.h>

#define DW_CTRLR0	0x00
#define DW_CTRLR1	0x04
#define DW_SSIENR	0x08
#define DW_SER		0x10
#define DW_BAUDR	0x14
#define DW_TXFLR	0x20
#define DW_RXFLR	0x24
#define DW_SR		0x28
#define DW_DR0		0x60

#define DW_CTRLR0_DFS_8BIT	0x7		/* data frame size = 8 bits */
#define DW_CTRLR0_TMOD_MASK	(3 << 8)
#define DW_CTRLR0_TMOD_EEPROM	(3 << 8)	/* EEPROM read: tx cmd, then rx */

#define DW_SR_BUSY	BIT(0)
#define DW_SR_TFNF	BIT(1)			/* TX FIFO not full */
#define DW_SR_TFE	BIT(2)			/* TX FIFO empty */
#define DW_SR_RFNE	BIT(3)			/* RX FIFO not empty */

#define DW_BAUDR_DIV	20			/* conservative SPI clock divider */
#define DW_RX_CHUNK	64			/* RX FIFO depth */
#define DW_TX_CHUNK	32			/* leave room for command/address */
#define DW_POLL_US	1000000

/* Boot code and per-unit factory data. Never erased or programmed. */
#define AC10U_PROTECTED	0x30000
#define AC10U_FLASH_SIZE	0x800000

struct rtl_sheipa {
	void __iomem *base;
	bool writable;
};

static u32 dw_rd(struct rtl_sheipa *s, u32 reg)
{
	return readl(s->base + reg);
}

static void dw_wr(struct rtl_sheipa *s, u32 reg, u32 val)
{
	writel(val, s->base + reg);
}

static int dw_wait(struct rtl_sheipa *s, u32 mask, u32 val)
{
	unsigned int t = DW_POLL_US;

	while (t--) {
		if ((dw_rd(s, DW_SR) & mask) == val)
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

static int rtl_sheipa_read_op(struct rtl_sheipa *s, unsigned int cs, u8 opcode,
			      u64 addr, unsigned int addr_nbytes,
			      unsigned int dummy_nbytes, void *buf,
			      unsigned int len)
{
	u8 *rx = buf;
	unsigned int i;
	u32 data;
	int ret;

	if (!len || len > DW_RX_CHUNK)
		return -EINVAL;

	/* Controller must be idle and disabled to (re)configure. */
	ret = dw_wait(s, DW_SR_BUSY, 0);
	if (ret)
		return ret;

	dw_wr(s, DW_SSIENR, 0);

	/*
	 * EEPROM read mode + single-bit channels, preserving the DFS and SPI
	 * mode the bootloader configured (like the SDK's set_rx_mode).
	 */
	dw_wr(s, DW_CTRLR0, (dw_rd(s, DW_CTRLR0) | DW_CTRLR0_TMOD_EEPROM) & 0xfff0ffff);
	/*
	 * This DesignWare variant loads CTRLR1 as the exact number of receive
	 * frames (not the classic NDF = frames - 1): programming len - 1 yields
	 * only len - 1 bytes and the final read blocks forever.
	 */
	dw_wr(s, DW_CTRLR1, len);
	dw_wr(s, DW_BAUDR, DW_BAUDR_DIV);
	dw_wr(s, DW_SER, BIT(cs));

	/*
	 * Load command/address/dummy into the TX FIFO. Each access to the data
	 * register queues frames according to its WIDTH on this DesignWare
	 * variant, so a byte write queues exactly one 8-bit frame -- a 32-bit
	 * write would queue four and corrupt the framing.
	 */
	writeb(opcode, s->base + DW_DR0);
	for (i = 0; i < addr_nbytes; i++)
		writeb(addr >> (8 * (addr_nbytes - 1 - i)), s->base + DW_DR0);
	for (i = 0; i < dummy_nbytes; i++)
		writeb(0, s->base + DW_DR0);

	/* Now start the transfer. */
	dw_wr(s, DW_SSIENR, 1);

	/*
	 * The SDK waits for the transfer to finish, then drains four RX frames
	 * per DR0 read. This avoids polling and MMIO once for every byte.
	 */
	ret = dw_wait(s, DW_SR_BUSY, 0);
	if (ret)
		goto out;
	for (i = 0; i + sizeof(data) <= len; i += sizeof(data)) {
		data = readl(s->base + DW_DR0);
		memcpy(rx + i, &data, sizeof(data));
	}
	if (i < len) {
		data = readl(s->base + DW_DR0);
		memcpy(rx + i, &data, len - i);
	}

out:
	dw_wr(s, DW_SSIENR, 0);
	return ret;
}

/*
 * Command, optional address and optional data go out on MOSI. TMOD must be
 * transmit-and-receive on this controller, transmit-only does not shift data
 * out. The whole frame has to fit in the TX FIFO, see adjust_op_size.
 */
static int rtl_sheipa_write_op(struct rtl_sheipa *s, unsigned int cs, u8 opcode,
			       u64 addr, unsigned int addr_nbytes,
			       const u8 *tx, unsigned int len)
{
	unsigned int i;
	int ret;

	ret = dw_wait(s, DW_SR_BUSY, 0);
	if (ret)
		return ret;

	dw_wr(s, DW_SSIENR, 0);
	dw_wr(s, DW_CTRLR0,
	      dw_rd(s, DW_CTRLR0) & 0xfff0ffff & ~DW_CTRLR0_TMOD_MASK);
	dw_wr(s, DW_BAUDR, DW_BAUDR_DIV);
	dw_wr(s, DW_SER, BIT(cs));

	writeb(opcode, s->base + DW_DR0);
	for (i = 0; i < addr_nbytes; i++)
		writeb(addr >> (8 * (addr_nbytes - 1 - i)), s->base + DW_DR0);
	for (i = 0; i < len; i++)
		writeb(tx[i], s->base + DW_DR0);

	dw_wr(s, DW_SSIENR, 1);
	ret = dw_wait(s, DW_SR_TFE, DW_SR_TFE);
	if (!ret)
		ret = dw_wait(s, DW_SR_BUSY, 0);
	dw_wr(s, DW_SSIENR, 0);
	return ret;
}

/*
 * Everything that is not listed is refused: status register writes, chip erase,
 * mode changes. Erase and program also need the "tenda,allow-write" property
 * and an address past the boot code and factory data.
 */
static int rtl_sheipa_check_op(struct rtl_sheipa *s, const struct spi_mem_op *op)
{
	unsigned int len = op->data.dir == SPI_MEM_NO_DATA ? 0 : op->data.nbytes;

	switch (op->cmd.opcode) {
	case 0x03:	/* read */
	case 0x0b:	/* fast read */
	case 0x05:	/* status 1 */
	case 0x35:	/* status 2 */
	case 0x15:	/* status 3 */
	case 0x5a:	/* SFDP */
	case 0x9f:	/* JEDEC ID */
		return op->data.dir == SPI_MEM_DATA_IN && len ? 0 : -EROFS;
	}
	if (!s->writable || op->dummy.nbytes)
		return -EROFS;

	switch (op->cmd.opcode) {
	case 0x06:	/* write enable */
	case 0x04:	/* write disable */
		return !len && !op->addr.nbytes ? 0 : -EROFS;
	case 0x02:	/* page program */
		if (op->data.dir != SPI_MEM_DATA_OUT || !len || len > DW_TX_CHUNK)
			return -EROFS;
		break;
	case 0x20:	/* erase 4 KiB */
	case 0x52:	/* erase 32 KiB */
	case 0xd8:	/* erase 64 KiB */
		if (len)
			return -EROFS;
		len = 1;
		break;
	default:
		return -EROFS;
	}
	if (op->addr.nbytes != 3 || op->addr.val < AC10U_PROTECTED ||
	    op->addr.val >= AC10U_FLASH_SIZE ||
	    len > AC10U_FLASH_SIZE - op->addr.val)
		return -EROFS;
	return 0;
}

static int rtl_sheipa_adjust_op_size(struct spi_mem *mem, struct spi_mem_op *op)
{
	if (op->data.dir == SPI_MEM_DATA_IN && op->data.nbytes > DW_RX_CHUNK)
		op->data.nbytes = DW_RX_CHUNK;
	else if (op->data.dir == SPI_MEM_DATA_OUT && op->data.nbytes > DW_TX_CHUNK)
		op->data.nbytes = DW_TX_CHUNK;
	return 0;
}

static int rtl_sheipa_exec_op(struct spi_mem *mem, const struct spi_mem_op *op)
{
	struct rtl_sheipa *s = spi_controller_get_devdata(mem->spi->controller);
	unsigned int cs = spi_get_chipselect(mem->spi, 0);
	int ret;

	if (op->cmd.buswidth != 1 || op->addr.buswidth > 1 ||
	    op->dummy.buswidth > 1 || op->data.buswidth > 1)
		return -EOPNOTSUPP;

	ret = rtl_sheipa_check_op(s, op);
	if (ret) {
		dev_warn_ratelimited(&mem->spi->dev,
				     "flash opcode %02x at %06llx refused\n",
				     op->cmd.opcode, op->addr.nbytes ? op->addr.val : 0);
		return ret;
	}

	if (op->data.dir == SPI_MEM_DATA_IN)
		return rtl_sheipa_read_op(s, cs, op->cmd.opcode, op->addr.val,
					  op->addr.nbytes, op->dummy.nbytes,
					  op->data.buf.in, op->data.nbytes);

	return rtl_sheipa_write_op(s, cs, op->cmd.opcode, op->addr.val,
				   op->addr.nbytes,
				   op->data.dir == SPI_MEM_DATA_OUT ? op->data.buf.out : NULL,
				   op->data.dir == SPI_MEM_DATA_OUT ? op->data.nbytes : 0);
}

static const struct spi_controller_mem_ops rtl_sheipa_mem_ops = {
	.adjust_op_size = rtl_sheipa_adjust_op_size,
	.exec_op = rtl_sheipa_exec_op,
};

static int rtl_sheipa_probe(struct platform_device *pdev)
{
	struct spi_controller *ctlr;
	struct rtl_sheipa *s;

	ctlr = devm_spi_alloc_host(&pdev->dev, sizeof(*s));
	if (!ctlr)
		return -ENOMEM;

	platform_set_drvdata(pdev, ctlr);
	s = spi_controller_get_devdata(ctlr);

	s->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(s->base))
		return PTR_ERR(s->base);

	dw_wr(s, DW_SSIENR, 0);

	ctlr->dev.of_node = pdev->dev.of_node;
	ctlr->bus_num = -1;
	ctlr->num_chipselect = 1;
	ctlr->mode_bits = SPI_CPOL | SPI_CPHA;
	ctlr->mem_ops = &rtl_sheipa_mem_ops;

	s->writable = of_property_read_bool(pdev->dev.of_node, "tenda,allow-write");
	dev_info(&pdev->dev, "AC10U: SPI flash %s, first 192 KiB always protected\n",
		 s->writable ? "writable" : "read-only");

	return devm_spi_register_controller(&pdev->dev, ctlr);
}

static const struct of_device_id rtl_sheipa_of_match[] = {
	{ .compatible = "realtek,rtl8197f-sheipa-spi" },
	{ }
};
MODULE_DEVICE_TABLE(of, rtl_sheipa_of_match);

static struct platform_driver rtl_sheipa_driver = {
	.probe = rtl_sheipa_probe,
	.driver = {
		.name = "spi-realtek-sheipa",
		.of_match_table = rtl_sheipa_of_match,
	},
};
module_platform_driver(rtl_sheipa_driver);

MODULE_DESCRIPTION("Realtek RTL8197F sheipa SPI flash controller");
MODULE_LICENSE("GPL");
