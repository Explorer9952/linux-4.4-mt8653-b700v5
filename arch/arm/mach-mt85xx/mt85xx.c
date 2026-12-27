/*
 * MediaTek MT85xx / MT8653 (ZTE ZXV10 B700V5) machine support
 *
 * Register map and clock calculations reverse-engineered from stock
 * Linux 2.6.35 kernel1.img and U-Boot 2009.08 dump.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/of_platform.h>
#include <linux/reboot.h>

#include <asm/mach/arch.h>
#include <asm/mach/map.h>
#include <asm/hardware/cache-l2x0.h>

#define MT85XX_IO_PHYS		0x70000000UL
#define MT85XX_IO_VIRT		0xfd000000UL
#define MT85XX_IO_SIZE		SZ_16M

#define MT85XX_L2C_PHYS		0x50000000UL
#define MT85XX_L2C_VIRT		0xfe000000UL
#define MT85XX_L2C_SIZE		SZ_8K

#define MT85XX_CKGEN_BASE	IOMEM(MT85XX_IO_VIRT + 0x00000)
#define MT85XX_PDWNC_BASE	IOMEM(MT85XX_IO_VIRT + 0x24000)

/* CKGEN registers */
#define CKGEN_SYSPLL1		0x18
#define CKGEN_SYSPLL2		0x30
#define CKGEN_BUS_CLK_CFG	0x7c

/* PDWNC watchdog reset registers */
#define PDWNC_WDT_RST_CTL	0x04
#define PDWNC_WDT_VAL		0x08
#define PDWNC_WDT_KEY		0x164

static struct map_desc mt85xx_io_desc[] __initdata = {
	{
		.virtual	= MT85XX_IO_VIRT,
		.pfn		= __phys_to_pfn(MT85XX_IO_PHYS),
		.length		= MT85XX_IO_SIZE,
		.type		= MT_DEVICE,
	},
	{
		.virtual	= MT85XX_L2C_VIRT,
		.pfn		= __phys_to_pfn(MT85XX_L2C_PHYS),
		.length		= MT85XX_L2C_SIZE,
		.type		= MT_DEVICE,
	},
};

static inline u32 mt85xx_pll_div(u32 idx)
{
	return (idx <= 1) ? (idx + 1) : 4;
}

static u32 mt85xx_get_syspll1(void)
{
	u32 reg = readl(MT85XX_CKGEN_BASE + CKGEN_SYSPLL1);
	u32 mul2, prediv, postdiv, m;
	u64 freq;

	if (reg & 1)
		return 0;

	mul2 = mt85xx_pll_div((reg >> 14) & 0x3);
	prediv = mt85xx_pll_div((reg >> 8) & 0x3);
	postdiv = mt85xx_pll_div((reg >> 16) & 0x7);
	m = ((reg >> 1) & 0x7f) + 1;

	freq = 13500000ULL * m * mul2;
	do_div(freq, prediv);
	do_div(freq, postdiv);
	return (u32)freq;
}

static u32 mt85xx_get_syspll2(void)
{
	u32 reg = readl(MT85XX_CKGEN_BASE + CKGEN_SYSPLL2);
	u32 prediv, postdiv, m;
	u64 freq;

	if (reg & 1)
		return 0;

	prediv = mt85xx_pll_div((reg >> 8) & 0x3);
	postdiv = mt85xx_pll_div((reg >> 16) & 0x7);
	m = ((reg >> 1) & 0x7f) + 1;

	freq = 27000000ULL * m;
	do_div(freq, prediv);
	do_div(freq, postdiv);
	return (u32)freq;
}

u32 mt85xx_get_bus_clock(void)
{
	static u32 cached_clk;
	u32 sel, clk = 0;

	if (cached_clk)
		return cached_clk;

	sel = (readl(MT85XX_CKGEN_BASE + CKGEN_BUS_CLK_CFG) >> 28) & 0xf;
	switch (sel) {
	case 0:
		clk = 27000000U;
		break;
	case 2:
		clk = (mt85xx_get_syspll1() / 3U) * 2U;
		break;
	case 3:
		clk = mt85xx_get_syspll1() / 2U;
		break;
	case 4:
		clk = mt85xx_get_syspll1() / 3U;
		break;
	case 5:
		clk = mt85xx_get_syspll2() / 2U;
		break;
	default:
		pr_warn("mt85xx: unknown bus clock mux %u, assuming 135 MHz\n", sel);
		clk = 135000000U;
		break;
	}

	if (!clk) {
		pr_warn("mt85xx: bus clock read 0 (mux %u), assuming 135 MHz\n", sel);
		clk = 135000000U;
	}

	cached_clk = clk;
	pr_info("mt85xx: bus clock = %u Hz (mux=%u)\n", cached_clk, sel);
	return cached_clk;
}
EXPORT_SYMBOL_GPL(mt85xx_get_bus_clock);

static void __init mt85xx_map_io(void)
{
	iotable_init(mt85xx_io_desc, ARRAY_SIZE(mt85xx_io_desc));
}

static void mt85xx_restart(enum reboot_mode mode, const char *cmd)
{
	local_irq_disable();
	writel(0xbbbbbbbb, MT85XX_PDWNC_BASE + PDWNC_WDT_KEY);
	writel(0xffe00000, MT85XX_PDWNC_BASE + PDWNC_WDT_VAL);
	writel(1, MT85XX_PDWNC_BASE + PDWNC_WDT_RST_CTL);
	while (1)
		cpu_relax();
}

static void __init mt85xx_init_machine(void)
{
	pr_info("mt85xx: initializing ZTE B700V5 (MT8653)\n");
	of_platform_populate(NULL, of_default_bus_match_table, NULL, NULL);
}

static const char *const mt85xx_dt_compat[] __initconst = {
	"zte,b700v5",
	"mediatek,mt8653",
	"mediatek,mt8560",
	"mediatek,mt85xx",
	NULL
};

DT_MACHINE_START(MT85XX_DT, "MediaTek MT8653/MT85XX (ZTE B700V5)")
	.l2c_aux_val	= 0x02520000,
	.l2c_aux_mask	= 0xc0000fff,
	.map_io		= mt85xx_map_io,
	.init_machine	= mt85xx_init_machine,
	.restart	= mt85xx_restart,
	.dt_compat	= mt85xx_dt_compat,
MACHINE_END
