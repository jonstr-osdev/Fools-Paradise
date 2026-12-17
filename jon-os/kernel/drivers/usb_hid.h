#ifndef USB_HID_H
#define USB_HID_H

#include "../lang/lang.h"
#include <stdbool.h>

/* ---- HID class request codes ---- */
#define HID_SET_PROTOCOL       0x0B
#define HID_SET_IDLE           0x0A

/* ---- HID protocol values ---- */
#define HID_PROTOCOL_BOOT      0
#define HID_PROTOCOL_REPORT    1

/* ---- HID boot mouse state ---- */
typedef struct {
    u8   slot_id;
    u8   interface_num;
    u8   ep_addr;           /* endpoint address (e.g. 0x81) */
    u8   ep_dci;            /* xHCI endpoint DCI */
    u16  max_packet;
    u8   interval;
    u8   active;
    u8   prev_buttons;
    u8   report_count;      /* for throttled serial logging */
    u8   rsvd[2];
    void *dma_buffer;       /* pre-allocated 64-byte DMA buffer */
} usb_hid_mouse_t;

/* ---- HID boot keyboard state ---- */
typedef struct {
    u8   slot_id;
    u8   interface_num;
    u8   ep_addr;
    u8   ep_dci;
    u16  max_packet;
    u8   interval;
    u8   active;
    u8   prev_keys[6];     /* previous report key slots for release detection */
    u8   prev_modifiers;
    u8   report_count;
    void *dma_buffer;
    /* software key repeat (USB HID has no hardware typematic) */
    u8   repeat_usage;     /* HID usage currently held for repeat (0 = none) */
    u8   repeat_sc;        /* cached scancode for the repeating key */
    char repeat_ascii;     /* cached ASCII for the repeating key */
    u8   repeat_shift;     /* shift state when repeat started */
    unsigned long repeat_next_tick;  /* next tick at which to fire a repeat */
    u8   repeat_phase;     /* 0 = delay, 1 = repeating */
} usb_hid_keyboard_t;

/* ---- public API ---- */
bool usb_hid_init_mouse(u8 slot_id, u8 interface_num, u8 ep_addr,
                        u16 max_packet, u8 interval);
bool usb_hid_init_keyboard(u8 slot_id, u8 interface_num, u8 ep_addr,
                           u16 max_packet, u8 interval);
void usb_hid_process_transfer_event(u8 slot_id, u8 ep_dci, u32 cc, u16 remainder);
void usb_hid_reenqueue_ep(u8 slot_id, u8 ep_dci);
bool usb_hid_mouse_active(void);
bool usb_hid_disconnect_slot(u8 slot_id);

#endif /* USB_HID_H */
