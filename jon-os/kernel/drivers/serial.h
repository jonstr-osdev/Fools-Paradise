/*************************************************************************************//*
/
/ JON-STR 06-2025
/  - COM1 UART 16550A serial driver -- 115200 baud, 8N1, output-only
/
*//*************************************************************************************/

#ifndef SERIAL_H
#define SERIAL_H

#define COM1_PORT   0x3F8

void serial_init(void);
void serial_putchar(char c);
void serial_puts(const char *s);
void dbg_log(const char *s);

#endif /* SERIAL_H */
