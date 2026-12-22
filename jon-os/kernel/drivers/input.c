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
    input.mouse_captured = false;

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
    if (a <= 14)
    {
        return d * 2;
    }
    return (input.screen_width >= 1600) ? (d * 3) : (d * 2);
}

static void input_clamp_pos(i32 x, i32 y)
{
    i32 max_x = (input.screen_width > 0) ? ((i32)input.screen_width - 1) : 0;
    i32 max_y = (input.screen_height > 0) ? ((i32)input.screen_height - 1) : 0;

    if (x < 0)
    {
        x = 0;
    }
    if (x > max_x)
    {
        x = max_x;
    }
    if (y < 0)
    {
        y = 0;
    }
    if (y > max_y)
    {
        y = max_y;
    }

    input.x = x;
    input.y = y;
}

void input_mouse_delta(i32 dx, i32 dy)
{
    event_t ev = { 0 };

    if (input.mouse_captured)
    {
        /* Captured / FPS relative mode: deliver raw linear deltas without
         * moving the hidden desktop cursor or hitting screen edges. */
        ev.type = EV_MOUSE_MOVE;
        ev.mouse_move.x = input.x;
        ev.mouse_move.y = input.y;
        ev.mouse_move.dx = dx;
        ev.mouse_move.dy = dy;
        event_post_wm(&ev);
        return;
    }

    dx = accel_delta(dx);
    dy = accel_delta(dy);

    input_clamp_pos(input.x + dx, input.y + dy);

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
    event_t ev = { 0 };

    ev.type = EV_MOUSE_BUTTON;
    ev.mouse_button.button = button;
    ev.mouse_button.pressed = pressed ? 1 : 0;
    ev.mouse_button.x = (int16_t)input.x;
    ev.mouse_button.y = (int16_t)input.y;
    event_post_wm(&ev);
}

void input_mouse_buttons(uint8_t *prev, uint8_t cur)
{
    uint8_t cur_mask = (uint8_t)(cur & 0x07u);
    uint8_t changed  = (uint8_t)(cur_mask ^ (*prev & 0x07u));
    if (changed)
    {
        for (u8 b = 0; b < 3; b++)
        {
            if (changed & (1u << b))
            {
                input_mouse_button(b, (cur_mask & (1u << b)) != 0);
            }
        }
    }
    *prev = cur_mask;
}

void input_mouse_scroll(i32 delta)
{
    event_t ev = { 0 };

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

void input_mouse_set_pos(i32 x, i32 y)
{
    input_clamp_pos(x, y);
    if (!input.mouse_captured)
    {
        cursor_update();
    }
}

void input_mouse_set_captured(bool captured)
{
    input.mouse_captured = captured;
}

bool input_mouse_is_captured(void)
{
    return input.mouse_captured;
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

    /* Always initialize PS/2 mouse/trackpad so both built-in trackpad and
       external USB mouse work simultaneously and the i8042 AUX buffer can
       never jam the shared PS/2 keyboard port. */
    mouse_init(screen_width, screen_height);
    input.ps2_mouse_active = true;

    if (usb_ok && usb_hid_mouse_active())
    {
        input.usb_mouse_active = true;
        input.current_source = INPUT_SRC_USB;
        dbg_serial("Input: USB mouse + PS/2 trackpad active\r\n");
    }
    else
    {
        input.current_source = INPUT_SRC_PS2;
        dbg_serial("Input: no USB mouse, PS/2 active\r\n");
    }

    dbg_printf("Input: detection complete -- usb=%d ps2_mouse=%d ps2_kbd=1\r\n",
               input.usb_mouse_active ? 1 : 0,
               input.ps2_mouse_active ? 1 : 0);
}

void input_notify_usb_disconnect(void)
{
    if (!input.usb_mouse_active)
    {
        return;
    }

    /* ISR-safe: PS/2 mouse is already initialized at boot; never block here. */
    input.usb_mouse_active = false;
    input.current_source = input.ps2_mouse_active ? INPUT_SRC_PS2 : INPUT_SRC_NONE;
    dbg_printf("input: USB mouse lost, PS/2 remains active\r\n");
}

void input_notify_usb_connect(void)
{
    if (input.usb_mouse_active)
    {
        return;
    }

    input.usb_mouse_active = true;
    input.current_source = INPUT_SRC_USB;
    dbg_printf("input: USB mouse connected (PS/2 remains active)\r\n");
}

bool input_ps2_mouse_enabled(void)
{
    return input.ps2_mouse_active;
}

void input_notify_controller_dead(void)
{
    input_notify_usb_disconnect();
}

u8 input_get_source(void)
{
    return input.current_source;
}