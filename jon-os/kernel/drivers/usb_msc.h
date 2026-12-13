#ifndef USB_MSC_H
#define USB_MSC_H

#include "usb.h"
#include <stdbool.h>

bool usb_msc_init(u8 slot_id, usb_iface_info_t *iface);
void usb_msc_process_transfer_event(u8 slot_id, u8 ep_dci, u32 cc, u16 remainder);
void usb_msc_disconnect_slot(u8 slot_id);

#endif /* USB_MSC_H */
