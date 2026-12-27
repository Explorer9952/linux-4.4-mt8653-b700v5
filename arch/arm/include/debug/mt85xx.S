/*
 * Debugging macro include header for MediaTek MT85xx / MT8653 UART0
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#define MT85XX_UART_DATA	0x00
#define MT85XX_UART_STAT	0x04
#define MT85XX_UART_TX_RDY	(1 << 1)

		.macro	addruart, rp, rv, tmp
		ldr	\rp, =CONFIG_DEBUG_UART_PHYS
		ldr	\rv, =CONFIG_DEBUG_UART_VIRT
		.endm

		.macro	senduart, rd, rx
		str	\rd, [\rx, #MT85XX_UART_DATA]
		.endm

		.macro	waituart, rd, rx
1001:		ldr	\rd, [\rx, #MT85XX_UART_STAT]
		tst	\rd, #MT85XX_UART_TX_RDY
		beq	1001b
		.endm

		.macro	busyuart, rd, rx
1002:		ldr	\rd, [\rx, #MT85XX_UART_STAT]
		tst	\rd, #MT85XX_UART_TX_RDY
		beq	1002b
		.endm
