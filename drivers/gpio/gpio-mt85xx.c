/*
 * MediaTek MT85xx / MT8653 GPIO controller driver (ZTE ZXV10 B700V5)
 *
 * Register layout verified from stock Linux 2.6.35 kernel1.img and
 * U-Boot-2009.08 (boot_(3).img):
 *   CKGEN (pins 0..86, bank = pin / 32, bit = pin % 32):
 *     DIR : ckgen + 0x180 + bank * 4  (1 = output, 0 = input)
 *     OUT : ckgen + 0x1a0 + bank * 4
 *     IN  : ckgen + 0x1c0 + bank * 4
 *   PDWNC (pins 87..113, bit = pin - 87):
 *     IN  : pdwnc + 0x0d0
 *     DIR : pdwnc + 0x0d4             (1 = output, 0 = input)
 *     OUT : pdwnc + 0x0d8
 *     Pinmux to GPIO:
 *       bit <= 8 : pdwnc + 0x0f8 &= ~BIT(bit)
 *       bit <= 3 : pdwnc + 0x0fc |=  BIT(bit)
 *       pin 94/95: pdwnc + 0x108 &= ~BIT(bit), pdwnc + 0x048 &= ~0x01100000U
 *       all      : pdwnc + 0x0f4 |=  BIT(bit)
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/gpio.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>

#define MT85XX_GPIO_NGPIO	114
#define MT85XX_CKGEN_MAX_PIN	86

#define CKGEN_GPIO_DIR(b)	(0x180 + ((b) * 4))
#define CKGEN_GPIO_OUT(b)	(0x1a0 + ((b) * 4))
#define CKGEN_GPIO_IN(b)	(0x1c0 + ((b) * 4))

#define PDWNC_GPIO_IN		0x0d0
#define PDWNC_GPIO_DIR		0x0d4
#define PDWNC_GPIO_OUT		0x0d8
#define PDWNC_PINMUX_F4		0x0f4
#define PDWNC_PINMUX_F8		0x0f8
#define PDWNC_PINMUX_FC		0x0fc
#define PDWNC_PINMUX_108	0x108
#define PDWNC_PINMUX_48		0x048

struct mt85xx_pmx_entry {
	u16 id;
	u16 conflict_val;
	u16 reg_off;
	u8 shift;
	u8 mask;
};

struct mt85xx_gpio {
	struct gpio_chip chip;
	void __iomem *ckgen;
	void __iomem *pdwnc;
	spinlock_t lock;
};

static struct mt85xx_gpio *mt85xx_gpio_inst;

/* Exact pinmux conflict entries verified from boot_(3).img & kernel1.img */
#define PMX_E(id_, val_, off_, sh_, m_) \
	{ .id = (id_), .conflict_val = (val_), .reg_off = (off_), .shift = (sh_), .mask = (m_) }

static const struct mt85xx_pmx_entry pmx_pin2[] = {
	PMX_E(27, 1, 0x0c0, 27, 0x01),
	PMX_E(40, 1, 0x0c4,  8, 0x07),
	PMX_E(59, 1, 0x0c4, 27, 0x0f),
	PMX_E(76, 1, 0x0c8, 12, 0x0f),
	PMX_E(88, 1, 0x0c8, 24, 0x0f),
	PMX_E(92, 1, 0x0c8, 28, 0x0f),
	PMX_E(152, 1, 0x0d0, 24, 0x1f),
	PMX_E(340, 1, 0x288, 20, 0x07),
};

static const struct mt85xx_pmx_entry pmx_pin3[] = {
	PMX_E(2, 1, 0x0c0,  2, 0x03),
	PMX_E(27, 1, 0x0c0, 27, 0x01),
	PMX_E(59, 1, 0x0c4, 27, 0x0f),
	PMX_E(80, 1, 0x0c8, 16, 0x0f),
	PMX_E(88, 4, 0x0c8, 24, 0x0f),
	PMX_E(92, 1, 0x0c8, 28, 0x0f),
	PMX_E(100, 1, 0x0cc,  4, 0x01),
	PMX_E(152, 5, 0x0d0, 24, 0x1f),
	PMX_E(336, 1, 0x288, 16, 0x07),
	PMX_E(88, 1, 0x0c8, 24, 0x0f),
	PMX_E(152, 2, 0x0d0, 24, 0x1f),
};

static const struct mt85xx_pmx_entry pmx_pin4[] = {
	PMX_E(12, 2, 0x0c0, 12, 0x03),
	PMX_E(23, 1, 0x0c0, 23, 0x07),
	PMX_E(27, 1, 0x0c0, 27, 0x01),
	PMX_E(88, 3, 0x0c8, 24, 0x0f),
	PMX_E(92, 2, 0x0c8, 28, 0x0f),
	PMX_E(100, 1, 0x0cc,  4, 0x01),
	PMX_E(152, 3, 0x0d0, 24, 0x1f),
	PMX_E(348, 2, 0x288, 28, 0x07),
};

static const struct mt85xx_pmx_entry pmx_pin5[] = {
	PMX_E(27, 1, 0x0c0, 27, 0x01),
	PMX_E(59, 2, 0x0c4, 27, 0x0f),
	PMX_E(76, 2, 0x0c8, 12, 0x0f),
	PMX_E(88, 3, 0x0c8, 24, 0x0f),
	PMX_E(92, 2, 0x0c8, 28, 0x0f),
	PMX_E(100, 1, 0x0cc,  4, 0x01),
	PMX_E(152, 4, 0x0d0, 24, 0x1f),
	PMX_E(181, 2, 0x0d4, 21, 0x03),
	PMX_E(344, 2, 0x288, 24, 0x07),
};

static const struct mt85xx_pmx_entry pmx_pin6[] = {
	PMX_E(27, 1, 0x0c0, 27, 0x01),
	PMX_E(80, 2, 0x0c8, 16, 0x0f),
	PMX_E(84, 1, 0x0c8, 20, 0x07),
	PMX_E(88, 4, 0x0c8, 24, 0x0f),
	PMX_E(100, 1, 0x0cc,  4, 0x01),
	PMX_E(152, 5, 0x0d0, 24, 0x1f),
	PMX_E(178, 2, 0x0d4, 18, 0x03),
	PMX_E(340, 2, 0x288, 20, 0x07),
};

static const struct mt85xx_pmx_entry pmx_pin7[] = {
	PMX_E(23, 2, 0x0c0, 23, 0x07),
	PMX_E(27, 1, 0x0c0, 27, 0x01),
	PMX_E(84, 1, 0x0c8, 20, 0x07),
	PMX_E(88, 4, 0x0c8, 24, 0x0f),
	PMX_E(100, 1, 0x0cc,  4, 0x01),
	PMX_E(152, 6, 0x0d0, 24, 0x1f),
	PMX_E(175, 2, 0x0d4, 15, 0x03),
	PMX_E(336, 2, 0x288, 16, 0x07),
};

static const struct mt85xx_pmx_entry pmx_pin65[] = {
	PMX_E(20, 1, 0x0c0, 20, 0x01),
	PMX_E(29, 1, 0x0c0, 29, 0x01),
	PMX_E(39, 1, 0x0c4,  7, 0x01),
	PMX_E(58, 1, 0x0c4, 26, 0x01),
	PMX_E(59, 6, 0x0c4, 27, 0x0f),
	PMX_E(88, 10, 0x0c8, 24, 0x0f),
	PMX_E(92, 6, 0x0c8, 28, 0x0f),
	PMX_E(99, 1, 0x0cc,  3, 0x01),
	PMX_E(152, 11, 0x0d0, 24, 0x1f),
	PMX_E(348, 5, 0x288, 28, 0x07),
};

static void mt85xx_clear_pmx_table(void __iomem *ckgen,
				   const struct mt85xx_pmx_entry *tbl,
				   size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		u32 reg = readl(ckgen + tbl[i].reg_off);
		u32 cur = (reg >> tbl[i].shift) & tbl[i].mask;

		if (cur == tbl[i].conflict_val) {
			u32 next = (cur == 0) ? 1 : 0;

			reg &= ~((u32)tbl[i].mask << tbl[i].shift);
			reg |= (next & tbl[i].mask) << tbl[i].shift;
			writel(reg, ckgen + tbl[i].reg_off);
		}
	}
}

static void mt85xx_gpio_pinmux_locked(struct mt85xx_gpio *g, unsigned int pin)
{
	if (pin <= MT85XX_CKGEN_MAX_PIN) {
		switch (pin) {
		case 2:
			mt85xx_clear_pmx_table(g->ckgen, pmx_pin2, ARRAY_SIZE(pmx_pin2));
			break;
		case 3:
			mt85xx_clear_pmx_table(g->ckgen, pmx_pin3, ARRAY_SIZE(pmx_pin3));
			break;
		case 4:
			mt85xx_clear_pmx_table(g->ckgen, pmx_pin4, ARRAY_SIZE(pmx_pin4));
			break;
		case 5:
			mt85xx_clear_pmx_table(g->ckgen, pmx_pin5, ARRAY_SIZE(pmx_pin5));
			break;
		case 6:
			mt85xx_clear_pmx_table(g->ckgen, pmx_pin6, ARRAY_SIZE(pmx_pin6));
			break;
		case 7:
			mt85xx_clear_pmx_table(g->ckgen, pmx_pin7, ARRAY_SIZE(pmx_pin7));
			break;
		case 65:
			mt85xx_clear_pmx_table(g->ckgen, pmx_pin65, ARRAY_SIZE(pmx_pin65));
			break;
		default:
			break;
		}
	} else {
		u32 bit = pin - 87;
		u32 mask = BIT(bit);

		if (bit <= 8) {
			writel(readl(g->pdwnc + PDWNC_PINMUX_F8) & ~mask,
			       g->pdwnc + PDWNC_PINMUX_F8);
			if (bit <= 3)
				writel(readl(g->pdwnc + PDWNC_PINMUX_FC) | mask,
				       g->pdwnc + PDWNC_PINMUX_FC);
		}
		if (pin == 94 || pin == 95) {
			writel(readl(g->pdwnc + PDWNC_PINMUX_108) & ~mask,
			       g->pdwnc + PDWNC_PINMUX_108);
			writel(readl(g->pdwnc + PDWNC_PINMUX_48) & ~0x01100000U,
			       g->pdwnc + PDWNC_PINMUX_48);
		}
		writel(readl(g->pdwnc + PDWNC_PINMUX_F4) | mask,
		       g->pdwnc + PDWNC_PINMUX_F4);
	}
}

static void mt85xx_gpio_set_val_locked(struct mt85xx_gpio *g,
				       unsigned int pin, int val)
{
	void __iomem *reg;
	u32 bit, v;

	if (pin <= MT85XX_CKGEN_MAX_PIN) {
		reg = g->ckgen + CKGEN_GPIO_OUT(pin >> 5);
		bit = BIT(pin & 31);
	} else {
		reg = g->pdwnc + PDWNC_GPIO_OUT;
		bit = BIT(pin - 87);
	}
	v = readl(reg);
	if (val)
		v |= bit;
	else
		v &= ~bit;
	writel(v, reg);
}

static void mt85xx_gpio_set_dir_locked(struct mt85xx_gpio *g,
				       unsigned int pin, int out)
{
	void __iomem *reg;
	u32 bit, v;

	if (pin <= MT85XX_CKGEN_MAX_PIN) {
		reg = g->ckgen + CKGEN_GPIO_DIR(pin >> 5);
		bit = BIT(pin & 31);
	} else {
		reg = g->pdwnc + PDWNC_GPIO_DIR;
		bit = BIT(pin - 87);
	}
	v = readl(reg);
	if (out)
		v |= bit;
	else
		v &= ~bit;
	writel(v, reg);
}

/* Direct helper for board drivers (e.g. musb-mt85xx VBUS power) */
int mt85xx_gpio_set_output(unsigned int pin, int val)
{
	struct mt85xx_gpio *g = mt85xx_gpio_inst;
	unsigned long flags;

	if (pin >= MT85XX_GPIO_NGPIO)
		return -EINVAL;
	if (!g) {
		void __iomem *ckgen = IOMEM(0xfd000000UL);
		void __iomem *pdwnc = IOMEM(0xfd024000UL);
		struct mt85xx_gpio tmp = { .ckgen = ckgen, .pdwnc = pdwnc };

		mt85xx_gpio_pinmux_locked(&tmp, pin);
		mt85xx_gpio_set_val_locked(&tmp, pin, val);
		mt85xx_gpio_set_dir_locked(&tmp, pin, 1);
		return 0;
	}

	spin_lock_irqsave(&g->lock, flags);
	mt85xx_gpio_pinmux_locked(g, pin);
	mt85xx_gpio_set_val_locked(g, pin, val);
	mt85xx_gpio_set_dir_locked(g, pin, 1);
	spin_unlock_irqrestore(&g->lock, flags);
	return 0;
}
EXPORT_SYMBOL_GPL(mt85xx_gpio_set_output);

static int mt85xx_gpio_get(struct gpio_chip *chip, unsigned int offset)
{
	struct mt85xx_gpio *g = container_of(chip, struct mt85xx_gpio, chip);
	void __iomem *reg;
	u32 bit;

	if (offset <= MT85XX_CKGEN_MAX_PIN) {
		reg = g->ckgen + CKGEN_GPIO_IN(offset >> 5);
		bit = BIT(offset & 31);
	} else {
		reg = g->pdwnc + PDWNC_GPIO_IN;
		bit = BIT(offset - 87);
	}
	return !!(readl(reg) & bit);
}

static void mt85xx_gpio_set(struct gpio_chip *chip, unsigned int offset, int val)
{
	struct mt85xx_gpio *g = container_of(chip, struct mt85xx_gpio, chip);
	unsigned long flags;

	spin_lock_irqsave(&g->lock, flags);
	mt85xx_gpio_set_val_locked(g, offset, val);
	spin_unlock_irqrestore(&g->lock, flags);
}

static int mt85xx_gpio_dir_in(struct gpio_chip *chip, unsigned int offset)
{
	struct mt85xx_gpio *g = container_of(chip, struct mt85xx_gpio, chip);
	unsigned long flags;

	spin_lock_irqsave(&g->lock, flags);
	mt85xx_gpio_pinmux_locked(g, offset);
	mt85xx_gpio_set_dir_locked(g, offset, 0);
	spin_unlock_irqrestore(&g->lock, flags);
	return 0;
}

static int mt85xx_gpio_dir_out(struct gpio_chip *chip, unsigned int offset, int val)
{
	struct mt85xx_gpio *g = container_of(chip, struct mt85xx_gpio, chip);
	unsigned long flags;

	spin_lock_irqsave(&g->lock, flags);
	mt85xx_gpio_pinmux_locked(g, offset);
	mt85xx_gpio_set_val_locked(g, offset, val);
	mt85xx_gpio_set_dir_locked(g, offset, 1);
	spin_unlock_irqrestore(&g->lock, flags);
	return 0;
}

static int mt85xx_gpio_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct mt85xx_gpio *g;
	int ret;

	g = devm_kzalloc(&pdev->dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;

	/* Use of_iomap to avoid overlapping resource conflicts with intc/timer */
	g->ckgen = of_iomap(np, 0);
	g->pdwnc = of_iomap(np, 1);
	if (!g->ckgen || !g->pdwnc)
		return -ENOMEM;

	spin_lock_init(&g->lock);
	g->chip.label = "mt85xx-gpio";
	g->chip.dev = &pdev->dev;
	g->chip.of_node = np;
	g->chip.owner = THIS_MODULE;
	g->chip.base = 0;
	g->chip.ngpio = MT85XX_GPIO_NGPIO;
	g->chip.get = mt85xx_gpio_get;
	g->chip.set = mt85xx_gpio_set;
	g->chip.direction_input = mt85xx_gpio_dir_in;
	g->chip.direction_output = mt85xx_gpio_dir_out;

	ret = gpiochip_add(&g->chip);
	if (ret) {
		dev_err(&pdev->dev, "gpiochip_add failed: %d\n", ret);
		return ret;
	}

	mt85xx_gpio_inst = g;
	platform_set_drvdata(pdev, g);
	dev_info(&pdev->dev, "MT85xx GPIO registered (%d GPIOs, CKGEN+PDWNC)\n",
		 MT85XX_GPIO_NGPIO);
	return 0;
}

static const struct of_device_id mt85xx_gpio_of_match[] = {
	{ .compatible = "mediatek,mt85xx-gpio" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mt85xx_gpio_of_match);

static struct platform_driver mt85xx_gpio_driver = {
	.probe	= mt85xx_gpio_probe,
	.driver	= {
		.name		= "mt85xx-gpio",
		.of_match_table	= mt85xx_gpio_of_match,
	},
};
module_platform_driver(mt85xx_gpio_driver);

MODULE_DESCRIPTION("MediaTek MT85xx/MT8653 GPIO driver");
MODULE_LICENSE("GPL v2");
