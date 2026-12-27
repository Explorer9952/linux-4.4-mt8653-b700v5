/*
 * Timer clockevent & 64-bit clocksource driver for MediaTek MT85xx / MT8653
 *
 *   BIM Timer0 (clockevent): 0x70008060, IRQ 27, +0x00 limit, +0x18 ctrl
 *   BIM 64-bit Timer0 (clocksource): 0x70008728 LO, +0x04 HI, +0x08 EN
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/clockchips.h>
#include <linux/clocksource.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/sched_clock.h>

extern u32 mt85xx_get_bus_clock(void);

#define BIM_IRQST0		0x30
#define BIM_IRQEN0		0x34
#define BIM_IRQCL0		0x38
#define BIM_T0_IRQ_BIT		BIT(27)

#define T0_LMT			0x00
#define T0_CTL			0x18
#define T0_CTL_ENABLE		BIT(0)
#define T0_CTL_AUTORELOAD	BIT(1)

#define T64_LO			0x00
#define T64_HI			0x04
#define T64_EN			0x08

static void __iomem *mt85xx_bim_base;
static void __iomem *mt85xx_t0_base;
static void __iomem *mt85xx_t64_base;
static u32 mt85xx_timer_rate;

static u64 mt85xx_read_t64(void)
{
	u32 hi, lo, hi2;

	do {
		hi = readl_relaxed(mt85xx_t64_base + T64_HI);
		lo = readl_relaxed(mt85xx_t64_base + T64_LO);
		hi2 = readl_relaxed(mt85xx_t64_base + T64_HI);
	} while (hi != hi2);

	return ((u64)hi << 32) | lo;
}

static cycle_t mt85xx_clocksource_read(struct clocksource *cs)
{
	return mt85xx_read_t64();
}

static u64 notrace mt85xx_sched_clock_read(void)
{
	return mt85xx_read_t64();
}

static struct clocksource mt85xx_cs = {
	.name	= "mt85xx_t64",
	.rating	= 300,
	.read	= mt85xx_clocksource_read,
	.mask	= CLOCKSOURCE_MASK(64),
	.flags	= CLOCK_SOURCE_IS_CONTINUOUS,
};

static int mt85xx_clkevt_shutdown(struct clock_event_device *evt)
{
	writel_relaxed(0, mt85xx_t0_base + T0_CTL);
	return 0;
}

static int mt85xx_clkevt_set_periodic(struct clock_event_device *evt)
{
	u32 val = readl_relaxed(mt85xx_bim_base + BIM_IRQEN0);

	writel_relaxed(mt85xx_timer_rate / HZ, mt85xx_t0_base + T0_LMT);
	writel_relaxed(T0_CTL_ENABLE | T0_CTL_AUTORELOAD, mt85xx_t0_base + T0_CTL);
	writel_relaxed(val | BIM_T0_IRQ_BIT, mt85xx_bim_base + BIM_IRQEN0);
	return 0;
}

static int mt85xx_clkevt_set_oneshot(struct clock_event_device *evt)
{
	u32 val = readl_relaxed(mt85xx_bim_base + BIM_IRQEN0);

	writel_relaxed(T0_CTL_ENABLE, mt85xx_t0_base + T0_CTL);
	writel_relaxed(val | BIM_T0_IRQ_BIT, mt85xx_bim_base + BIM_IRQEN0);
	return 0;
}

static int mt85xx_clkevt_next_event(unsigned long delta,
				    struct clock_event_device *evt)
{
	u32 ctl = readl_relaxed(mt85xx_t0_base + T0_CTL);

	writel_relaxed(delta, mt85xx_t0_base + T0_LMT);
	writel_relaxed(ctl | T0_CTL_ENABLE, mt85xx_t0_base + T0_CTL);
	return 0;
}

static struct clock_event_device mt85xx_clkevt = {
	.name			= "mt85xx_timer0",
	.features		= CLOCK_EVT_FEAT_PERIODIC | CLOCK_EVT_FEAT_ONESHOT,
	.rating			= 300,
	.set_state_shutdown	= mt85xx_clkevt_shutdown,
	.set_state_periodic	= mt85xx_clkevt_set_periodic,
	.set_state_oneshot	= mt85xx_clkevt_set_oneshot,
	.set_next_event		= mt85xx_clkevt_next_event,
};

static irqreturn_t mt85xx_timer_irq(int irq, void *dev_id)
{
	struct clock_event_device *evt = dev_id;

	writel_relaxed(BIM_T0_IRQ_BIT, mt85xx_bim_base + BIM_IRQCL0);
	writel_relaxed(BIM_T0_IRQ_BIT, mt85xx_bim_base + BIM_IRQST0);

	if (evt->event_handler)
		evt->event_handler(evt);
	return IRQ_HANDLED;
}

static struct irqaction mt85xx_timer_irqaction = {
	.name		= "mt85xx_timer0",
	.flags		= IRQF_TIMER | IRQF_IRQPOLL,
	.handler	= mt85xx_timer_irq,
	.dev_id		= &mt85xx_clkevt,
};

static void __init mt85xx_timer_init(struct device_node *np)
{
	int irq, ret;
	u32 cs_rate;

	mt85xx_bim_base = of_iomap(np, 0);
	if (!mt85xx_bim_base)
		panic("mt85xx-timer: failed to map BIM registers\n");
	mt85xx_t0_base = mt85xx_bim_base + 0x60;
	mt85xx_t64_base = mt85xx_bim_base + 0x728;

	if (of_property_read_u32(np, "clock-frequency", &mt85xx_timer_rate))
		mt85xx_timer_rate = mt85xx_get_bus_clock();

	cs_rate = mt85xx_timer_rate;

	/* Reset & enable 64-bit free-running timer for clocksource/sched_clock */
	writel_relaxed(0, mt85xx_t64_base + T64_EN);
	writel_relaxed(0, mt85xx_t64_base + T64_LO);
	writel_relaxed(0, mt85xx_t64_base + T64_HI);
	writel_relaxed(1, mt85xx_t64_base + T64_EN);

	ret = clocksource_register_hz(&mt85xx_cs, cs_rate);
	if (ret)
		pr_err("mt85xx-timer: failed to register clocksource: %d\n", ret);

	sched_clock_register(mt85xx_sched_clock_read, 64, cs_rate);

	/* Stop timer0 and register IRQ */
	writel_relaxed(0, mt85xx_t0_base + T0_CTL);
	irq = irq_of_parse_and_map(np, 0);
	if (!irq)
		panic("mt85xx-timer: missing IRQ\n");

	ret = setup_irq(irq, &mt85xx_timer_irqaction);
	if (ret)
		panic("mt85xx-timer: setup_irq(%d) failed: %d\n", irq, ret);

	mt85xx_clkevt.cpumask = cpumask_of(0);
	mt85xx_clkevt.irq = irq;
	clockevents_config_and_register(&mt85xx_clkevt, mt85xx_timer_rate,
					0x10, 0xffffffff);

	pr_info("mt85xx-timer: rate=%u Hz, irq=%d\n", mt85xx_timer_rate, irq);
}
CLOCKSOURCE_OF_DECLARE(mt85xx_timer, "mediatek,mt85xx-timer", mt85xx_timer_init);
