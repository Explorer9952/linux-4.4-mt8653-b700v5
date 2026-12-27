/*
 * Serial driver for MediaTek MT85xx / MT8653 UART0 (ttyMT0)
 *
 * Register layout verified from stock Linux 2.6.35 disassembly:
 *   +0x00 DATA   : RX read / TX write byte
 *   +0x04 STATUS : bit0 RX ready, bit1 TX ready, bit4/5 err, bit6 TX empty,
 *                  [11:5] | bit1 baudrate selector
 *   +0x0c INTEN  : 0xc0 RX/ERR IRQ enable, 0x20 TX empty IRQ enable
 *   +0x1c BUFCTL : 0x100 written on init
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/console.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/serial_core.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>

#define MT85XX_UART_NR		1
#define MT85XX_UART_NAME	"ttyMT"
#define MT85XX_UART_FIFO_SIZE	32

#define U0_DATA			0x00
#define U0_STAT			0x04
#define U0_INTEN		0x0c
#define U0_BUFCTL		0x1c

#define U0_STAT_RX_RDY		BIT(0)
#define U0_STAT_TX_RDY		BIT(1)
#define U0_STAT_FRAME_ERR	BIT(4)
#define U0_STAT_PARITY_ERR	BIT(5)
#define U0_STAT_TX_EMPTY	BIT(6)
#define U0_STAT_BAUD_MASK	(0xfe0U | BIT(1))

#define U0_INTEN_TX_EMPTY	0x20U
#define U0_INTEN_RX_EN		0xc0U

static struct uart_port mt85xx_uart_ports[MT85XX_UART_NR];

static inline u32 mt85xx_rd(struct uart_port *p, u32 off)
{
	return readl_relaxed(p->membase + off);
}

static inline void mt85xx_wr(struct uart_port *p, u32 off, u32 val)
{
	writel_relaxed(val, p->membase + off);
}

static unsigned int mt85xx_tx_empty(struct uart_port *p)
{
	return (mt85xx_rd(p, U0_STAT) & U0_STAT_TX_EMPTY) ? TIOCSER_TEMT : 0;
}

static void mt85xx_set_mctrl(struct uart_port *p, unsigned int mctrl)
{
}

static unsigned int mt85xx_get_mctrl(struct uart_port *p)
{
	return TIOCM_CTS | TIOCM_DSR | TIOCM_CAR;
}

static void mt85xx_stop_tx(struct uart_port *p)
{
	u32 inten = mt85xx_rd(p, U0_INTEN);

	mt85xx_wr(p, U0_INTEN, inten & ~U0_INTEN_TX_EMPTY);
}

static void mt85xx_start_tx(struct uart_port *p)
{
	u32 inten = mt85xx_rd(p, U0_INTEN);

	mt85xx_wr(p, U0_INTEN, inten | U0_INTEN_TX_EMPTY);
}

static void mt85xx_stop_rx(struct uart_port *p)
{
	u32 inten = mt85xx_rd(p, U0_INTEN);

	mt85xx_wr(p, U0_INTEN, inten & ~U0_INTEN_RX_EN);
}

static void mt85xx_break_ctl(struct uart_port *p, int break_state)
{
}

static void mt85xx_rx_chars(struct uart_port *p)
{
	unsigned int max_count = 64;
	unsigned int status;
	unsigned char ch, flag;

	while (max_count--) {
		status = mt85xx_rd(p, U0_STAT);
		if (!(status & U0_STAT_RX_RDY))
			break;

		ch = mt85xx_rd(p, U0_DATA) & 0xff;
		flag = TTY_NORMAL;
		p->icount.rx++;

		if (status & (U0_STAT_FRAME_ERR | U0_STAT_PARITY_ERR)) {
			if (status & U0_STAT_PARITY_ERR)
				p->icount.parity++;
			else
				p->icount.frame++;
			status &= p->read_status_mask;
			if (status & U0_STAT_PARITY_ERR)
				flag = TTY_PARITY;
			else if (status & U0_STAT_FRAME_ERR)
				flag = TTY_FRAME;
		}

		if (uart_handle_sysrq_char(p, ch))
			continue;

		uart_insert_char(p, status, 0, ch, flag);
	}

	spin_unlock(&p->lock);
	tty_flip_buffer_push(&p->state->port);
	spin_lock(&p->lock);
}

static void mt85xx_tx_chars(struct uart_port *p)
{
	struct circ_buf *xmit = &p->state->xmit;
	int count = p->fifosize;

	if (p->x_char) {
		while (!(mt85xx_rd(p, U0_STAT) & U0_STAT_TX_RDY))
			cpu_relax();
		mt85xx_wr(p, U0_DATA, p->x_char);
		p->icount.tx++;
		p->x_char = 0;
		return;
	}

	if (uart_circ_empty(xmit) || uart_tx_stopped(p)) {
		mt85xx_stop_tx(p);
		return;
	}

	do {
		if (!(mt85xx_rd(p, U0_STAT) & U0_STAT_TX_RDY))
			break;
		mt85xx_wr(p, U0_DATA, xmit->buf[xmit->tail]);
		xmit->tail = (xmit->tail + 1) & (UART_XMIT_SIZE - 1);
		p->icount.tx++;
		if (uart_circ_empty(xmit))
			break;
	} while (--count > 0);

	if (uart_circ_chars_pending(xmit) < WAKEUP_CHARS)
		uart_write_wakeup(p);

	if (uart_circ_empty(xmit))
		mt85xx_stop_tx(p);
}

static irqreturn_t mt85xx_uart_irq(int irq, void *dev_id)
{
	struct uart_port *p = dev_id;
	unsigned long flags;
	u32 status;

	spin_lock_irqsave(&p->lock, flags);
	status = mt85xx_rd(p, U0_STAT);
	if (status & U0_STAT_RX_RDY)
		mt85xx_rx_chars(p);
	if ((mt85xx_rd(p, U0_INTEN) & U0_INTEN_TX_EMPTY) &&
	    (status & (U0_STAT_TX_RDY | U0_STAT_TX_EMPTY)))
		mt85xx_tx_chars(p);
	spin_unlock_irqrestore(&p->lock, flags);

	return IRQ_HANDLED;
}

static int mt85xx_startup(struct uart_port *p)
{
	int ret;

	mt85xx_wr(p, U0_INTEN, 0);
	mt85xx_wr(p, U0_BUFCTL, 0x100);

	ret = request_irq(p->irq, mt85xx_uart_irq, IRQF_SHARED,
			  "mt85xx-uart", p);
	if (ret)
		return ret;

	mt85xx_wr(p, U0_INTEN, U0_INTEN_RX_EN);
	return 0;
}

static void mt85xx_shutdown(struct uart_port *p)
{
	mt85xx_wr(p, U0_INTEN, 0);
	free_irq(p->irq, p);
}

static void mt85xx_set_termios(struct uart_port *p, struct ktermios *termios,
			       struct ktermios *old)
{
	unsigned long flags;
	unsigned int baud;
	u32 stat, bsel;

	baud = uart_get_baud_rate(p, termios, old, 38400, 921600);
	switch (baud) {
	case 921600:
		bsel = 0x1e2;
		break;
	case 460800:
		bsel = 0x2e2;
		break;
	case 230400:
		bsel = 0x3e2;
		break;
	case 57600:
		bsel = 0x4e2;
		break;
	case 38400:
		bsel = 0x5e2;
		break;
	case 115200:
	default:
		baud = 115200;
		bsel = 0x0e2;
		break;
	}

	spin_lock_irqsave(&p->lock, flags);
	uart_update_timeout(p, termios->c_cflag, baud);

	p->read_status_mask = U0_STAT_RX_RDY;
	if (termios->c_iflag & INPCK)
		p->read_status_mask |= U0_STAT_FRAME_ERR | U0_STAT_PARITY_ERR;

	p->ignore_status_mask = 0;
	if (termios->c_iflag & IGNPAR)
		p->ignore_status_mask |= U0_STAT_FRAME_ERR | U0_STAT_PARITY_ERR;

	stat = mt85xx_rd(p, U0_STAT);
	stat = (stat & ~U0_STAT_BAUD_MASK) | bsel;
	mt85xx_wr(p, U0_STAT, stat);
	spin_unlock_irqrestore(&p->lock, flags);
}

static const char *mt85xx_type(struct uart_port *p)
{
	return (p->type == PORT_MT85XX) ? "MT85XX" : NULL;
}

static void mt85xx_release_port(struct uart_port *p)
{
}

static int mt85xx_request_port(struct uart_port *p)
{
	return 0;
}

static void mt85xx_config_port(struct uart_port *p, int flags)
{
	if (flags & UART_CONFIG_TYPE)
		p->type = PORT_MT85XX;
}

static int mt85xx_verify_port(struct uart_port *p, struct serial_struct *ser)
{
	if (ser->type != PORT_UNKNOWN && ser->type != PORT_MT85XX)
		return -EINVAL;
	return 0;
}

static const struct uart_ops mt85xx_uart_ops = {
	.tx_empty	= mt85xx_tx_empty,
	.set_mctrl	= mt85xx_set_mctrl,
	.get_mctrl	= mt85xx_get_mctrl,
	.stop_tx	= mt85xx_stop_tx,
	.start_tx	= mt85xx_start_tx,
	.stop_rx	= mt85xx_stop_rx,
	.break_ctl	= mt85xx_break_ctl,
	.startup	= mt85xx_startup,
	.shutdown	= mt85xx_shutdown,
	.set_termios	= mt85xx_set_termios,
	.type		= mt85xx_type,
	.release_port	= mt85xx_release_port,
	.request_port	= mt85xx_request_port,
	.config_port	= mt85xx_config_port,
	.verify_port	= mt85xx_verify_port,
};

#ifdef CONFIG_SERIAL_MT85XX_CONSOLE
static void mt85xx_console_putchar(struct uart_port *p, int ch)
{
	while (!(mt85xx_rd(p, U0_STAT) & U0_STAT_TX_RDY))
		cpu_relax();
	mt85xx_wr(p, U0_DATA, ch);
}

static void mt85xx_console_write(struct console *co, const char *s,
				 unsigned int count)
{
	struct uart_port *p = &mt85xx_uart_ports[co->index];
	unsigned long flags;
	u32 inten;
	int locked = 1;

	if (p->sysrq || oops_in_progress)
		locked = spin_trylock_irqsave(&p->lock, flags);
	else
		spin_lock_irqsave(&p->lock, flags);

	inten = mt85xx_rd(p, U0_INTEN);
	mt85xx_wr(p, U0_INTEN, inten & ~U0_INTEN_TX_EMPTY);

	uart_console_write(p, s, count, mt85xx_console_putchar);

	while (!(mt85xx_rd(p, U0_STAT) & U0_STAT_TX_RDY))
		cpu_relax();
	mt85xx_wr(p, U0_INTEN, inten);

	if (locked)
		spin_unlock_irqrestore(&p->lock, flags);
}

static int __init mt85xx_console_setup(struct console *co, char *options)
{
	struct uart_port *p;
	int baud = 115200, bits = 8, parity = 'n', flow = 'n';

	if (co->index < 0 || co->index >= MT85XX_UART_NR)
		return -EINVAL;

	p = &mt85xx_uart_ports[co->index];
	if (!p->membase)
		return -ENODEV;

	if (options)
		uart_parse_options(options, &baud, &parity, &bits, &flow);

	return uart_set_options(p, co, baud, parity, bits, flow);
}

static struct uart_driver mt85xx_uart_driver;
static struct console mt85xx_console = {
	.name	= MT85XX_UART_NAME,
	.write	= mt85xx_console_write,
	.device	= uart_console_device,
	.setup	= mt85xx_console_setup,
	.flags	= CON_PRINTBUFFER,
	.index	= -1,
	.data	= &mt85xx_uart_driver,
};

static void mt85xx_earlycon_write(struct console *co, const char *s,
				  unsigned int n)
{
	struct earlycon_device *dev = co->data;

	uart_console_write(&dev->port, s, n, mt85xx_console_putchar);
}

static int __init mt85xx_earlycon_setup(struct earlycon_device *device,
					const char *opt)
{
	if (!device->port.membase)
		return -ENODEV;
	device->con->write = mt85xx_earlycon_write;
	return 0;
}
OF_EARLYCON_DECLARE(mt85xx_uart, "mediatek,mt85xx-uart", mt85xx_earlycon_setup);

#define MT85XX_CONSOLE	(&mt85xx_console)
#else
#define MT85XX_CONSOLE	NULL
#endif

static struct uart_driver mt85xx_uart_driver = {
	.owner		= THIS_MODULE,
	.driver_name	= "mt85xx-uart",
	.dev_name	= MT85XX_UART_NAME,
	.nr		= MT85XX_UART_NR,
	.cons		= MT85XX_CONSOLE,
};

static int mt85xx_uart_probe(struct platform_device *pdev)
{
	struct uart_port *p;
	struct resource *res;
	int irq, ret, line = 0;

	if (pdev->dev.of_node) {
		int id = of_alias_get_id(pdev->dev.of_node, "serial");
		if (id >= 0)
			line = id;
	}
	if (line >= MT85XX_UART_NR)
		return -EINVAL;

	p = &mt85xx_uart_ports[line];
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	p->membase = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(p->membase))
		return PTR_ERR(p->membase);

	p->mapbase = res->start;
	p->irq = irq;
	p->line = line;
	p->iotype = UPIO_MEM;
	p->fifosize = MT85XX_UART_FIFO_SIZE;
	p->ops = &mt85xx_uart_ops;
	p->flags = UPF_BOOT_AUTOCONF;
	p->dev = &pdev->dev;
	p->uartclk = 14745600;
	spin_lock_init(&p->lock);

	platform_set_drvdata(pdev, p);
	ret = uart_add_one_port(&mt85xx_uart_driver, p);
	if (ret)
		return ret;

	dev_info(&pdev->dev, "MT85xx UART%d at %pR (irq %d)\n",
		 line, res, irq);
	return 0;
}

static int mt85xx_uart_remove(struct platform_device *pdev)
{
	struct uart_port *p = platform_get_drvdata(pdev);

	return uart_remove_one_port(&mt85xx_uart_driver, p);
}

static const struct of_device_id mt85xx_uart_of_match[] = {
	{ .compatible = "mediatek,mt85xx-uart" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mt85xx_uart_of_match);

static struct platform_driver mt85xx_uart_platform_driver = {
	.probe	= mt85xx_uart_probe,
	.remove	= mt85xx_uart_remove,
	.driver	= {
		.name		= "mt85xx-uart",
		.of_match_table	= mt85xx_uart_of_match,
	},
};

static int __init mt85xx_uart_init(void)
{
	int ret;

	ret = uart_register_driver(&mt85xx_uart_driver);
	if (ret)
		return ret;

	ret = platform_driver_register(&mt85xx_uart_platform_driver);
	if (ret)
		uart_unregister_driver(&mt85xx_uart_driver);
	return ret;
}

static void __exit mt85xx_uart_exit(void)
{
	platform_driver_unregister(&mt85xx_uart_platform_driver);
	uart_unregister_driver(&mt85xx_uart_driver);
}

module_init(mt85xx_uart_init);
module_exit(mt85xx_uart_exit);

MODULE_DESCRIPTION("MediaTek MT85xx/MT8653 UART driver");
MODULE_LICENSE("GPL v2");
