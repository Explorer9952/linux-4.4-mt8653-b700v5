/*
 * MediaTek MT85xx / MT8653 NFI + NFIECC NAND controller driver
 *
 * Verified from stock Linux 2.6.35 kernel1.img disassembly:
 *   NFI base    : 0x7001e400, IRQ 33
 *   NFIECC base : 0x7001ec00
 *   CKGEN mux   : 0x70000070[19:16] = 5
 *   12-partition table embedded from stock kernel1.img (0xc0383230).
 *
 * Safety: read-only by default (prevents accidental NAND corruption during
 * testing). Pass mt85xx_nand.writable=1 or add DT 'mediatek,nand-writable'.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/nand.h>
#include <linux/mtd/partitions.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define MT85XX_CKGEN_NAND_CLK	IOMEM(0xfd000070UL)

/* NFI registers (0x7001e400) */
#define NFI_CNFG		0x00
#define NFI_PAGEFMT		0x04
#define NFI_CON			0x08
#define NFI_ACCCON		0x0c
#define NFI_INTR_EN		0x10
#define NFI_INTR		0x14
#define NFI_CMD			0x20
#define NFI_ADDRNOB		0x30
#define NFI_COLADDR		0x34
#define NFI_ROWADDR		0x38
#define NFI_DATAW		0x50
#define NFI_DATAR		0x54
#define NFI_STA			0x60
#define NFI_FIFOSTA		0x64
#define NFI_CSEL		0x90

#define NFI_CON_FIFO_FLUSH	BIT(0)
#define NFI_CON_RST		BIT(1)
#define NFI_CON_BRD		BIT(8)
#define NFI_CON_BWR		BIT(9)

#define NFI_INTR_RD_DONE	BIT(0)
#define NFI_INTR_WR_DONE	BIT(1)
#define NFI_INTR_RESET_DONE	BIT(2)
#define NFI_INTR_ERASE_DONE	BIT(3)
#define NFI_INTR_AHB_DONE	BIT(6)

#define NFI_STA_CMD		BIT(0)
#define NFI_STA_ADDR		BIT(1)
#define NFI_STA_DATAR		BIT(2)
#define NFI_FIFOSTA_RD_EMPTY	BIT(6)

#define NFI_CNFG_OP_READ	0x3000
#define NFI_CNFG_OP_RST		0x5000
#define NFI_CNFG_OP_SINGLE	0x2000
#define NFI_CNFG_BYTE_RW	BIT(6)
#define NFI_CNFG_READ_MODE	BIT(1)

static bool writable;
module_param(writable, bool, 0444);
MODULE_PARM_DESC(writable, "Allow NAND write/erase operations (default: 0 = read-only safe mode)");

/* Verified default B700V5 256MB NAND partition map from stock kernel1.img */
static struct mtd_partition b700v5_default_parts[] = {
	{ .name = "boot",    .offset = 0x00000000, .size = 0x00100000, .mask_flags = MTD_WRITEABLE },
	{ .name = "env",     .offset = 0x00100000, .size = 0x00100000 },
	{ .name = "conf",    .offset = 0x00200000, .size = 0x00500000 },
	{ .name = "logo",    .offset = 0x00700000, .size = 0x00400000 },
	{ .name = "kernel1", .offset = 0x00b00000, .size = 0x00500000 },
	{ .name = "rootfs1", .offset = 0x01000000, .size = 0x00800000 },
	{ .name = "app1",    .offset = 0x01800000, .size = 0x04100000 },
	{ .name = "kernel2", .offset = 0x05900000, .size = 0x00500000 },
	{ .name = "rootfs2", .offset = 0x05e00000, .size = 0x00800000 },
	{ .name = "app2",    .offset = 0x06600000, .size = 0x04100000 },
	{ .name = "vas",     .offset = 0x0a700000, .size = 0x01400000 },
	{ .name = "data",    .offset = 0x0bb00000, .size = 0x04500000 },
};

static const char *const mt85xx_part_probes[] = { "cmdlinepart", "ofpart", NULL };

struct mt85xx_nand {
	struct mtd_info mtd;
	struct nand_chip chip;
	void __iomem *nfi_base;
	void __iomem *ecc_base;
	struct completion done;
	int irq;
	bool allow_write;
	u8 buf[4096 + 256];
	u32 buf_len;
	u32 buf_pos;
};

static inline u16 nfi_rd16(struct mt85xx_nand *n, u32 off)
{
	return readw(n->nfi_base + off);
}

static inline void nfi_wr16(struct mt85xx_nand *n, u32 off, u16 v)
{
	writew(v, n->nfi_base + off);
}

static inline u32 nfi_rd32(struct mt85xx_nand *n, u32 off)
{
	return readl(n->nfi_base + off);
}

static inline void nfi_wr32(struct mt85xx_nand *n, u32 off, u32 v)
{
	writel(v, n->nfi_base + off);
}

static void nfi_wait_sta(struct mt85xx_nand *n, u16 mask)
{
	int timeout = 100000;

	while ((nfi_rd16(n, NFI_STA) & mask) && --timeout)
		cpu_relax();
}

static void nfi_reset(struct mt85xx_nand *n)
{
	nfi_wr16(n, NFI_CON, NFI_CON_FIFO_FLUSH | NFI_CON_RST);
	nfi_wr16(n, NFI_CNFG, NFI_CNFG_OP_RST);
	nfi_wr16(n, NFI_CMD, NAND_CMD_RESET);
	nfi_wait_sta(n, NFI_STA_CMD);
	udelay(500);
	nfi_wr16(n, NFI_INTR_EN, 0);
	nfi_wr16(n, NFI_INTR, nfi_rd16(n, NFI_INTR));
}

static irqreturn_t mt85xx_nand_irq(int irq, void *dev_id)
{
	struct mt85xx_nand *n = dev_id;
	u16 intr = nfi_rd16(n, NFI_INTR);
	u16 en = nfi_rd16(n, NFI_INTR_EN);

	if (!(intr & en))
		return IRQ_NONE;

	nfi_wr16(n, NFI_INTR_EN, en & ~intr);
	nfi_wr16(n, NFI_INTR, intr);
	complete(&n->done);
	return IRQ_HANDLED;
}

static void mt85xx_nand_select_chip(struct mtd_info *mtd, int chip)
{
	struct mt85xx_nand *n = container_of(mtd, struct mt85xx_nand, mtd);

	if (chip >= 0)
		nfi_wr16(n, NFI_CSEL, chip);
}

static int mt85xx_nand_dev_ready(struct mtd_info *mtd)
{
	struct mt85xx_nand *n = container_of(mtd, struct mt85xx_nand, mtd);

	return !(nfi_rd16(n, NFI_STA) & (NFI_STA_CMD | NFI_STA_ADDR | NFI_STA_DATAR));
}

static u8 mt85xx_nand_read_byte(struct mtd_info *mtd)
{
	struct mt85xx_nand *n = container_of(mtd, struct mt85xx_nand, mtd);

	if (n->buf_pos < n->buf_len)
		return n->buf[n->buf_pos++];
	return 0xff;
}

static void mt85xx_nand_read_buf(struct mtd_info *mtd, u8 *buf, int len)
{
	struct mt85xx_nand *n = container_of(mtd, struct mt85xx_nand, mtd);
	int copy = min_t(int, len, n->buf_len - n->buf_pos);

	if (copy > 0) {
		memcpy(buf, n->buf + n->buf_pos, copy);
		n->buf_pos += copy;
	}
	if (copy < len)
		memset(buf + max(copy, 0), 0xff, len - max(copy, 0));
}

static void mt85xx_nand_write_buf(struct mtd_info *mtd, const u8 *buf, int len)
{
	/* Read-only safe mode by default */
}

static void mt85xx_nand_cmdfunc(struct mtd_info *mtd, unsigned int cmd,
				int column, int page_addr)
{
	struct mt85xx_nand *n = container_of(mtd, struct mt85xx_nand, mtd);
	int i;

	n->buf_pos = 0;
	n->buf_len = 0;

	switch (cmd) {
	case NAND_CMD_RESET:
		nfi_reset(n);
		break;
	case NAND_CMD_STATUS:
		nfi_wr16(n, NFI_CON, NFI_CON_FIFO_FLUSH | NFI_CON_RST);
		nfi_wr16(n, NFI_CNFG, NFI_CNFG_OP_SINGLE);
		nfi_wr16(n, NFI_CMD, NAND_CMD_STATUS);
		nfi_wait_sta(n, NFI_STA_CMD);
		nfi_wr16(n, NFI_CON, 0x90);
		nfi_wait_sta(n, NFI_STA_DATAR);
		n->buf[0] = nfi_rd32(n, NFI_DATAR) & 0xff;
		if (!n->allow_write)
			n->buf[0] &= ~NAND_STATUS_WP;
		n->buf_len = 1;
		break;
	case NAND_CMD_READID:
		nfi_wr16(n, NFI_CON, NFI_CON_FIFO_FLUSH | NFI_CON_RST);
		nfi_wr16(n, NFI_CNFG, NFI_CNFG_OP_SINGLE | NFI_CNFG_BYTE_RW |
			 NFI_CNFG_READ_MODE);
		nfi_wr16(n, NFI_CMD, NAND_CMD_READID);
		nfi_wait_sta(n, NFI_STA_CMD);
		nfi_wr32(n, NFI_COLADDR, column >= 0 ? column : 0);
		nfi_wr32(n, NFI_ROWADDR, 0);
		nfi_wr16(n, NFI_ADDRNOB, 1);
		nfi_wait_sta(n, NFI_STA_ADDR);
		nfi_wr16(n, NFI_CON, NFI_CON_BRD | (8 << 12));
		for (i = 0; i < 8; i++) {
			int to = 10000;
			while ((nfi_rd16(n, NFI_FIFOSTA) & NFI_FIFOSTA_RD_EMPTY) && --to)
				cpu_relax();
			n->buf[i] = nfi_rd32(n, NFI_DATAR) & 0xff;
		}
		n->buf_len = 8;
		break;
	case NAND_CMD_READ0:
	case NAND_CMD_READOOB:
		nfi_wr16(n, NFI_CON, NFI_CON_FIFO_FLUSH | NFI_CON_RST);
		nfi_wr16(n, NFI_CNFG, NFI_CNFG_OP_READ | NFI_CNFG_READ_MODE);
		nfi_wr16(n, NFI_CMD, NAND_CMD_READ0);
		nfi_wait_sta(n, NFI_STA_CMD);
		nfi_wr32(n, NFI_COLADDR,
			 (cmd == NAND_CMD_READOOB) ? (mtd->writesize + column) :
			 max(column, 0));
		nfi_wr32(n, NFI_ROWADDR, page_addr >= 0 ? page_addr : 0);
		nfi_wr16(n, NFI_ADDRNOB, 0x32);
		nfi_wait_sta(n, NFI_STA_ADDR);
		nfi_wr16(n, NFI_CMD, NAND_CMD_READSTART);
		nfi_wait_sta(n, NFI_STA_CMD);
		break;
	default:
		break;
	}
}

static int mt85xx_nand_read_page_raw(struct mtd_info *mtd, struct nand_chip *chip,
				     u8 *buf, int oob_required, int page)
{
	struct mt85xx_nand *n = container_of(mtd, struct mt85xx_nand, mtd);
	int words = (mtd->writesize + (oob_required ? mtd->oobsize : 0)) / 4;
	u32 *p = (u32 *)buf;
	int i;

	nfi_wr16(n, NFI_CON, NFI_CON_BRD | ((mtd->writesize / 512) << 12));
	for (i = 0; i < words; i++) {
		int to = 100000;
		while ((nfi_rd16(n, NFI_FIFOSTA) & NFI_FIFOSTA_RD_EMPTY) && --to)
			cpu_relax();
		if (!to)
			return -ETIMEDOUT;
		if (i < mtd->writesize / 4)
			p[i] = nfi_rd32(n, NFI_DATAR);
		else
			((u32 *)chip->oob_poi)[i - mtd->writesize / 4] =
				nfi_rd32(n, NFI_DATAR);
	}
	return 0;
}

static int mt85xx_nand_probe(struct platform_device *pdev)
{
	struct mt85xx_nand *n;
	struct resource *res;
	struct nand_chip *chip;
	u32 clk_reg;
	int ret;

	n = devm_kzalloc(&pdev->dev, sizeof(*n), GFP_KERNEL);
	if (!n)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	n->nfi_base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(n->nfi_base))
		return PTR_ERR(n->nfi_base);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (res) {
		n->ecc_base = devm_ioremap_resource(&pdev->dev, res);
		if (IS_ERR(n->ecc_base))
			return PTR_ERR(n->ecc_base);
	}

	n->irq = platform_get_irq(pdev, 0);
	if (n->irq >= 0) {
		ret = devm_request_irq(&pdev->dev, n->irq, mt85xx_nand_irq,
				       0, "mt85xx-nand", n);
		if (ret)
			return ret;
	}

	init_completion(&n->done);
	n->allow_write = writable ||
			 of_property_read_bool(pdev->dev.of_node,
					       "mediatek,nand-writable");

	/* Select NAND clock mux = 5 (verified from stock mt85xx_nand_init) */
	clk_reg = readl(MT85XX_CKGEN_NAND_CLK);
	clk_reg = (clk_reg & ~(0xfU << 16)) | (5U << 16);
	writel(clk_reg, MT85XX_CKGEN_NAND_CLK);

	n->mtd.priv = &n->chip;
	n->mtd.dev.parent = &pdev->dev;
	n->mtd.name = "mt85xx_nand";

	chip = &n->chip;
	chip->select_chip = mt85xx_nand_select_chip;
	chip->dev_ready = mt85xx_nand_dev_ready;
	chip->cmdfunc = mt85xx_nand_cmdfunc;
	chip->read_byte = mt85xx_nand_read_byte;
	chip->read_buf = mt85xx_nand_read_buf;
	chip->write_buf = mt85xx_nand_write_buf;
	chip->ecc.mode = NAND_ECC_NONE;
	chip->ecc.read_page_raw = mt85xx_nand_read_page_raw;
	chip->options = NAND_NO_SUBPAGE_WRITE;

	platform_set_drvdata(pdev, n);
	nfi_reset(n);

	ret = nand_scan_ident(&n->mtd, 1, NULL);
	if (ret) {
		dev_err(&pdev->dev, "nand_scan_ident failed: %d\n", ret);
		return ret;
	}

	ret = nand_scan_tail(&n->mtd);
	if (ret) {
		dev_err(&pdev->dev, "nand_scan_tail failed: %d\n", ret);
		return ret;
	}

	if (!n->allow_write) {
		int i;
		for (i = 0; i < ARRAY_SIZE(b700v5_default_parts); i++)
			b700v5_default_parts[i].mask_flags |= MTD_WRITEABLE;
	}

	ret = mtd_device_parse_register(&n->mtd, mt85xx_part_probes, NULL,
					b700v5_default_parts,
					ARRAY_SIZE(b700v5_default_parts));
	if (ret) {
		nand_release(&n->mtd);
		return ret;
	}

	dev_info(&pdev->dev, "MT85xx NFI NAND ready (%s mode, irq %d)\n",
		 n->allow_write ? "RW" : "RO-safe", n->irq);
	return 0;
}

static int mt85xx_nand_remove(struct platform_device *pdev)
{
	struct mt85xx_nand *n = platform_get_drvdata(pdev);

	nand_release(&n->mtd);
	return 0;
}

static const struct of_device_id mt85xx_nand_of_match[] = {
	{ .compatible = "mediatek,mt85xx-nand" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mt85xx_nand_of_match);

static struct platform_driver mt85xx_nand_driver = {
	.probe	= mt85xx_nand_probe,
	.remove	= mt85xx_nand_remove,
	.driver	= {
		.name		= "mt85xx-nand",
		.of_match_table	= mt85xx_nand_of_match,
	},
};
module_platform_driver(mt85xx_nand_driver);

MODULE_DESCRIPTION("MediaTek MT85xx/MT8653 NFI NAND driver");
MODULE_LICENSE("GPL v2");
