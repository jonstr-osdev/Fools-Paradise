/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - PS/2 Mouse driver header
/
*//*************************************************************************************/

#ifndef MOUSE_H
#define MOUSE_H

#include <stdbool.h>
#include <stdint.h>

void mouse_init(unsigned int s_width, unsigned int s_height);
void mouse_disable(void);
int  mouse_get_x(void);
int  mouse_get_y(void);
bool mouse_irq_ready(void);
bool mouse_probing(void);
void mouse_rx_byte(uint8_t byte);
void mouse_set_reporting(bool enable);

#endif /* MOUSE_H */
