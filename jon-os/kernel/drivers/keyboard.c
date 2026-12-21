/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - PS/2 keyboard driver -- IRQ 1
/  - US layout: normal + shifted scancode tables
/  - Tracks left/right shift state, caps lock toggle
/  - Two ring buffers: ASCII (keyboard_getchar) + raw events (keyboard_get_event)
/
*//*************************************************************************************/

#include "drivers/keyboard.h"
#include "drivers/ps2.h"
#include "event/event.h"
#include "arch/idt.h"
#include "arch/io.h"
#include "util/ringbuf.h"
#include "dbg.h"
#include "dbg/debugger.h"
#include "lang/lang.h"
#include "task/task.h"

#define KEYBOARD_IRQ       1

RINGBUF_DEFINE(char,        kb_ascii, 64)
RINGBUF_DEFINE(key_event_t, kb_event, 64)

/* ---- modifier state ---- */

static uint8_t lshift_held = 0;    /* 1 when left shift is down  */
static uint8_t rshift_held = 0;    /* 1 when right shift is down */
static uint8_t caps_active = 0;    /* toggled by Caps Lock */
static uint8_t capslock_held = 0;  /* 1 while Caps Lock is held  */
static uint8_t lctrl_held  = 0;    /* 1 when left ctrl is down   */
static uint8_t rctrl_held  = 0;    /* 1 when right ctrl is down  */
static uint8_t lalt_held   = 0;    /* 1 when left alt is down    */
static uint8_t ralt_held   = 0;    /* 1 when right alt is down   */
static uint8_t e0_prefix   = 0;    /* 1 after 0xE0 extended prefix */
static uint8_t e1_skip     = 0;    /* remaining bytes in 0xE1 Pause seq */


/* ---- US scancode → ASCII lookup tables (set 1, make codes 0-127) ---- */

static const char kbdus_normal[128] = {
      0,   27,  '1', '2', '3', '4', '5', '6', '7', '8',   /* 0-9   */
    '9',  '0', '-', '=', '\b',                             /* 10-14 */
    '\t',                                                   /* 15    */
    'q',  'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p',    /* 16-25 */
    '[',  ']', '\n',                                        /* 26-28 */
      0,                                                    /* 29  -- Ctrl  */
    'a',  's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';',    /* 30-39 */
    '\'', '`',   0,                                         /* 40-42 -- Lshift */
    '\\','z', 'x', 'c', 'v', 'b', 'n',                    /* 43-49 */
    'm',  ',', '.', '/',   0,                               /* 50-54 -- Rshift */
    '*',                                                    /* 55    */
      0,                                                    /* 56  -- Alt   */
    ' ',                                                    /* 57  -- Space */
      0,                                                    /* 58  -- Caps  */
      0,    0,   0,   0,   0,   0,   0,   0,   0,   0,     /* 59-68 F1-F10 */
      0,                                                    /* 69  Numlock */
      0,                                                    /* 70  Scroll  */
      0,                                                    /* 71  Home    */
      0,                                                    /* 72  Up      */
      0,                                                    /* 73  PgUp    */
    '-',                                                    /* 74          */
      0,                                                    /* 75  Left    */
      0,                                                    /* 76          */
      0,                                                    /* 77  Right   */
    '+',                                                    /* 78          */
      0,                                                    /* 79  End     */
      0,                                                    /* 80  Down    */
      0,                                                    /* 81  PgDn    */
      0,                                                    /* 82  Insert  */
      0,                                                    /* 83  Delete  */
      0,    0,   0,                                         /* 84-86       */
      0,                                                    /* 87  F11     */
      0,                                                    /* 88  F12     */
      0                                                     /* 89+         */
};

static const char kbdus_shifted[128] = {
      0,   27,  '!', '@', '#', '$', '%', '^', '&', '*',   /* 0-9   */
    '(',  ')', '_', '+', '\b',                             /* 10-14 */
    '\t',                                                   /* 15    */
    'Q',  'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P',   /* 16-25 */
    '{',  '}', '\n',                                        /* 26-28 */
      0,                                                    /* 29  -- Ctrl  */
    'A',  'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':',   /* 30-39 */
    '"',  '~',   0,                                         /* 40-42 -- Lshift */
    '|',  'Z', 'X', 'C', 'V', 'B', 'N',                   /* 43-49 */
    'M',  '<', '>', '?',   0,                               /* 50-54 -- Rshift */
    '*',                                                    /* 55    */
      0,                                                    /* 56  -- Alt   */
    ' ',                                                    /* 57  -- Space */
      0,                                                    /* 58  -- Caps  */
      0,    0,   0,   0,   0,   0,   0,   0,   0,   0,     /* 59-68 F1-F10 */
      0,                                                    /* 69          */
      0,                                                    /* 70          */
      0,                                                    /* 71          */
      0,                                                    /* 72          */
      0,                                                    /* 73          */
    '-',                                                    /* 74          */
      0,                                                    /* 75          */
      0,                                                    /* 76          */
      0,                                                    /* 77          */
    '+',                                                    /* 78          */
      0,                                                    /* 79          */
      0,                                                    /* 80          */
      0,                                                    /* 81          */
      0,                                                    /* 82          */
      0,                                                    /* 83          */
      0,    0,   0,                                         /* 84-86       */
      0,                                                    /* 87  F11     */
      0,                                                    /* 88  F12     */
      0                                                     /* 89+         */
};


/* ---- ring buffer instances ---- */

static kb_ascii_t kb_ascii_ring;
static kb_event_t kb_event_ring;

char keyboard_getchar(void)
{
    char c;
    return (kb_ascii_pop(&kb_ascii_ring, &c) == 0) ? c : 0;
}

key_event_t keyboard_get_event(void)
{
    key_event_t e;
    if (kb_event_pop(&kb_event_ring, &e) == 0) 
    {
        return e;
    }

    e.scancode = 0;
    e.ascii    = 0;
    return e;
}


/* ---- translate scancode → ASCII with modifiers ---- */

static char translate(uint8_t scancode)
{
    if (scancode >= 128) 
    {
        return 0;
    }

    char normal  = kbdus_normal[scancode];
    char shifted = kbdus_shifted[scancode];

    int is_letter = (normal >= 'a' && normal <= 'z');
    int shift     = (lshift_held || rshift_held);
    int do_upper  = 0;

    if (is_letter)
    {
        /* caps XOR shift:  caps on + no shift = upper
                             caps on + shift    = lower
                             caps off + shift   = upper */
        do_upper = (caps_active ^ shift);
    }
    else
    {
        /* non-letter: shift selects the shifted table */
        do_upper = shift;
    }

    return do_upper ? shifted : normal;
}


static uint8_t _mod_mask(void)
{
    return (uint8_t)(((lctrl_held || rctrl_held) ? MOD_CTRL : 0)
         | ((lshift_held || rshift_held) ? MOD_SHIFT : 0)
         | ((lalt_held || ralt_held) ? MOD_ALT : 0));
}


static void _check_jit_break(uint8_t scancode)
{
    if ((g_jit_abort_active || g_dbg_session)
        && (lctrl_held || rctrl_held) && (lshift_held || rshift_held)
        && scancode == 0x2E)
    {
        g_jit_break = 1;
        task_set_jit_poll(1);
    }
}


/* Route key press to WM (Alt+Tab), debugger control task (F5-F10), or focused task. */
static void _dispatch_key_press_event(const event_t *uev)
{
    if ((uev->key.modifiers & MOD_ALT) && uev->key.scancode == SC_TAB)
    {
        event_post_wm(uev);
    }
    else if (uev->key.scancode >= SC_F5 && uev->key.scancode <= SC_F10)
    {
        task_t *ctl = dbg_get_control_task();
        if (ctl)
        {
            event_post(&ctl->events, uev);
            task_wake(ctl);
        }
        else
        {
            event_post_focused(uev);
        }
    }
    else
    {
        event_post_focused(uev);
    }
}

/* ---- process a single Set-1 scancode byte ---- */

void keyboard_rx_byte(uint8_t scancode)
{
    if (e1_skip > 0)
    {
        e1_skip--;
        return;
    }
    if (scancode == SCANCODE_EXTENDED_E1)
    {
        e1_skip = 2;
        e0_prefix = 0;
        return;
    }
    if (scancode == SCANCODE_EXTENDED_E0)
    {
        e0_prefix = 1;
        return;
    }

    uint8_t ext = e0_prefix;
    e0_prefix = 0;

    /* Ignore AT fake-shift wrapper bytes around extended nav keys. */
    if (ext)
    {
        uint8_t base = scancode & SCANCODE_MAKE_MASK;
        if (base == SC_LSHIFT || base == SC_RSHIFT)
        {
            return;
        }
    }

    /* --- key release (bit 7 set) --- */
    if (scancode & SCANCODE_RELEASE_BIT)
    {
        uint8_t released = scancode & SCANCODE_MAKE_MASK;
        if (ext)
        {
            if (released == SC_LCTRL)
            {
                rctrl_held = 0;
            }
            else if (released == SC_LALT)
            {
                ralt_held = 0;
            }
        }
        else if (released == SC_LSHIFT)
        {
            lshift_held = 0;
        }
        else if (released == SC_RSHIFT)
        {
            rshift_held = 0;
        }
        else if (released == SC_LCTRL)
        {
            lctrl_held = 0;
        }
        else if (released == SC_LALT)
        {
            lalt_held = 0;
        }
        else if (released == SC_CAPSLOCK)
        {
            capslock_held = 0;
        }

        /* post release event to focused task */
        event_t ev;
        ev.type          = EV_KEY_RELEASE;
        ev.key.scancode  = released;
        ev.key.ascii     = 0;
        ev.key.modifiers = _mod_mask();
        event_post_focused(&ev);
        return;
    }

    /* --- key press --- */

    /* modifier keys: update internal state and still deliver EV_KEY_PRESS
     * (ascii=0) to focused tasks so DOS games (DOOM Fire/Strafe/Run, Keen
     * Jump/Pogo) and MOSL input::down() see modifier presses as well as releases. */
    if (ext)
    {
        if (scancode == SC_LCTRL)
        {
            rctrl_held = 1;
            keyboard_inject_modifier_press(scancode);
            return;
        }
        if (scancode == SC_LALT)
        {
            ralt_held = 1;
            keyboard_inject_modifier_press(scancode);
            return;
        }
    }
    else
    {
        if (scancode == SC_LCTRL)
        {
            lctrl_held = 1;
            keyboard_inject_modifier_press(scancode);
            return;
        }
        if (scancode == SC_LALT)
        {
            lalt_held = 1;
            keyboard_inject_modifier_press(scancode);
            return;
        }
        if (scancode == SC_LSHIFT)
        {
            lshift_held = 1;
            keyboard_inject_modifier_press(scancode);
            return;
        }
        if (scancode == SC_RSHIFT)
        {
            rshift_held = 1;
            keyboard_inject_modifier_press(scancode);
            return;
        }
        if (scancode == SC_CAPSLOCK)
        {
            if (!capslock_held)
            {
                caps_active = !caps_active;
                capslock_held = 1;
            }
            keyboard_inject_modifier_press(scancode);
            return;
        }
    }

    char ascii = (ext && scancode == 0x35) ? '/' : translate(scancode);

    /* Ctrl+Shift+C → JIT break (still post the event so the app can see it) */
    _check_jit_break(scancode);
    /* push to both buffers */
    if (ascii)
    {
        kb_ascii_push(&kb_ascii_ring, ascii);
    }

    key_event_t e;
    e.scancode = scancode;
    e.ascii    = ascii;
    kb_event_push(&kb_event_ring, e);

    /* post press event to focused task -- capture modifier state NOW */
    event_t uev;
    uev.type          = EV_KEY_PRESS;
    uev.key.scancode  = scancode;
    uev.key.ascii     = ascii;
    uev.key.modifiers = _mod_mask();

    _dispatch_key_press_event(&uev);
}

/* ---- IRQ 1 handler ---- */

static void keyboard_handler(registers_t *r)
{
    (void)r;
    ps2_drain(false);
}


void keyboard_init(void)
{
    kb_ascii_init(&kb_ascii_ring);
    kb_event_init(&kb_event_ring);
    irq_install_and_unmask(KEYBOARD_IRQ, keyboard_handler);
    dbg_serial("KB:OK\r\n");
}

uint8_t keyboard_get_modifiers(void)
{
    return _mod_mask();
}

void keyboard_update_modifiers(uint8_t hid_mods)
{
    lctrl_held  = (hid_mods & 0x01) != 0;  /* bit 0 = L-Ctrl */
    rctrl_held  = (hid_mods & 0x10) != 0;  /* bit 4 = R-Ctrl */
    lshift_held = (hid_mods & 0x02) != 0;  /* bit 1 = L-Shift */
    rshift_held = (hid_mods & 0x20) != 0;  /* bit 5 = R-Shift */
    lalt_held   = (hid_mods & 0x04) != 0;  /* bit 2 = L-Alt */
    ralt_held   = (hid_mods & 0x40) != 0;  /* bit 6 = R-Alt */
}

/* JIT break flag -- Ctrl+Shift+C sets this; JIT loops poll it */
volatile int g_jit_break = 0;

void keyboard_inject(const char *data, int len)
{
    for (int i = 0; i < len; i++)
    {
        kb_ascii_push(&kb_ascii_ring, data[i]);
    }
}

void keyboard_inject_event(key_event_t *ev)
{
    _check_jit_break(ev->scancode);

    if (ev->ascii)
    {
        kb_ascii_push(&kb_ascii_ring, ev->ascii);
    }

    kb_event_push(&kb_event_ring, *ev);

    /* post press event via shared routing (Alt+Tab, F5-F10 debug, or focused task) */
    event_t uev;
    uev.type          = EV_KEY_PRESS;
    uev.key.scancode  = ev->scancode;
    uev.key.ascii     = ev->ascii;
    uev.key.modifiers = keyboard_get_modifiers();
    _dispatch_key_press_event(&uev);
}

void keyboard_inject_modifier_press(uint8_t scancode)
{
    event_t uev;
    uev.type          = EV_KEY_PRESS;
    uev.key.scancode  = scancode;
    uev.key.ascii     = 0;
    uev.key.modifiers = _mod_mask();
    event_post_focused(&uev);
}

void keyboard_inject_release(uint8_t scancode)
{
    event_t uev;
    uev.type          = EV_KEY_RELEASE;
    uev.key.scancode  = scancode;
    uev.key.ascii     = 0;
    uev.key.modifiers = keyboard_get_modifiers();
    event_post_focused(&uev);
}

void keyboard_drain(void)
{
    kb_ascii_init(&kb_ascii_ring);
}

void keyboard_flush_state(void)
{
    /* Reset modifier tracking -- after JIT execution or focus switch, a
     * break code may have been lost. Drain only keyboard bytes so live
     * PS/2 mouse packets are forwarded instead of corrupted mid-stream. */
    lctrl_held    = 0;
    rctrl_held    = 0;
    lshift_held   = 0;
    rshift_held   = 0;
    lalt_held     = 0;
    ralt_held     = 0;
    capslock_held = 0;
    e0_prefix     = 0;
    e1_skip       = 0;

    ps2_drain(true);
}
