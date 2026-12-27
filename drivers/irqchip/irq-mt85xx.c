/*
 * Interrupt controller driver for MediaTek MT85xx / MT8653 (BIM + PDWNC)
 *
 * 128 IRQs across 4 32-bit banks:
 *   Bank 0 (0..31):   BIM +0x030 (ST), +0x034 (EN), +0x038 (CL)
 *   Bank 1 (32..63):  BIM +0x138 (ST), +0x13c (EN), +0x140 (CL)
 *   Bank 2 (64..95):  BIM +0x154 (ST), +0x158 (EN), +0x15c (CL)
 *   Bank 3 (96..127): PDWNC +0x140 (ST), +0x144 (EN), +0x148 (CL)
 *                     cascaded via BIM Bank 1 bit 20 (IRQ 52).
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/init.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/spinlock.h>

#include <asm/exception.h>

#define MT85XX_NR_IRQS		128

#define BIM_IRQST0		0x030
#define BIM_IRQEN0		0x034
#define BIM_IRQCL0		0x038

#define BIM_IRQST1		0x138
#define BIM_IRQEN1		0x13c
#define BIM_IRQCL1		0x140
#define BIM_PDWNC_IRQ_BIT	BIT(20)
#define BIM_PDWNC_IRQ_NUM	52

#define BIM_IRQST2		0x154
#define BIM_IRQEN2		0x158
#define BIM_IRQCL2		0x15c

#define PDWNC_IRQST		0x140
#define PDWNC_IRQEN		0x144
#define PDWNC_IRQCL		0x148

struct mt85xx_intc {
	void __iomem *bim_base;
	void __iomem *pdwnc_base;
	struct irq_domain *domain;
	raw_spinlock_t lock;
};

static struct mt85xx_intc mt85xx_ic;

static void mt85xx_irq_mask(struct irq_data *d)
{
	unsigned long flags;
	u32 hw = d->hwirq;
	u32 val;

	raw_spin_lock_irqsave(&mt85xx_ic.lock, flags);
	if (hw < 32) {
		val = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQEN0);
		writel_relaxed(val & ~BIT(hw), mt85xx_ic.bim_base + BIM_IRQEN0);
	} else if (hw < 64) {
		val = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQEN1);
		writel_relaxed(val & ~BIT(hw - 32), mt85xx_ic.bim_base + BIM_IRQEN1);
	} else if (hw < 96) {
		val = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQEN2);
		writel_relaxed(val & ~BIT(hw - 64), mt85xx_ic.bim_base + BIM_IRQEN2);
	} else if (hw < 128 && mt85xx_ic.pdwnc_base) {
		val = readl_relaxed(mt85xx_ic.pdwnc_base + PDWNC_IRQEN);
		val &= ~BIT(hw - 96);
		writel_relaxed(val, mt85xx_ic.pdwnc_base + PDWNC_IRQEN);
		if (!val) {
			val = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQEN1);
			writel_relaxed(val & ~BIM_PDWNC_IRQ_BIT,
				       mt85xx_ic.bim_base + BIM_IRQEN1);
		}
	}
	raw_spin_unlock_irqrestore(&mt85xx_ic.lock, flags);
}

static void mt85xx_irq_unmask(struct irq_data *d)
{
	unsigned long flags;
	u32 hw = d->hwirq;
	u32 val;

	raw_spin_lock_irqsave(&mt85xx_ic.lock, flags);
	if (hw < 32) {
		val = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQEN0);
		writel_relaxed(val | BIT(hw), mt85xx_ic.bim_base + BIM_IRQEN0);
	} else if (hw < 64) {
		val = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQEN1);
		writel_relaxed(val | BIT(hw - 32), mt85xx_ic.bim_base + BIM_IRQEN1);
	} else if (hw < 96) {
		val = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQEN2);
		writel_relaxed(val | BIT(hw - 64), mt85xx_ic.bim_base + BIM_IRQEN2);
	} else if (hw < 128 && mt85xx_ic.pdwnc_base) {
		val = readl_relaxed(mt85xx_ic.pdwnc_base + PDWNC_IRQEN);
		writel_relaxed(val | BIT(hw - 96), mt85xx_ic.pdwnc_base + PDWNC_IRQEN);
		val = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQEN1);
		writel_relaxed(val | BIM_PDWNC_IRQ_BIT,
			       mt85xx_ic.bim_base + BIM_IRQEN1);
	}
	raw_spin_unlock_irqrestore(&mt85xx_ic.lock, flags);
}

static void mt85xx_irq_ack(struct irq_data *d)
{
	unsigned long flags;
	u32 hw = d->hwirq;
	u32 bit;

	raw_spin_lock_irqsave(&mt85xx_ic.lock, flags);
	if (hw < 32) {
		bit = BIT(hw);
		writel_relaxed(bit, mt85xx_ic.bim_base + BIM_IRQCL0);
		writel_relaxed(bit, mt85xx_ic.bim_base + BIM_IRQST0);
	} else if (hw < 64) {
		bit = BIT(hw - 32);
		writel_relaxed(bit, mt85xx_ic.bim_base + BIM_IRQCL1);
		writel_relaxed(bit, mt85xx_ic.bim_base + BIM_IRQST1);
	} else if (hw < 96) {
		bit = BIT(hw - 64);
		writel_relaxed(bit, mt85xx_ic.bim_base + BIM_IRQCL2);
		writel_relaxed(bit, mt85xx_ic.bim_base + BIM_IRQST2);
	} else if (hw < 128 && mt85xx_ic.pdwnc_base) {
		bit = BIT(hw - 96);
		writel_relaxed(bit, mt85xx_ic.pdwnc_base + PDWNC_IRQCL);
		writel_relaxed(bit, mt85xx_ic.pdwnc_base + PDWNC_IRQST);
		writel_relaxed(BIM_PDWNC_IRQ_BIT, mt85xx_ic.bim_base + BIM_IRQCL1);
		writel_relaxed(BIM_PDWNC_IRQ_BIT, mt85xx_ic.bim_base + BIM_IRQST1);
	}
	raw_spin_unlock_irqrestore(&mt85xx_ic.lock, flags);
}

static struct irq_chip mt85xx_irq_chip = {
	.name		= "mt85xx-bim",
	.irq_mask	= mt85xx_irq_mask,
	.irq_unmask	= mt85xx_irq_unmask,
	.irq_ack	= mt85xx_irq_ack,
	.irq_mask_ack	= mt85xx_irq_ack,
};

static void __exception_irq_entry mt85xx_handle_irq(struct pt_regs *regs)
{
	u32 st, en, pending, hw;

	/* Bank 0 (IRQ 0..31): stock prioritizes bit 17 (0x20000) */
	en = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQEN0);
	st = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQST0);
	pending = st & en;
	if (st & BIT(17))
		pending = st & BIT(17);
	if (pending) {
		hw = __fls(pending);
		handle_domain_irq(mt85xx_ic.domain, hw, regs);
		return;
	}

	/* Bank 1 (IRQ 32..63), bit 20 cascades PDWNC (IRQ 96..127) */
	en = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQEN1);
	st = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQST1);
	pending = st & en;
	if (pending) {
		hw = 32 + __fls(pending);
		if (hw == BIM_PDWNC_IRQ_NUM && mt85xx_ic.pdwnc_base) {
			u32 pst = readl_relaxed(mt85xx_ic.pdwnc_base + PDWNC_IRQST);
			u32 pen = readl_relaxed(mt85xx_ic.pdwnc_base + PDWNC_IRQEN);
			u32 pp = pst & pen;
			if (pp) {
				hw = 96 + __fls(pp);
				handle_domain_irq(mt85xx_ic.domain, hw, regs);
			}
			return;
		}
		handle_domain_irq(mt85xx_ic.domain, hw, regs);
		return;
	}

	/* Bank 2 (IRQ 64..95) */
	en = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQEN2);
	st = readl_relaxed(mt85xx_ic.bim_base + BIM_IRQST2);
	pending = st & en;
	if (pending) {
		hw = 64 + __fls(pending);
		handle_domain_irq(mt85xx_ic.domain, hw, regs);
	}
}

static int mt85xx_irq_domain_map(struct irq_domain *d, unsigned int irq,
				 irq_hw_number_t hw)
{
	irq_set_chip_and_handler(irq, &mt85xx_irq_chip, handle_level_irq);
	irq_set_probe(irq);
	return 0;
}

static const struct irq_domain_ops mt85xx_irq_domain_ops = {
	.map	= mt85xx_irq_domain_map,
	.xlate	= irq_domain_xlate_onecell,
};

static int __init mt85xx_of_intc_init(struct device_node *node,
				      struct device_node *parent)
{
	mt85xx_ic.bim_base = of_iomap(node, 0);
	if (!mt85xx_ic.bim_base) {
		pr_err("mt85xx-intc: failed to map BIM registers\n");
		return -ENOMEM;
	}

	mt85xx_ic.pdwnc_base = of_iomap(node, 1);
	if (!mt85xx_ic.pdwnc_base)
		pr_warn("mt85xx-intc: PDWNC registers not mapped (IRQs 96..127 disabled)\n");

	raw_spin_lock_init(&mt85xx_ic.lock);

	/* Mask and clear all BIM IRQs */
	writel_relaxed(0, mt85xx_ic.bim_base + BIM_IRQEN0);
	writel_relaxed(0, mt85xx_ic.bim_base + BIM_IRQEN1);
	writel_relaxed(0, mt85xx_ic.bim_base + BIM_IRQEN2);
	writel_relaxed(~0U, mt85xx_ic.bim_base + BIM_IRQCL0);
	writel_relaxed(~0U, mt85xx_ic.bim_base + BIM_IRQST0);
	writel_relaxed(~0U, mt85xx_ic.bim_base + BIM_IRQCL1);
	writel_relaxed(~0U, mt85xx_ic.bim_base + BIM_IRQST1);
	writel_relaxed(~0U, mt85xx_ic.bim_base + BIM_IRQCL2);
	writel_relaxed(~0U, mt85xx_ic.bim_base + BIM_IRQST2);

	if (mt85xx_ic.pdwnc_base) {
		writel_relaxed(0, mt85xx_ic.pdwnc_base + PDWNC_IRQEN);
		writel_relaxed(~0U, mt85xx_ic.pdwnc_base + PDWNC_IRQCL);
		writel_relaxed(~0U, mt85xx_ic.pdwnc_base + PDWNC_IRQST);
	}

	mt85xx_ic.domain = irq_domain_add_linear(node, MT85XX_NR_IRQS,
						 &mt85xx_irq_domain_ops,
						 &mt85xx_ic);
	if (!mt85xx_ic.domain) {
		pr_err("mt85xx-intc: failed to allocate irq_domain\n");
		return -ENOMEM;
	}

	set_handle_irq(mt85xx_handle_irq);
	pr_info("mt85xx-intc: initialized %u IRQs (BIM+PDWNC)\n", MT85XX_NR_IRQS);
	return 0;
}
IRQCHIP_DECLARE(mt85xx_intc, "mediatek,mt85xx-intc", mt85xx_of_intc_init);
