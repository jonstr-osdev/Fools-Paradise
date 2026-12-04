/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - PS/2 Mouse driver header
/
*//*************************************************************************************/

#ifndef MOUSE_H
#define MOUSE_H

void mouse_init(unsigned int s_width, unsigned int s_height);
int  mouse_get_x(void);
int  mouse_get_y(void);

#endif /* MOUSE_H */
