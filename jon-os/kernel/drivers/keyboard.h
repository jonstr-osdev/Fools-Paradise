#ifndef KEYBOARD_H
#define KEYBOARD_H

#include <stdbool.h>
#include <stdint.h>

/* ---- scancode constants (set 1, make codes) ---- */
#define SC_ESCAPE       0x01
#define SC_BACKSPACE    0x0E
#define SC_TAB          0x0F
#define SC_ENTER        0x1C
#define SC_LCTRL        0x1D
#define SC_LSHIFT       0x2A
#define SC_RSHIFT       0x36
#define SC_LALT         0x38
#define SC_C            0x2E
#define SC_N            0x31
#define SC_CAPSLOCK     0x3A
#define SC_F1           0x3B
#define SC_F2           0x3C
#define SC_F3           0x3D
#define SC_F4           0x3E
#define SC_F5           0x3F
#define SC_F6           0x40
#define SC_F7           0x41
#define SC_F8           0x42
#define SC_F9           0x43
#define SC_F10          0x44
#define SC_F11          0x57
#define SC_F12          0x58
#define SC_NUMLOCK      0x45
#define SC_SCROLLLOCK   0x46
#define SC_HOME         0x47
#define SC_UP_ARROW     0x48
#define SC_PGUP         0x49
#define SC_LEFT_ARROW   0x4B
#define SC_RIGHT_ARROW  0x4D
#define SC_END          0x4F
#define SC_DOWN_ARROW   0x50
#define SC_PGDN         0x51
#define SC_INSERT       0x52
#define SC_DELETE        0x53
#define SC_BACKTICK     0x29

/* keyboard event: scancode + translated ASCII */
typedef struct {
    uint8_t scancode;
    char    ascii;
} key_event_t;

void        keyboard_init(void);
char        keyboard_getchar(void);         /* non-blocking -- returns 0 if empty */
key_event_t keyboard_get_event(void);       /* non-blocking -- scancode=0 if empty */
uint8_t     keyboard_get_modifiers(void);   /* snapshot MOD_CTRL|MOD_SHIFT|MOD_ALT */
void        keyboard_rx_byte(uint8_t scancode);          /* feed one Set-1 byte from PS/2 */
void        keyboard_handle_scancode(uint8_t scancode, uint8_t ext, bool pressed);
void        keyboard_inject(const char *data, int len);  /* push ASCII chars into ring (for testing) */
void        keyboard_inject_event(key_event_t *ev);     /* push a full key event (for USB HID keyboard) */
void        keyboard_inject_modifier_press(uint8_t scancode); /* post EV_KEY_PRESS for modifier key */
void        keyboard_inject_release(uint8_t scancode);   /* post EV_KEY_RELEASE for USB HID keyboard */
void        keyboard_update_modifiers(uint8_t hid_mods);  /* sync modifier statics from HID report byte 0 */
void        keyboard_drain(void);           /* reset kb_ascii ring to empty */
void        keyboard_flush_state(void);     /* reset modifiers + drain PS/2 buffer */

/* JIT break flag -- set by keyboard ISR on Ctrl+Shift+C, polled by JIT loops */
extern volatile int g_jit_break;

#endif /* KEYBOARD_H */
