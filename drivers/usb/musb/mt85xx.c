/*
 * MediaTek MT85xx / MT8653 MUSB (Mentor HDRC) glue driver
 *
 * Verified from stock Linux 2.6.35 kernel1.img (MUC_hcd_probe / MUC_Irq /
 * MGC_LoadFifo / MGC_UnloadFifo):
 *   Port 0: MAC 0x7000e000, PHY 0x70049800, IRQ 22
 *   Port 1: MAC 0x7003c000, PHY 0x70049900, IRQ 85
 *   Port 2: MAC 0x7000f000, PHY 0x70049a00, IRQ 82
 *   - All MMIO writes MUST be 32-bit aligned (RMW with W1C guards for
 *     INTRTX @ 0x000[31:16], INTRRX @ 0x004[15:0], INTRUSB @ 0x008[23:16]).
 *   - FIFO reads/writes are ALWAYS 32-bit, with MAC+0x690 controlling width:
 *     2 = 32-bit, 1 = 16-bit tail, 0 = 8-bit tail.
 *   - PHY init: +0x68 (bit14 pulse, clr bit18), +0x6c (0x3e2c),
 *               +0x10 (bits 18:16 = 5), +0x00 (bits 30:28 = 2),
 *               +0x04 (|3), +0x10 (0x5503), +0x18 (0xc0000).
 *   - MAC+0x74: set bit 7 and clear bit 6 via 32-bit RMW.
 *   - MTK level1 interrupt enable at MAC+0xa4 = 0x2f.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/usb/musb.h>
#include <linux/usb/usb_phy_generic.h>

#include "musb_core.h"

#define MT85XX_MUSB_L1_EN	0x0a4
#define MT85XX_MUSB_L1_EN_VAL	0x2fU
#define MT85XX_MUSB_DEVCTL	0x060
#define MT85XX_MUSB_PHY_LINE	0x074
#define MT85XX_MUSB_FIFO_WIDTH	0x690
#define MT85XX_MUSB_RXTOG	0x080
#define MT85XX_MUSB_TXTOG	0x084
#define MT85XX_CKGEN_USB_CLK	IOMEM(0xfd00007cUL)

extern int mt85xx_gpio_set_output(unsigned int pin, int val);

static bool mt85xx_usb_vbus_done;
static DEFINE_MUTEX(mt85xx_usb_vbus_lock);

static void mt85xx_usb_enable_vbus(void)
{
	static const unsigned int vbus_pins[] = { 2, 3, 7, 65 };
	int i;

	mutex_lock(&mt85xx_usb_vbus_lock);
	if (!mt85xx_usb_vbus_done) {
		/* Enable USB clock gate (verified from U-Boot 0x1e03fef0) */
		writel(readl(MT85XX_CKGEN_USB_CLK) | BIT(16),
		       MT85XX_CKGEN_USB_CLK);
		/* Pulse USB VBUS GPIOs LOW->HIGH so warm reboots reset devices */
		for (i = 0; i < ARRAY_SIZE(vbus_pins); i++)
			mt85xx_gpio_set_output(vbus_pins[i], 0);
		msleep(50);
		for (i = 0; i < ARRAY_SIZE(vbus_pins); i++)
			mt85xx_gpio_set_output(vbus_pins[i], 1);
		msleep(50);
		mt85xx_usb_vbus_done = true;
	}
	mutex_unlock(&mt85xx_usb_vbus_lock);
}

static void mt85xx_musb_writeb(void __iomem *addr, unsigned offset, u8 data)
{
	unsigned long flags;
	unsigned long ptr = (unsigned long)addr + offset;
	void __iomem *aligned = (void __iomem *)(ptr & ~3UL);
	unsigned int shift = (ptr & 3U) * 8U;
	u32 reg = (unsigned long)aligned & 0xfffU;
	u32 val;

	local_irq_save(flags);
	val = __raw_readl(aligned);
	if (reg == 0x000U && (ptr & 3U) < 2U)
		val &= 0x0000ffffU;
	else if (reg == 0x004U && (ptr & 3U) >= 2U)
		val &= 0xffff0000U;
	else if (reg == 0x008U && (ptr & 3U) != 2U)
		val &= ~0x00ff0000U;
	val = (val & ~(0xffU << shift)) | ((u32)data << shift);
	__raw_writel(val, aligned);
	local_irq_restore(flags);
}

static u16 mt85xx_musb_readw(const void __iomem *addr, unsigned offset)
{
	unsigned long ptr = (unsigned long)addr + offset;
	u32 reg = ptr & 0xfffU;
	u16 val = __raw_readw(addr + offset);

	if (reg == 0x012U || reg == 0x016U) {
		const void __iomem *mbase = (const void __iomem *)(ptr & ~0xfffUL);
		u8 ep = __raw_readb(mbase + MUSB_INDEX);

		if (ep > 0) {
			if (reg == 0x012U) {
				u32 tog = __raw_readl(mbase + MT85XX_MUSB_TXTOG);

				if (tog & BIT(ep))
					val |= MUSB_TXCSR_H_DATATOGGLE;
				else
					val &= ~MUSB_TXCSR_H_DATATOGGLE;
			} else {
				u32 tog = __raw_readl(mbase + MT85XX_MUSB_RXTOG);

				if (tog & BIT(ep))
					val |= MUSB_RXCSR_H_DATATOGGLE;
				else
					val &= ~MUSB_RXCSR_H_DATATOGGLE;
			}
		}
	}
	return val;
}

static void mt85xx_musb_writew(void __iomem *addr, unsigned offset, u16 data)
{
	unsigned long flags;
	unsigned long ptr = (unsigned long)addr + offset;
	void __iomem *aligned = (void __iomem *)(ptr & ~3UL);
	unsigned int shift = (ptr & 3U) * 8U;
	u32 reg = (unsigned long)aligned & 0xfffU;
	u32 exact = ptr & 0xfffU;
	u32 val;

	local_irq_save(flags);
	if (exact == 0x012U && (data & MUSB_TXCSR_H_WR_DATATOGGLE)) {
		void __iomem *mbase = (void __iomem *)(ptr & ~0xfffUL);
		u8 ep = __raw_readb(mbase + MUSB_INDEX);

		if (ep > 0) {
			u32 bit = 1U << ep;
			u32 tog = (data & MUSB_TXCSR_H_DATATOGGLE) ? bit : 0U;

			__raw_writel(tog | (bit << 16), mbase + MT85XX_MUSB_TXTOG);
			__raw_writel(tog, mbase + MT85XX_MUSB_TXTOG);
		}
		data &= ~(MUSB_TXCSR_H_WR_DATATOGGLE | MUSB_TXCSR_H_DATATOGGLE);
	} else if (exact == 0x016U && (data & MUSB_RXCSR_H_WR_DATATOGGLE)) {
		void __iomem *mbase = (void __iomem *)(ptr & ~0xfffUL);
		u8 ep = __raw_readb(mbase + MUSB_INDEX);

		if (ep > 0) {
			u32 bit = 1U << ep;
			u32 tog = (data & MUSB_RXCSR_H_DATATOGGLE) ? bit : 0U;

			__raw_writel(tog | (bit << 16), mbase + MT85XX_MUSB_RXTOG);
			__raw_writel(tog, mbase + MT85XX_MUSB_RXTOG);
		}
		data &= ~(MUSB_RXCSR_H_WR_DATATOGGLE | MUSB_RXCSR_H_DATATOGGLE);
	}
	val = __raw_readl(aligned);
	if (reg == 0x000U && (ptr & 3U) == 0U)
		val &= 0x0000ffffU;
	else if (reg == 0x004U && (ptr & 3U) == 2U)
		val &= 0xffff0000U;
	else if (reg == 0x008U)
		val &= ~0x00ff0000U;
	val = (val & ~(0xffffU << shift)) | ((u32)data << shift);
	__raw_writel(val, aligned);
	local_irq_restore(flags);
}

static void mt85xx_musb_write_fifo(struct musb_hw_ep *hw_ep, u16 len,
				   const u8 *src)
{
	struct musb *musb = hw_ep->musb;
	void __iomem *fifo = hw_ep->fifo;
	void __iomem *mregs = musb->mregs;
	u32 val;

	if (unlikely(len == 0))
		return;

	while (len >= 4) {
		if (likely(((unsigned long)src & 3UL) == 0))
			val = *(const u32 *)src;
		else
			memcpy(&val, src, 4);
		writel(val, fifo);
		src += 4;
		len -= 4;
	}

	if (len >= 2) {
		val = 0;
		memcpy(&val, src, 2);
		writel(1, mregs + MT85XX_MUSB_FIFO_WIDTH);
		writel(val, fifo);
		src += 2;
		len -= 2;
	}

	if (len == 1) {
		val = *src;
		writel(0, mregs + MT85XX_MUSB_FIFO_WIDTH);
		writel(val, fifo);
	}

	writel(2, mregs + MT85XX_MUSB_FIFO_WIDTH);
}

static void mt85xx_musb_read_fifo(struct musb_hw_ep *hw_ep, u16 len, u8 *dst)
{
	struct musb *musb = hw_ep->musb;
	void __iomem *fifo = hw_ep->fifo;
	void __iomem *mregs = musb->mregs;
	u32 val;

	if (unlikely(len == 0))
		return;

	while (len >= 4) {
		val = readl(fifo);
		if (likely(((unsigned long)dst & 3UL) == 0))
			*(u32 *)dst = val;
		else
			memcpy(dst, &val, 4);
		dst += 4;
		len -= 4;
	}

	if (len >= 2) {
		writel(1, mregs + MT85XX_MUSB_FIFO_WIDTH);
		val = readl(fifo);
		memcpy(dst, &val, 2);
		dst += 2;
		len -= 2;
	}

	if (len == 1) {
		writel(0, mregs + MT85XX_MUSB_FIFO_WIDTH);
		val = readl(fifo);
		*dst = (u8)val;
	}

	writel(2, mregs + MT85XX_MUSB_FIFO_WIDTH);
}

struct mt85xx_musb_glue {
	struct device *dev;
	struct platform_device *musb;
	void __iomem *phy_base;
};

static struct platform_device *mt85xx_nop_phy;
static int mt85xx_nop_refs;
static DEFINE_MUTEX(mt85xx_nop_lock);

static void mt85xx_usb_phy_init(void __iomem *phy)
{
	u32 val;

	if (!phy)
		return;

	val = readl(phy + 0x68);
	writel(val | BIT(14), phy + 0x68);
	msleep(1);
	val = readl(phy + 0x68);
	writel(val & ~BIT(14), phy + 0x68);

	val = readl(phy + 0x6c);
	val = (val & ~0x3f3fU) | 0x3e2cU;
	writel(val, phy + 0x6c);

	val = readl(phy + 0x68);
	writel(val & ~BIT(18), phy + 0x68);

	val = readl(phy + 0x10);
	val = (val & ~0x70000U) | 0x50000U;
	writel(val, phy + 0x10);

	val = readl(phy + 0x00);
	val = (val & ~0x70000000U) | 0x20000000U;
	writel(val, phy + 0x00);

	val = readl(phy + 0x04);
	writel(val | 0x3U, phy + 0x04);

	val = readl(phy + 0x10);
	val = (val & ~0x7707U) | 0x5503U;
	writel(val, phy + 0x10);

	val = readl(phy + 0x18);
	val = (val & ~0xf0000U) | 0xc0000U;
	writel(val, phy + 0x18);
}

static irqreturn_t mt85xx_musb_interrupt(int irq, void *hci)
{
	struct musb *musb = hci;
	irqreturn_t ret = IRQ_NONE;
	unsigned long flags;

	spin_lock_irqsave(&musb->lock, flags);
	musb->int_usb = musb_readb(musb->mregs, MUSB_INTRUSB);
	musb->int_tx = musb_readw(musb->mregs, MUSB_INTRTX);
	musb->int_rx = musb_readw(musb->mregs, MUSB_INTRRX);

	/* MT85xx uses write-1-to-clear on interrupt status registers */
	if (musb->int_usb)
		musb_writeb(musb->mregs, MUSB_INTRUSB, musb->int_usb);
	if (musb->int_tx)
		musb_writew(musb->mregs, MUSB_INTRTX, musb->int_tx);
	if (musb->int_rx)
		musb_writew(musb->mregs, MUSB_INTRRX, musb->int_rx);

	/* Match stock MUC_Irq: mask status by enable registers */
	musb->int_usb &= musb_readb(musb->mregs, MUSB_INTRUSBE);
	musb->int_tx &= musb_readw(musb->mregs, MUSB_INTRTXE);
	musb->int_rx &= musb_readw(musb->mregs, MUSB_INTRRXE);

	if (musb->int_usb || musb->int_tx || musb->int_rx)
		ret = musb_interrupt(musb);
	spin_unlock_irqrestore(&musb->lock, flags);

	return ret;
}

static int mt85xx_musb_init(struct musb *musb)
{
	struct mt85xx_musb_glue *glue = dev_get_drvdata(musb->controller->parent);
	u32 line;
	u32 m200;

	mt85xx_usb_enable_vbus();
	mt85xx_usb_phy_init(glue->phy_base);

	mutex_lock(&mt85xx_nop_lock);
	if (!mt85xx_nop_phy)
		mt85xx_nop_phy = usb_phy_generic_register();
	mt85xx_nop_refs++;
	mutex_unlock(&mt85xx_nop_lock);

	musb->xceiv = usb_get_phy(USB_PHY_TYPE_USB2);
	musb->isr = mt85xx_musb_interrupt;

	/* Enable MT85xx USB MAC line state (set bit 7, clear bit 6) */
	line = readl(musb->mregs + MT85XX_MUSB_PHY_LINE);
	writel((line | 0x80U) & ~0x40U, musb->mregs + MT85XX_MUSB_PHY_LINE);

	/* Default FIFO access width = 32-bit */
	writel(2, musb->mregs + MT85XX_MUSB_FIFO_WIDTH);

	/* Enable L1 IRQs and MAC+0x200 init */
	writel(readl(musb->mregs + MT85XX_MUSB_L1_EN) | MT85XX_MUSB_L1_EN_VAL,
	       musb->mregs + MT85XX_MUSB_L1_EN);
	m200 = readl(musb->mregs + 0x200);
	writel((m200 & ~0xff0000U) | 0x0f0000U, musb->mregs + 0x200);
	msleep(10);

	return 0;
}

static int mt85xx_musb_exit(struct musb *musb)
{
	writel(readl(musb->mregs + MT85XX_MUSB_L1_EN) & ~MT85XX_MUSB_L1_EN_VAL,
	       musb->mregs + MT85XX_MUSB_L1_EN);
	if (musb->xceiv && !IS_ERR(musb->xceiv))
		usb_put_phy(musb->xceiv);

	mutex_lock(&mt85xx_nop_lock);
	if (mt85xx_nop_refs > 0 && --mt85xx_nop_refs == 0 &&
	    mt85xx_nop_phy && !IS_ERR(mt85xx_nop_phy)) {
		usb_phy_generic_unregister(mt85xx_nop_phy);
		mt85xx_nop_phy = NULL;
	}
	mutex_unlock(&mt85xx_nop_lock);
	return 0;
}

static void mt85xx_musb_set_vbus(struct musb *musb, int is_on)
{
	u8 devctl = musb_readb(musb->mregs, MUSB_DEVCTL);

	if (is_on)
		devctl |= MUSB_DEVCTL_SESSION;
	else
		devctl &= ~MUSB_DEVCTL_SESSION;
	musb_writeb(musb->mregs, MUSB_DEVCTL, devctl);
}

static u32 mt85xx_musb_busctl_offset(u8 epnum, u16 offset)
{
	return 0x480 + (0x08 * epnum) + offset;
}

static const struct musb_platform_ops mt85xx_musb_ops = {
	.quirks		= MUSB_INDEXED_EP,
	.fifo_mode	= 2,
	.busctl_offset	= mt85xx_musb_busctl_offset,
	.readw		= mt85xx_musb_readw,
	.writeb		= mt85xx_musb_writeb,
	.writew		= mt85xx_musb_writew,
	.read_fifo	= mt85xx_musb_read_fifo,
	.write_fifo	= mt85xx_musb_write_fifo,
	.init		= mt85xx_musb_init,
	.exit		= mt85xx_musb_exit,
	.set_vbus	= mt85xx_musb_set_vbus,
};

static struct musb_hdrc_config mt85xx_musb_config = {
	.multipoint	= true,
	.dyn_fifo	= true,
	.num_eps	= 8,
	.ram_bits	= 10,
};

static int mt85xx_musb_probe(struct platform_device *pdev)
{
	struct mt85xx_musb_glue *glue;
	struct musb_hdrc_platform_data pdata;
	struct platform_device *musb;
	struct resource *res;
	int ret;

	glue = devm_kzalloc(&pdev->dev, sizeof(*glue), GFP_KERNEL);
	if (!glue)
		return -ENOMEM;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (res) {
		glue->phy_base = devm_ioremap_resource(&pdev->dev, res);
		if (IS_ERR(glue->phy_base))
			return PTR_ERR(glue->phy_base);
	}

	glue->dev = &pdev->dev;
	platform_set_drvdata(pdev, glue);

	musb = platform_device_alloc("musb-hdrc", PLATFORM_DEVID_AUTO);
	if (!musb)
		return -ENOMEM;

	musb->dev.parent = &pdev->dev;
	musb->dev.dma_mask = &musb->dev.coherent_dma_mask;
	musb->dev.coherent_dma_mask = DMA_BIT_MASK(32);
	glue->musb = musb;

	memset(&pdata, 0, sizeof(pdata));
	pdata.mode = MUSB_HOST;
	pdata.config = &mt85xx_musb_config;
	pdata.platform_ops = &mt85xx_musb_ops;

	{
		struct resource res_arr[2];
		struct resource *mem = platform_get_resource(pdev, IORESOURCE_MEM, 0);
		struct resource *irq = platform_get_resource(pdev, IORESOURCE_IRQ, 0);

		if (!mem || !irq) {
			ret = -ENODEV;
			goto err_put;
		}
		res_arr[0] = *mem;
		res_arr[1] = *irq;
		res_arr[1].name = "mc";
		ret = platform_device_add_resources(musb, res_arr, 2);
		if (ret)
			goto err_put;
	}

	ret = platform_device_add_data(musb, &pdata, sizeof(pdata));
	if (ret)
		goto err_put;

	ret = platform_device_add(musb);
	if (ret)
		goto err_put;

	dev_info(&pdev->dev, "MT85xx MUSB host controller registered\n");
	return 0;

err_put:
	platform_device_put(musb);
	return ret;
}

static int mt85xx_musb_remove(struct platform_device *pdev)
{
	struct mt85xx_musb_glue *glue = platform_get_drvdata(pdev);

	platform_device_unregister(glue->musb);
	return 0;
}

static const struct of_device_id mt85xx_musb_of_match[] = {
	{ .compatible = "mediatek,mt85xx-musb" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mt85xx_musb_of_match);

static struct platform_driver mt85xx_musb_driver = {
	.probe	= mt85xx_musb_probe,
	.remove	= mt85xx_musb_remove,
	.driver	= {
		.name		= "musb-mt85xx",
		.of_match_table	= mt85xx_musb_of_match,
	},
};
module_platform_driver(mt85xx_musb_driver);

MODULE_DESCRIPTION("MediaTek MT85xx/MT8653 MUSB Host Glue Driver");
MODULE_LICENSE("GPL v2");
