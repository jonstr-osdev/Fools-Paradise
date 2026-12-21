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

/* ---- HID class-specific control transfer helpers ---- */

static bool hid_set_protocol(u8 slot_id, u8 interface_num, u8 protocol)
{
    return usb_ctrl_req(slot_id, 0x21, HID_SET_PROTOCOL,
                        protocol, interface_num, (0), 0);
}

static bool hid_set_idle(u8 slot_id, u8 interface_num, u8 duration_4ms)
{
    return usb_ctrl_req(slot_id, 0x21, HID_SET_IDLE,
                        (u16)duration_4ms << 8, interface_num, (0), 0);
}

/* ---- common HID interrupt endpoint lifecycle helpers ---- */

static inline bool hid_ep_matches(const usb_hid_ep_t *ep, u8 slot_id, u8 ep_dci)
{
    return ep->active && ep->slot_id == slot_id && ep->ep_dci == ep_dci;
}

static void hid_ep_reenqueue(usb_hid_ep_t *ep)
{
    if (ep->dma_buffer)
    {
        memset(ep->dma_buffer, 0, ep->max_packet);
        xhci_enqueue_transfer(ep->slot_id, ep->ep_dci,
                              ep->dma_buffer, ep->max_packet);
    }
}

static bool hid_ep_init(usb_hid_ep_t *ep, void *owner, size_t owner_size,
                        const char *kind, u8 slot_id, u8 interface_num,
                        u8 ep_addr, u16 max_packet, u8 interval, u8 idle_4ms)
{
    if (ep->active)
    {
        dbg_printf("USB HID: %s already active on slot %d, skipping slot %d\r\n",
                   kind, ep->slot_id, slot_id);
        return false;
    }

    memset(owner, 0, owner_size);

    ep->slot_id       = slot_id;
    ep->interface_num = interface_num;
    ep->ep_addr       = ep_addr;
    ep->max_packet    = max_packet;
    ep->interval      = interval;

    /* compute DCI: ep_num * 2 + (IN ? 1 : 0) */
    u8 ep_num  = ep_addr & 0x0F;
    bool ep_in = (ep_addr & 0x80) != 0;
    ep->ep_dci = (u8)(ep_num * 2 + (ep_in ? 1 : 0));

    /* SET_PROTOCOL(boot) -- may STALL, non-fatal */
    if (hid_set_protocol(slot_id, interface_num, HID_PROTOCOL_BOOT))
    {
        dbg_printf("USB HID %s: SET_PROTOCOL(boot) ok\r\n", kind);
    }
    else
    {
        dbg_printf("USB HID %s: SET_PROTOCOL(boot) failed (non-fatal)\r\n", kind);
    }

    /* SET_IDLE -- may fail, non-fatal */
    if (hid_set_idle(slot_id, interface_num, idle_4ms))
    {
        dbg_printf("USB HID %s: SET_IDLE(%dms) ok\r\n", kind, (u32)idle_4ms * 4u);
    }
    else
    {
        dbg_printf("USB HID %s: SET_IDLE(%dms) failed (non-fatal)\r\n", kind, (u32)idle_4ms * 4u);
    }

    /* pre-allocate DMA buffer for interrupt reports (CON:C4) */
    ep->dma_buffer = pmm_alloc_pages_zero(1);
    if (!ep->dma_buffer)
    {
        dbg_printf("USB HID %s: DMA buffer alloc failed\r\n", kind);
        return false;
    }

    ep->active = 1;
    dbg_printf("USB HID: %s activated on slot %d (dci=%d)\r\n",
               kind, slot_id, ep->ep_dci);

    /* enqueue initial interrupt transfer to start polling */
    xhci_enqueue_transfer(slot_id, ep->ep_dci, ep->dma_buffer, max_packet);

    dbg_printf("USB HID: %s polling started on slot=%d ep=%d\r\n",
               kind, slot_id, ep->ep_dci);

    return true;
}

static bool hid_ep_disconnect(usb_hid_ep_t *ep, void *owner, size_t owner_size, u8 slot_id)
{
    if (!ep->active || ep->slot_id != slot_id)
    {
        return false;
    }
    ep->active = 0;
    if (ep->dma_buffer)
    {
        pmm_free(ep->dma_buffer);
        ep->dma_buffer = (0);
    }
    memset(owner, 0, owner_size);
    return true;
}

static void hid_process_keyboard_report(const u8 *data)
{
    /* boot protocol keyboard report: byte 0 = modifier bitmap, byte 1 = reserved,
       bytes 2-7 = up to 6 simultaneous key usage IDs */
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
            if (sc != 0)
            {
                keyboard_handle_scancode(sc, (u8)(usage == 0x54), true);
                last_new_usage = usage;

                /* start repeat tracking for non-toggle keys (exclude CapsLock 0x39) */
                if (usage != 0x39)
                {
                    hid_keyboard.repeat_usage     = usage;
                    hid_keyboard.repeat_sc        = sc;
                    hid_keyboard.repeat_phase     = 0;
                    hid_keyboard.repeat_next_tick = now + repeat_delay_ticks;
                }
            }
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
            u8 sc = hid_usage_to_scancode[prev_usage];
            if (sc != 0)
            {
                keyboard_handle_scancode(sc, (u8)(prev_usage == 0x54), false);
            }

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
            keyboard_handle_scancode(hid_keyboard.repeat_sc,
                                     (u8)(hid_keyboard.repeat_usage == 0x54),
                                     true);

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

    if (hid_keyboard.ep.report_count < 255)
    {
        hid_keyboard.ep.report_count++;
    }
}

static void hid_process_mouse_report(const u8 *data, u16 actual_len)
{
    /* parse boot protocol mouse report */
    u8 buttons = data[0];
    i8 dx      = (i8)data[1];
    i8 dy      = (i8)data[2];
    i8 wheel   = (actual_len >= 4) ? (i8)data[3] : 0;

    input_mouse_buttons(&hid_mouse.prev_buttons, buttons);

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

    if (hid_mouse.ep.report_count < 255)
    {
        hid_mouse.ep.report_count++;
    }
}

bool usb_hid_init_mouse(u8 slot_id, u8 interface_num, u8 ep_addr,
                        u16 max_packet, u8 interval)
{
    return hid_ep_init(&hid_mouse.ep, &hid_mouse, sizeof(hid_mouse),
                       "mouse", slot_id, interface_num, ep_addr,
                       max_packet, interval, 0);
}

bool usb_hid_init_keyboard(u8 slot_id, u8 interface_num, u8 ep_addr,
                           u16 max_packet, u8 interval)
{
    /* Use 32ms idle interval (8 * 4ms) so periodic reports drive software key-repeat. */
    return hid_ep_init(&hid_keyboard.ep, &hid_keyboard, sizeof(hid_keyboard),
                       "keyboard", slot_id, interface_num, ep_addr,
                       max_packet, interval, 8);
}

void usb_hid_process_transfer_event(u8 slot_id, u8 ep_dci, u32 cc, u16 remainder)
{
    bool keyboard_event = hid_ep_matches(&hid_keyboard.ep, slot_id, ep_dci);
    bool mouse_event    = hid_ep_matches(&hid_mouse.ep, slot_id, ep_dci);
    if (!keyboard_event && !mouse_event)
    {
        return;
    }

    usb_hid_ep_t *ep = keyboard_event ? &hid_keyboard.ep : &hid_mouse.ep;
    u16 actual_len = ep->max_packet - remainder;

    if (cc != CC_SUCCESS && cc != CC_SHORT_PACKET)
    {
        if (cc == CC_STALL)
        {
            xhci_schedule_ep_reset(slot_id, ep_dci);
            return;
        }
        dbg_printf("USB HID: transfer error cc=%d rem=%d, re-enqueueing\r\n",
                   cc, remainder);
        hid_ep_reenqueue(ep);
        return;
    }

    if (keyboard_event)
    {
        if (actual_len >= 8)
        {
            hid_process_keyboard_report((const u8 *)ep->dma_buffer);
        }
    }
    else
    {
        if (actual_len >= 3)
        {
            hid_process_mouse_report((const u8 *)ep->dma_buffer, actual_len);
        }
        else
        {
            dbg_printf("USB HID: short report (%d bytes), skipping\r\n", actual_len);
        }
    }

    /* perpetual polling -- re-enqueue for next report */
    hid_ep_reenqueue(ep);
}

bool usb_hid_mouse_active(void)
{
    return hid_mouse.ep.active != 0;
}

bool usb_hid_disconnect_slot(u8 slot_id)
{
    bool mouse_lost = hid_ep_disconnect(&hid_mouse.ep, &hid_mouse, sizeof(hid_mouse), slot_id);
    (void)hid_ep_disconnect(&hid_keyboard.ep, &hid_keyboard, sizeof(hid_keyboard), slot_id);
    return mouse_lost;
}

void usb_hid_reenqueue_ep(u8 slot_id, u8 ep_dci)
{
    if (hid_ep_matches(&hid_mouse.ep, slot_id, ep_dci))
    {
        hid_ep_reenqueue(&hid_mouse.ep);
    }
    else if (hid_ep_matches(&hid_keyboard.ep, slot_id, ep_dci))
    {
        hid_ep_reenqueue(&hid_keyboard.ep);
    }
}


