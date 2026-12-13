/*************************************************************************************//*
/
/ JON-STR 03-16-2026
/  - Shared input subsystem
/  - Mouse coordinate tracking, screen clamping, event posting, USB/PS2 detection
/
*//*************************************************************************************/

#include "input.h"
#include "keyboard.h"
#include "mouse.h"
#include "pci.h"
#include "usb.h"
#include "usb_hid.h"
#include "xhci.h"
#include "../dbg.h"
#include "../event/event.h"
#include "../video/console.h"
#include "../video/cursor.h"

static input_state_t input;

void input_init(u32 screen_width, u32 screen_height)
{
    input.x = 0;
    input.y = 0;
    input.screen_width = screen_width;
    input.screen_height = screen_height;
    input.current_source = INPUT_SRC_NONE;
    input.usb_mouse_active = false;
    input.ps2_mouse_active = false;

    dbg_printf("Input: init %dx%d\r\n", screen_width, screen_height);
}

static i32 accel_delta(i32 d)
{
    i32 a = (d < 0) ? -d : d;
    if (a <= 2)
    {
        return d;
    }
    if (a <= 6)
    {
        return (d * 3) / 2;
    }
    return d * 2;
}

void input_mouse_delta(i32 dx, i32 dy)
{
    event_t ev;
    i32 max_x = 0;
    i32 max_y = 0;

    dx = accel_delta(dx);
    dy = accel_delta(dy);

    input.x += dx;
    input.y += dy;

    if (input.screen_width > 0)
    {
        max_x = (i32)input.screen_width - 1;
    }
    if (input.screen_height > 0)
    {
        max_y = (i32)input.screen_height - 1;
    }

    if (input.x < 0)
    {
        input.x = 0;
    }
    if (input.x > max_x)
    {
        input.x = max_x;
    }
    if (input.y < 0)
    {
        input.y = 0;
    }
    if (input.y > max_y)
    {
        input.y = max_y;
    }

    ev.type = EV_MOUSE_MOVE;
    ev.mouse_move.x = input.x;
    ev.mouse_move.y = input.y;
    ev.mouse_move.dx = dx;
    ev.mouse_move.dy = dy;
    event_post_wm(&ev);
    cursor_update();
}

void input_mouse_button(u8 button, bool pressed)
{
    event_t ev;

    ev.type = EV_MOUSE_BUTTON;
    ev.mouse_button.button = button;
    ev.mouse_button.pressed = pressed ? 1 : 0;
    event_post_wm(&ev);
}

void input_mouse_scroll(i32 delta)
{
    event_t ev;

    ev.type = EV_MOUSE_SCROLL;
    ev.mouse_scroll.delta = (i8)delta;
    event_post_wm(&ev);
}

i32 input_mouse_x(void)
{
    return input.x;
}

i32 input_mouse_y(void)
{
    return input.y;
}

void input_detect_and_init(void)
{
    u32 screen_width = con_get_screen_width();
    u32 screen_height = con_get_screen_height();
    bool usb_ok = false;

    input_init(screen_width, screen_height);

    keyboard_init();
    dbg_serial("Input: keyboard initialized\r\n");

    pci_init();

    usb_ok = xhci_init();
    if (usb_ok)
    {
        usb_init();
    }

    if (usb_ok && usb_hid_mouse_active())
    {
        input.usb_mouse_active = true;
        input.current_source = INPUT_SRC_USB;
        dbg_serial("Input: USB mouse detected\r\n");
    }
    else
    {
        mouse_init(screen_width, screen_height);
        input.ps2_mouse_active = true;
        input.current_source = INPUT_SRC_PS2;
        dbg_serial("Input: no USB mouse, PS/2 fallback\r\n");
    }

    dbg_printf("Input: detection complete -- usb=%d ps2_mouse=%d ps2_kbd=1\r\n",
               input.usb_mouse_active ? 1 : 0,
               input.ps2_mouse_active ? 1 : 0);
}

void input_notify_usb_disconnect(void)
{
    if (input.current_source != INPUT_SRC_USB)
    {
        return;
    }

    dbg_printf("input: USB mouse lost, falling back to PS/2\r\n");
    input.usb_mouse_active = false;
    mouse_init(input.screen_width, input.screen_height);
    input.ps2_mouse_active = true;
    input.current_source = INPUT_SRC_PS2;
}

void input_notify_usb_connect(void)
{
    if (input.current_source == INPUT_SRC_USB)
    {
        return;
    }

    dbg_printf("input: USB mouse detected, switching from PS/2\r\n");
    input.usb_mouse_active = true;
    input.ps2_mouse_active = false;
    input.current_source = INPUT_SRC_USB;
    mouse_set_reporting(false);
}

bool input_ps2_mouse_enabled(void)
{
    return input.current_source == INPUT_SRC_PS2 && input.ps2_mouse_active;
}

void input_notify_controller_dead(void)
{
    input_notify_usb_disconnect();
}

u8 input_get_source(void)
{
    return input.current_source;
}