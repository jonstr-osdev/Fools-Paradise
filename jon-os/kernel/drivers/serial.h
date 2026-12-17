/*************************************************************************************//*
/
/ JON-STR 06-2025
/  - COM1 UART 16550A serial driver -- 115200 baud, 8N1, output-only
/
*//*************************************************************************************/

#ifndef SERIAL_H
#define SERIAL_H

#include <stdint.h>

#define COM1_PORT   0x3F8
#define DBG_RING_SIZE 65536U

void     serial_init(void);
void     serial_putchar(char c);
void     serial_puts(const char *s);
void     dbg_log(const char *s);
void     dbg_ring_putc(char c);
uint32_t dbg_ring_read(uint8_t *dst, uint32_t max, uint64_t *cursor);
uint32_t dbg_ring_snapshot(uint8_t *dst, uint32_t max, uint64_t *cursor);
uint32_t dbg_ring_tail(uint8_t *dst, uint32_t max);

#endif /* SERIAL_H */
