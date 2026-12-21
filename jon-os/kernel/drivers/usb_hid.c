/*************************************************************************************//*
/
/ JON-STR 03-16-2026
/  - USB HID boot protocol mouse + keyboard driver
/  - SET_PROTOCOL, SET_IDLE, interrupt polling, report parsing
/
*//*************************************************************************************/

#include "usb_hid.h"
#include "input.h"
#include "keyboard.h"
#include "usb.h"
#include "xhci.h"
#include "../arch/pit.h"
#include "../dbg.h"
#include "../mm/pmm.h"
#include "../stdlib/string.h"

static usb_hid_mouse_t    hid_mouse;
static usb_hid_keyboard_t hid_keyboard;

/* ---- HID Usage ID (page 0x07) to PS/2 Set 1 scancode ---- */
static const u8 hid_usage_to_scancode[256] = {
    [0x00] = 0,             /* Reserved (no event) */
    [0x04] = 0x1E,          /* a */
    [0x05] = 0x30,          /* b */
    [0x06] = 0x2E,          /* c */
    [0x07] = 0x20,          /* d */
    [0x08] = 0x12,          /* e */
    [0x09] = 0x21,          /* f */
    [0x0A] = 0x22,          /* g */
    [0x0B] = 0x23,          /* h */
    [0x0C] = 0x17,          /* i */
    [0x0D] = 0x24,          /* j */
    [0x0E] = 0x25,          /* k */
    [0x0F] = 0x26,          /* l */
    [0x10] = 0x32,          /* m */
    [0x11] = 0x31,          /* n */
    [0x12] = 0x18,          /* o */
    [0x13] = 0x19,          /* p */
    [0x14] = 0x10,          /* q */
    [0x15] = 0x13,          /* r */
    [0x16] = 0x1F,          /* s */
    [0x17] = 0x14,          /* t */
    [0x18] = 0x16,          /* u */
    [0x19] = 0x2F,          /* v */
    [0x1A] = 0x11,          /* w */
    [0x1B] = 0x2D,          /* x */
    [0x1C] = 0x15,          /* y */
    [0x1D] = 0x2C,          /* z */
    [0x1E] = 0x02,          /* 1 */
    [0x1F] = 0x03,          /* 2 */
    [0x20] = 0x04,          /* 3 */
    [0x21] = 0x05,          /* 4 */
    [0x22] = 0x06,          /* 5 */
    [0x23] = 0x07,          /* 6 */
    [0x24] = 0x08,          /* 7 */
    [0x25] = 0x09,          /* 8 */
    [0x26] = 0x0A,          /* 9 */
    [0x27] = 0x0B,          /* 0 */
    [0x28] = 0x1C,          /* Enter */
    [0x29] = 0x01,          /* Escape */
    [0x2A] = 0x0E,          /* Backspace */
    [0x2B] = 0x0F,          /* Tab */
    [0x2C] = 0x39,          /* Space */
    [0x2D] = 0x0C,          /* - */
    [0x2E] = 0x0D,          /* = */
    [0x2F] = 0x1A,          /* [ */
    [0x30] = 0x1B,          /* ] */
    [0x31] = 0x2B,          /* \ */
    [0x33] = 0x27,          /* ; */
    [0x34] = 0x28,          /* ' */
    [0x35] = 0x29,          /* ` */
    [0x36] = 0x33,          /* , */
    [0x37] = 0x34,          /* . */
    [0x38] = 0x35,          /* / */
    [0x39] = 0x3A,          /* Caps Lock */
    [0x3A] = 0x3B,          /* F1 */
    [0x3B] = 0x3C,          /* F2 */
    [0x3C] = 0x3D,          /* F3 */
    [0x3D] = 0x3E,          /* F4 */
    [0x3E] = 0x3F,          /* F5 */
    [0x3F] = 0x40,          /* F6 */
    [0x40] = 0x41,          /* F7 */
    [0x41] = 0x42,          /* F8 */
    [0x42] = 0x43,          /* F9 */
    [0x43] = 0x44,          /* F10 */
    [0x44] = 0x57,          /* F11 */
    [0x45] = 0x58,          /* F12 */
    [0x47] = 0x46,          /* Scroll Lock */
    [0x49] = 0x52,          /* Insert */
    [0x4A] = 0x47,          /* Home */
    [0x4B] = 0x49,          /* Page Up */
    [0x4C] = 0x53,          /* Delete */
    [0x4D] = 0x4F,          /* End */
    [0x4E] = 0x51,          /* Page Down */
    [0x4F] = 0x4D,          /* Right Arrow */
    [0x50] = 0x4B,          /* Left Arrow */
    [0x51] = 0x50,          /* Down Arrow */
    [0x52] = 0x48,          /* Up Arrow */
    [0x53] = 0x45,          /* Num Lock */
    [0x54] = 0x35,          /* KP / */
    [0x55] = 0x37,          /* KP * */
    [0x56] = 0x4A,          /* KP - */
    [0x57] = 0x4E,          /* KP + */
    [0x58] = 0x1C,          /* KP Enter */
    [0x59] = 0x4F,          /* KP 1 */
    [0x5A] = 0x50,          /* KP 2 */
    [0x5B] = 0x51,          /* KP 3 */
    [0x5C] = 0x4B,          /* KP 4 */
    [0x5D] = 0x4C,          /* KP 5 */
    [0x5E] = 0x4D,          /* KP 6 */
    [0x5F] = 0x47,          /* KP 7 */
    [0x60] = 0x48,          /* KP 8 */
    [0x61] = 0x49,          /* KP 9 */
    [0x62] = 0x52,          /* KP 0 */
    [0x63] = 0x53,          /* KP . */
};

/* HID Usage ID to ASCII (unshifted, for quick translation) */
static const char hid_usage_to_ascii[256] = {
    [0x04] = 'a', [0x05] = 'b', [0x06] = 'c', [0x07] = 'd',
    [0x08] = 'e', [0x09] = 'f', [0x0A] = 'g', [0x0B] = 'h',
    [0x0C] = 'i', [0x0D] = 'j', [0x0E] = 'k', [0x0F] = 'l',
    [0x10] = 'm', [0x11] = 'n', [0x12] = 'o', [0x13] = 'p',
    [0x14] = 'q', [0x15] = 'r', [0x16] = 's', [0x17] = 't',
    [0x18] = 'u', [0x19] = 'v', [0x1A] = 'w', [0x1B] = 'x',
    [0x1C] = 'y', [0x1D] = 'z',
    [0x1E] = '1', [0x1F] = '2', [0x20] = '3', [0x21] = '4',
    [0x22] = '5', [0x23] = '6', [0x24] = '7', [0x25] = '8',
    [0x26] = '9', [0x27] = '0',
    [0x28] = '\n', [0x29] = 0x1B, [0x2A] = '\b', [0x2B] = '\t',
    [0x2C] = ' ',
    [0x2D] = '-', [0x2E] = '=', [0x2F] = '[', [0x30] = ']',
    [0x31] = '\\', [0x33] = ';', [0x34] = '\'', [0x35] = '`',
    [0x36] = ',', [0x37] = '.', [0x38] = '/',
};

static const char hid_usage_to_ascii_shifted[256] = {
    [0x04] = 'A', [0x05] = 'B', [0x06] = 'C', [0x07] = 'D',
    [0x08] = 'E', [0x09] = 'F', [0x0A] = 'G', [0x0B] = 'H',
    [0x0C] = 'I', [0x0D] = 'J', [0x0E] = 'K', [0x0F] = 'L',
    [0x10] = 'M', [0x11] = 'N', [0x12] = 'O', [0x13] = 'P',
    [0x14] = 'Q', [0x15] = 'R', [0x16] = 'S', [0x17] = 'T',
    [0x18] = 'U', [0x19] = 'V', [0x1A] = 'W', [0x1B] = 'X',
    [0x1C] = 'Y', [0x1D] = 'Z',
    [0x1E] = '!', [0x1F] = '@', [0x20] = '#', [0x21] = '$',
    [0x22] = '%', [0x23] = '^', [0x24] = '&', [0x25] = '*',
    [0x26] = '(', [0x27] = ')',
    [0x28] = '\n', [0x29] = 0x1B, [0x2A] = '\b', [0x2B] = '\t',
    [0x2C] = ' ',
    [0x2D] = '_', [0x2E] = '+', [0x2F] = '{', [0x30] = '}',
    [0x31] = '|', [0x33] = ':', [0x34] = '"', [0x35] = '~',
    [0x36] = '<', [0x37] = '>', [0x38] = '?',
};

/* ---- HID class-specific control transfer helpers ---- */

static bool hid_set_protocol(u8 slot_id, u8 interface_num, u8 protocol)
{
    usb_setup_packet_t setup;
    setup.bmRequestType = 0x21;    /* host-to-device, class, interface */
    setup.bRequest      = HID_SET_PROTOCOL;
    setup.wValue        = protocol;
    setup.wIndex        = interface_num;
    setup.wLength       = 0;

    return usb_control_transfer(slot_id, &setup, (0), 0);
}

static bool hid_set_idle(u8 slot_id, u8 interface_num, u8 duration_4ms)
{
    usb_setup_packet_t setup;
    setup.bmRequestType = 0x21;    /* host-to-device, class, interface */
    setup.bRequest      = HID_SET_IDLE;
    setup.wValue        = (u16)duration_4ms << 8; /* duration in 4ms units, report_id=0 */
    setup.wIndex        = interface_num;
    setup.wLength       = 0;

    return usb_control_transfer(slot_id, &setup, (0), 0);
}

bool usb_hid_init_mouse(u8 slot_id, u8 interface_num, u8 ep_addr,
                        u16 max_packet, u8 interval)
{
    if (hid_mouse.active)
    {
        dbg_printf("USB HID: mouse already active on slot %d, skipping slot %d\r\n",
                   hid_mouse.slot_id, slot_id);
        return false;
    }

    memset(&hid_mouse, 0, sizeof(hid_mouse));

    hid_mouse.slot_id       = slot_id;
    hid_mouse.interface_num = interface_num;
    hid_mouse.ep_addr       = ep_addr;
    hid_mouse.max_packet    = max_packet;
    hid_mouse.interval      = interval;

    /* compute DCI: ep_num * 2 + (IN ? 1 : 0) */
    u8 ep_num = ep_addr & 0x0F;
    bool ep_in = (ep_addr & 0x80) != 0;
    hid_mouse.ep_dci = ep_num * 2 + (ep_in ? 1 : 0);

    /* SET_PROTOCOL(boot) -- may STALL, non-fatal */
    if (hid_set_protocol(slot_id, interface_num, HID_PROTOCOL_BOOT))
    {
        dbg_printf("USB HID: SET_PROTOCOL(boot) ok\r\n");
    }
    else
    {
        dbg_printf("USB HID: SET_PROTOCOL(boot) failed (non-fatal)\r\n");
    }

    /* SET_IDLE(0) -- may fail, non-fatal */
    if (hid_set_idle(slot_id, interface_num, 0))
    {
        dbg_printf("USB HID: SET_IDLE(0) ok\r\n");
    }
    else
    {
        dbg_printf("USB HID: SET_IDLE(0) failed (non-fatal)\r\n");
    }

    /* pre-allocate DMA buffer for interrupt reports (CON:C4) */
    hid_mouse.dma_buffer = pmm_alloc_pages(1);
    if (!hid_mouse.dma_buffer)
    {
        dbg_printf("USB HID: DMA buffer alloc failed\r\n");
        return false;
    }
    memset(hid_mouse.dma_buffer, 0, 4096);

    hid_mouse.active = 1;
    dbg_printf("USB HID: mouse activated on slot %d (dci=%d)\r\n",
               slot_id, hid_mouse.ep_dci);

    /* enqueue initial interrupt transfer to start polling */
    xhci_enqueue_transfer(slot_id, hid_mouse.ep_dci,
                          hid_mouse.dma_buffer, max_packet);

    dbg_printf("USB HID: polling started on slot=%d ep=%d\r\n",
               slot_id, hid_mouse.ep_dci);

    return true;
}

void usb_hid_process_transfer_event(u8 slot_id, u8 ep_dci, u32 cc, u16 remainder)
{
    bool keyboard_event = hid_keyboard.active &&
        slot_id == hid_keyboard.slot_id && ep_dci == hid_keyboard.ep_dci;
    bool mouse_event = hid_mouse.active &&
        slot_id == hid_mouse.slot_id && ep_dci == hid_mouse.ep_dci;
    if (!keyboard_event && !mouse_event)
    {
        return;
    }

    /* dispatch to keyboard handler */
    if (keyboard_event)
    {
        u16 actual_len = hid_keyboard.max_packet - remainder;

        if (cc != CC_SUCCESS && cc != CC_SHORT_PACKET)
        {
            if (cc == CC_STALL)
            {
                xhci_schedule_ep_reset(slot_id, ep_dci);
                return;
            }
            dbg_printf("USB HID KBD: transfer error cc=%d, re-enqueueing\r\n", cc);
            goto kbd_reenqueue;
        }

        if (actual_len < 8)
        {
            goto kbd_reenqueue;
        }

        /* boot protocol keyboard report: byte 0 = modifier bitmap, byte 1 = reserved,
           bytes 2-7 = up to 6 simultaneous key usage IDs */
        u8 *data = (u8 *)hid_keyboard.dma_buffer;
        u8 modifiers = data[0];
        u8 prev_mods = hid_keyboard.prev_modifiers;
        keyboard_update_modifiers(modifiers);

        /* emit EV_KEY_PRESS / EV_KEY_RELEASE for modifier transitions so games
           and DOS apps (Ctrl/Alt/Shift) work identically on USB and PS/2 */
        u8 mod_diff = (u8)(modifiers ^ prev_mods);
        if (mod_diff != 0)
        {
            u8 mod_pressed  = (u8)(mod_diff & modifiers);
            u8 mod_released = (u8)(mod_diff & prev_mods);

            if (mod_pressed & 0x01) { keyboard_inject_modifier_press(SC_LCTRL);  }
            if (mod_pressed & 0x10) { keyboard_inject_modifier_press(SC_LCTRL);  }
            if (mod_pressed & 0x02) { keyboard_inject_modifier_press(SC_LSHIFT); }
            if (mod_pressed & 0x20) { keyboard_inject_modifier_press(SC_RSHIFT); }
            if (mod_pressed & 0x04) { keyboard_inject_modifier_press(SC_LALT);   }
            if (mod_pressed & 0x40) { keyboard_inject_modifier_press(SC_LALT);   }

            if ((mod_released & 0x11) && !(modifiers & 0x11)) { keyboard_inject_release(SC_LCTRL);  }
            if (mod_released & 0x02)                          { keyboard_inject_release(SC_LSHIFT); }
            if (mod_released & 0x20)                          { keyboard_inject_release(SC_RSHIFT); }
            if ((mod_released & 0x44) && !(modifiers & 0x44)) { keyboard_inject_release(SC_LALT);   }
        }

        int shift = (modifiers & 0x22) != 0;  /* left or right shift */

        /* Software key repeat constants.
         * USB HID has no hardware typematic -- the host must implement repeat.
         * Delay: time from first press to first repeat (~500ms).
         * Rate:  interval between subsequent repeats (~33ms = ~30 cps). */
        unsigned long hz = pit_get_hz();
        unsigned long repeat_delay_ticks = hz / 2;        /* 500ms */
        unsigned long repeat_rate_ticks  = hz / 30;       /* ~33ms */
        unsigned long now = pit_get_ticks();

        /* detect newly pressed keys (in current report but not in previous) */
        u8 last_new_usage = 0;
        for (int k = 2; k < 8; k++)
        {
            u8 usage = data[k];
            if (usage == 0 || usage == 0x01)   /* no event or error rollover */
            {
                continue;
            }

            /* check if this key was already in previous report */
            int was_pressed = 0;
            for (int p = 0; p < 6; p++)
            {
                if (hid_keyboard.prev_keys[p] == usage)
                {
                    was_pressed = 1;
                    break;
                }
            }

            if (!was_pressed)
            {
                u8 sc = hid_usage_to_scancode[usage];
                char ascii = shift ? hid_usage_to_ascii_shifted[usage]
                                   : hid_usage_to_ascii[usage];

                key_event_t ev;
                ev.scancode = sc;
                ev.ascii    = ascii;
                keyboard_inject_event(&ev);
                last_new_usage = usage;

                /* start repeat tracking for this key */
                hid_keyboard.repeat_usage = usage;
                hid_keyboard.repeat_sc    = sc;
                hid_keyboard.repeat_ascii = ascii;
                hid_keyboard.repeat_shift = (u8)shift;
                hid_keyboard.repeat_phase = 0;
                hid_keyboard.repeat_next_tick = now + repeat_delay_ticks;
            }
        }

        /* detect released keys (in previous report but not in current) */
        for (int p = 0; p < 6; p++)
        {
            u8 prev_usage = hid_keyboard.prev_keys[p];
            if (prev_usage == 0)
            {
                continue;
            }

            int still_pressed = 0;
            for (int k = 2; k < 8; k++)
            {
                if (data[k] == prev_usage)
                {
                    still_pressed = 1;
                    break;
                }
            }

            if (!still_pressed)
            {
                /* post release event for this key */
                u8 sc = hid_usage_to_scancode[prev_usage];
                keyboard_inject_release(sc);

                /* cancel repeat if the released key was the repeating one */
                if (prev_usage == hid_keyboard.repeat_usage)
                {
                    hid_keyboard.repeat_usage = 0;
                }
            }
        }

        /* software key repeat: if no new key was pressed this report,
         * check whether the currently-held repeat key is due for a tick */
        if (last_new_usage == 0 && hid_keyboard.repeat_usage != 0)
        {
            /* verify the repeat key is still in the current report */
            int still_held = 0;
            for (int k = 2; k < 8; k++)
            {
                if (data[k] == hid_keyboard.repeat_usage)
                {
                    still_held = 1;
                    break;
                }
            }
            if (still_held && now >= hid_keyboard.repeat_next_tick)
            {
                /* re-derive ASCII in case shift changed */
                u8 ru = hid_keyboard.repeat_usage;
                char rascii = shift ? hid_usage_to_ascii_shifted[ru]
                                    : hid_usage_to_ascii[ru];
                key_event_t ev;
                ev.scancode = hid_keyboard.repeat_sc;
                ev.ascii    = rascii;
                keyboard_inject_event(&ev);

                if (hid_keyboard.repeat_phase == 0)
                {
                    /* transition from delay to repeat phase */
                    hid_keyboard.repeat_phase = 1;
                }
                hid_keyboard.repeat_next_tick = now + repeat_rate_ticks;
            }
        }

        /* save current key state for next report */
        for (int i = 0; i < 6; i++)
        {
            hid_keyboard.prev_keys[i] = data[i + 2];
        }
        hid_keyboard.prev_modifiers = modifiers;

        if (hid_keyboard.report_count < 255)
        {
            hid_keyboard.report_count++;
        }

kbd_reenqueue:
        memset(hid_keyboard.dma_buffer, 0, hid_keyboard.max_packet);
        xhci_enqueue_transfer(slot_id, ep_dci,
                              hid_keyboard.dma_buffer, hid_keyboard.max_packet);
        return;
    }

    /* dispatch to mouse handler */
    u16 actual_len = hid_mouse.max_packet - remainder;

    if (cc != CC_SUCCESS && cc != CC_SHORT_PACKET)
    {
        if (cc == CC_STALL)
        {
            xhci_schedule_ep_reset(slot_id, ep_dci);
            return;
        }
        dbg_printf("USB HID: transfer error cc=%d rem=%d, re-enqueueing\r\n",
                   cc, remainder);
        goto reenqueue;
    }

    if (actual_len < 3)
    {
        dbg_printf("USB HID: short report (%d bytes), skipping\r\n", actual_len);
        goto reenqueue;
    }

    /* parse boot protocol mouse report */
    u8 *data = (u8 *)hid_mouse.dma_buffer;
    u8 buttons = data[0];
    i8 dx      = (i8)data[1];
    i8 dy      = (i8)data[2];
    i8 wheel   = (actual_len >= 4) ? (i8)data[3] : 0;

    /* button change detection */
    u8 changed = buttons ^ hid_mouse.prev_buttons;
    if (changed)
    {
        for (u8 b = 0; b < 3; b++)
        {
            if (changed & (1u << b))
            {
                input_mouse_button(b, (buttons & (1u << b)) != 0);
            }
        }
        hid_mouse.prev_buttons = buttons;
    }

    /* mouse movement -- do NOT negate dy (HID#007) */
    if (dx != 0 || dy != 0)
    {
        input_mouse_delta(dx, dy);
    }

    /* scroll wheel */
    if (wheel != 0)
    {
        input_mouse_scroll(wheel);
    }

    if (hid_mouse.report_count < 255)
    {
        hid_mouse.report_count++;
    }

reenqueue:
    /* perpetual polling -- re-enqueue for next report */
    memset(hid_mouse.dma_buffer, 0, hid_mouse.max_packet);
    xhci_enqueue_transfer(slot_id, ep_dci,
                          hid_mouse.dma_buffer, hid_mouse.max_packet);
}

bool usb_hid_mouse_active(void)
{
    return hid_mouse.active != 0;
}

bool usb_hid_disconnect_slot(u8 slot_id)
{
    bool mouse_lost = false;
    if (hid_mouse.active && hid_mouse.slot_id == slot_id)
    {
        hid_mouse.active = 0;
        if (hid_mouse.dma_buffer)
        {
            pmm_free(hid_mouse.dma_buffer);
            hid_mouse.dma_buffer = (0);
        }
        memset(&hid_mouse, 0, sizeof(hid_mouse));
        mouse_lost = true;
    }
    if (hid_keyboard.active && hid_keyboard.slot_id == slot_id)
    {
        hid_keyboard.active = 0;
        if (hid_keyboard.dma_buffer)
        {
            pmm_free(hid_keyboard.dma_buffer);
            hid_keyboard.dma_buffer = (0);
        }
        memset(&hid_keyboard, 0, sizeof(hid_keyboard));
    }
    return mouse_lost;
}

/* ---- USB HID boot keyboard init ---- */

bool usb_hid_init_keyboard(u8 slot_id, u8 interface_num, u8 ep_addr,
                           u16 max_packet, u8 interval)
{
    if (hid_keyboard.active)
    {
        dbg_printf("USB HID KBD: keyboard already active on slot %d, skipping slot %d\r\n",
                   hid_keyboard.slot_id, slot_id);
        return false;
    }

    memset(&hid_keyboard, 0, sizeof(hid_keyboard));

    hid_keyboard.slot_id       = slot_id;
    hid_keyboard.interface_num = interface_num;
    hid_keyboard.ep_addr       = ep_addr;
    hid_keyboard.max_packet    = max_packet;
    hid_keyboard.interval      = interval;

    u8 ep_num = ep_addr & 0x0F;
    bool ep_in = (ep_addr & 0x80) != 0;
    hid_keyboard.ep_dci = ep_num * 2 + (ep_in ? 1 : 0);

    if (hid_set_protocol(slot_id, interface_num, HID_PROTOCOL_BOOT))
    {
        dbg_printf("USB HID KBD: SET_PROTOCOL(boot) ok\r\n");
    }
    else
    {
        dbg_printf("USB HID KBD: SET_PROTOCOL(boot) failed (non-fatal)\r\n");
    }

    /* Use 32ms idle interval (8 * 4ms) so periodic reports drive software key-repeat. */
    if (hid_set_idle(slot_id, interface_num, 8))
    {
        dbg_printf("USB HID KBD: SET_IDLE(32ms) ok\r\n");
    }
    else
    {
        dbg_printf("USB HID KBD: SET_IDLE(32ms) failed (non-fatal)\r\n");
    }

    hid_keyboard.dma_buffer = pmm_alloc_pages(1);
    if (!hid_keyboard.dma_buffer)
    {
        dbg_printf("USB HID KBD: DMA buffer alloc failed\r\n");
        return false;
    }
    memset(hid_keyboard.dma_buffer, 0, 4096);

    hid_keyboard.active = 1;
    dbg_printf("USB HID KBD: keyboard activated on slot %d (dci=%d)\r\n",
               slot_id, hid_keyboard.ep_dci);

    xhci_enqueue_transfer(slot_id, hid_keyboard.ep_dci,
                          hid_keyboard.dma_buffer, max_packet);

    dbg_printf("USB HID KBD: polling started on slot=%d ep=%d\r\n",
               slot_id, hid_keyboard.ep_dci);

    return true;
}

void usb_hid_reenqueue_ep(u8 slot_id, u8 ep_dci)
{
    if (hid_mouse.active && hid_mouse.slot_id == slot_id &&
        hid_mouse.ep_dci == ep_dci && hid_mouse.dma_buffer)
    {
        memset(hid_mouse.dma_buffer, 0, hid_mouse.max_packet);
        xhci_enqueue_transfer(slot_id, ep_dci,
                              hid_mouse.dma_buffer, hid_mouse.max_packet);
    }
    else if (hid_keyboard.active && hid_keyboard.slot_id == slot_id &&
             hid_keyboard.ep_dci == ep_dci && hid_keyboard.dma_buffer)
    {
        memset(hid_keyboard.dma_buffer, 0, hid_keyboard.max_packet);
        xhci_enqueue_transfer(slot_id, ep_dci,
                              hid_keyboard.dma_buffer, hid_keyboard.max_packet);
    }
}


