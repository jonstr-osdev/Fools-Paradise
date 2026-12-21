#ifndef USB_H
#define USB_H

#include "../lang/lang.h"
#include <stdbool.h>

/* ---- USB speed values (match xHCI PORTSC encoding) ---- */
#define USB_SPEED_FULL         1
#define USB_SPEED_LOW          2
#define USB_SPEED_HIGH         3
#define USB_SPEED_SUPER        4

/* ---- USB standard request types ---- */
#define USB_REQ_GET_STATUS        0x00
#define USB_REQ_CLEAR_FEATURE     0x01
#define USB_REQ_SET_FEATURE       0x03
#define USB_REQ_SET_ADDRESS       0x05
#define USB_REQ_GET_DESCRIPTOR    0x06
#define USB_REQ_SET_DESCRIPTOR    0x07
#define USB_REQ_GET_CONFIGURATION 0x08
#define USB_REQ_SET_CONFIGURATION 0x09

/* ---- USB descriptor types ---- */
#define USB_DESC_DEVICE        1
#define USB_DESC_CONFIG        2
#define USB_DESC_STRING        3
#define USB_DESC_INTERFACE     4
#define USB_DESC_ENDPOINT      5
#define USB_DESC_HID           0x21
#define USB_DESC_HID_REPORT    0x22

/* ---- USB setup packet (8 bytes) ---- */
typedef struct __attribute__((packed)) {
    u8  bmRequestType;
    u8  bRequest;
    u16 wValue;
    u16 wIndex;
    u16 wLength;
} usb_setup_packet_t;

/* ---- USB device descriptor (18 bytes) ---- */
typedef struct __attribute__((packed)) {
    u8  bLength;
    u8  bDescriptorType;
    u16 bcdUSB;
    u8  bDeviceClass;
    u8  bDeviceSubClass;
    u8  bDeviceProtocol;
    u8  bMaxPacketSize0;
    u16 idVendor;
    u16 idProduct;
    u16 bcdDevice;
    u8  iManufacturer;
    u8  iProduct;
    u8  iSerialNumber;
    u8  bNumConfigurations;
} usb_device_descriptor_t;

/* ---- USB configuration descriptor (9 bytes) ---- */
typedef struct __attribute__((packed)) {
    u8  bLength;
    u8  bDescriptorType;
    u16 wTotalLength;
    u8  bNumInterfaces;
    u8  bConfigurationValue;
    u8  iConfiguration;
    u8  bmAttributes;
    u8  bMaxPower;
} usb_config_descriptor_t;

/* ---- USB interface descriptor (9 bytes) ---- */
typedef struct __attribute__((packed)) {
    u8  bLength;
    u8  bDescriptorType;
    u8  bInterfaceNumber;
    u8  bAlternateSetting;
    u8  bNumEndpoints;
    u8  bInterfaceClass;
    u8  bInterfaceSubClass;
    u8  bInterfaceProtocol;
    u8  iInterface;
} usb_interface_descriptor_t;

/* ---- USB endpoint descriptor (7 bytes) ---- */
typedef struct __attribute__((packed)) {
    u8  bLength;
    u8  bDescriptorType;
    u8  bEndpointAddress;
    u8  bmAttributes;
    u16 wMaxPacketSize;
    u8  bInterval;
} usb_endpoint_descriptor_t;

/* ---- endpoint transfer types (bmAttributes bits 1:0) ---- */
#define USB_EP_TYPE_CONTROL    0
#define USB_EP_TYPE_ISOCH      1
#define USB_EP_TYPE_BULK       2
#define USB_EP_TYPE_INTERRUPT  3

/* ---- parsed endpoint info ---- */
#define MAX_USB_ENDPOINTS  4

typedef struct {
    u8  address;        /* bEndpointAddress (bit 7 = IN) */
    u8  type;           /* transfer type (bmAttributes & 3) */
    u16 max_packet;     /* wMaxPacketSize */
    u8  interval;       /* bInterval */
    u8  rsvd[3];
} usb_ep_info_t;

/* ---- parsed interface info ---- */
#define MAX_USB_INTERFACES 4

typedef struct {
    u8  number;         /* bInterfaceNumber */
    u8  iclass;         /* bInterfaceClass */
    u8  subclass;       /* bInterfaceSubClass */
    u8  protocol;       /* bInterfaceProtocol */
    u8  num_endpoints;
    u8  rsvd[3];
    usb_ep_info_t endpoints[MAX_USB_ENDPOINTS];
} usb_iface_info_t;

/* ---- device tracking ---- */
#define MAX_USB_DEVICES    32

typedef struct {
    u8  slot_id;
    u8  port;
    u8  speed;
    u8  configured;
    u16 vid;
    u16 pid;
    u8  device_class;
    u16 max_packet_size;
    u8  num_interfaces;
    u8  config_value;
    usb_iface_info_t interfaces[MAX_USB_INTERFACES];
} usb_device_t;

/* ---- public API ---- */
void         usb_init(void);
bool         usb_enumerate_port(u8 port);
void         usb_disconnect_port(u8 port);
void         usb_hotplug_entry(void);
usb_device_t *usb_get_device(u8 slot_id);
bool         usb_control_transfer(u8 slot_id, usb_setup_packet_t *setup,
                                  void *data, u16 len);
bool         usb_ctrl_req(u8 slot_id, u8 req_type, u8 req,
                          u16 val, u16 idx, void *data, u16 len);

#endif /* USB_H */
