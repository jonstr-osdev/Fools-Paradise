#ifndef PS2_H
#define PS2_H

#include <stdbool.h>
#include <stdint.h>

/* ---- PS/2 controller (i8042) shared ports ---- */

#define PS2_DATA_PORT           0x60
#define PS2_CMD_PORT            0x64

/* ---- PS/2 controller commands ---- */

#define PS2_CMD_READ_CONFIG     0x20
#define PS2_CMD_WRITE_CONFIG    0x60
#define PS2_CMD_DISABLE_AUX     0xA7
#define PS2_CMD_ENABLE_AUX      0xA8
#define PS2_CMD_WRITE_MOUSE     0xD4

/* ---- PS/2 controller status & config bits ---- */

#define PS2_STATUS_OBF              0x01
#define PS2_STATUS_IBF              0x02
#define PS2_STATUS_AUX_DATA         0x20
#define PS2_CFG_AUX_IRQ_ENABLE      0x02
#define PS2_CFG_AUX_CLOCK_DIS       0x20

/* ---- PS/2 mouse device commands ---- */

#define MOUSE_CMD_SET_SCALING_1_1   0xE6
#define MOUSE_CMD_SET_RESOLUTION    0xE8
#define MOUSE_CMD_GET_DEVICE_ID     0xF2
#define MOUSE_CMD_SET_SAMPLE_RATE   0xF3
#define MOUSE_CMD_ENABLE_REPORTING  0xF4
#define MOUSE_CMD_DISABLE_REPORTING 0xF5
#define MOUSE_CMD_SET_DEFAULTS      0xF6
#define MOUSE_CMD_RESET             0xFF

#define MOUSE_RESP_ACK              0xFA
#define MOUSE_RESP_BAT_OK           0xAA

/* ---- PS/2 mouse protocol bits ---- */

#define MOUSE_ID_INTELLIMOUSE       0x03
#define MOUSE_BYTE0_ALWAYS_SET      0x08
#define MOUSE_BYTE0_X_OVF           0x40
#define MOUSE_BYTE0_Y_OVF           0x80
#define MOUSE_BYTE0_OVERFLOW        0xC0
#define MOUSE_BYTE0_X_SIGN          0x10
#define MOUSE_BYTE0_Y_SIGN          0x20

/* ---- scancode constants ---- */

#define SCANCODE_RELEASE_BIT        0x80
#define SCANCODE_MAKE_MASK          0x7F
#define SCANCODE_EXTENDED_E0        0xE0
#define SCANCODE_EXTENDED_E1        0xE1

/* Drain pending i8042 output bytes and route aux vs keyboard by status bit 5. */
void ps2_drain(bool discard_kbd);

#endif /* PS2_H */
