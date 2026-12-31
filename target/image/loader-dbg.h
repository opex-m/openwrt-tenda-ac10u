/* SPDX-License-Identifier: GPL-2.0-only
 *
 * Minimal UART progress output for the A2004MU first-stage loader.
 *
 * The generic lzma-loader is silent, so a boot that stops after the bootloader's
 * "Jump to image start=0x80a00000..." line gives no way to tell a slow
 * decompression apart from a hang. These milestones mirror the stock loader's
 * "decompressing kernel:" / "done" markers.
 *
 * Register layout was recovered from the stock first-stage loader's own putc
 * (disassembled from the stock image, RAM 0x80a00e40..0x80a00e80):
 *
 *     lui  a1, 0xb814 ; ori a1, a1, 0x7014     ; a1 = LSR  = 0xb8147014
 *   1:lbu  a2, 0(a1)  ; andi a2, a2, 0x20      ; THRE bit  = 0x20
 *     beq  a2, zero, 1b                        ; wait for THRE
 *     lui  v0, 0xb814 ; ori v0, v0, 0x7024     ; v0 = THR  = 0xb8147024
 *     sb   a0, 0(v0)                           ; write char
 *
 * Note THR is at base+0x24, NOT the standard 16550 base+0x00. The bootloader
 * has already configured the UART, so this only polls THRE and writes THR --
 * no re-init, no clock maths. Accesses are byte-wide to match the stock loader.
 */
#ifndef A2004MU_LOADER_DBG_H
#define A2004MU_LOADER_DBG_H

#define DBG_UART_LSR (*(volatile unsigned char *)0xb8147014u)
#define DBG_UART_THR (*(volatile unsigned char *)0xb8147024u)
#define DBG_UART_LSR_THRE 0x20u

static inline void dbg_putc(char c)
{
	while ((DBG_UART_LSR & DBG_UART_LSR_THRE) == 0)
		;
	DBG_UART_THR = (unsigned char)c;
}

static inline void dbg_puts(const char *s)
{
	while (*s) {
		if (*s == '\n')
			dbg_putc('\r');
		dbg_putc(*s++);
	}
}

#endif /* A2004MU_LOADER_DBG_H */
