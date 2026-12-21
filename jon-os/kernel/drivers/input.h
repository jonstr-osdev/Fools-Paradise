/*************************************************************************************//*
/
/ JON-STR 03-16-2026
/  - Shared input subsystem
/  - Mouse coordinate tracking, event posting, USB/PS2 detection orchestration
/
*//*************************************************************************************/

#ifndef INPUT_H
#define INPUT_H

#include "../lang/lang.h"
#include <stdbool.h>
#include <stdint.h>

/* input source tracking */
#define INPUT_SRC_NONE  0
#define INPUT_SRC_USB   1
#define INPUT_SRC_PS2   2

typedef struct {
    i32  x;
    i32  y;
    u32  screen_width;
    u32  screen_height;
    u8   current_source;
    bool usb_mouse_active;
    bool ps2_mouse_active;
    bool mouse_captured;
} input_state_t;

void input_init(u32 screen_width, u32 screen_height);
void input_mouse_delta(i32 dx, i32 dy);
void input_mouse_button(u8 button, bool pressed);
void input_mouse_buttons(uint8_t *prev, uint8_t cur);
void input_mouse_scroll(i32 delta);
i32  input_mouse_x(void);
i32  input_mouse_y(void);
void input_mouse_set_pos(i32 x, i32 y);
void input_mouse_set_captured(bool captured);
bool input_mouse_is_captured(void);
void input_detect_and_init(void);
void input_notify_usb_disconnect(void);
void input_notify_usb_connect(void);
void input_notify_controller_dead(void);
bool input_ps2_mouse_enabled(void);
u8   input_get_source(void);

#endif /* INPUT_H */