#ifndef PS2_H
#define PS2_H

/* ---- PS/2 controller (i8042) shared ports ---- */

#define PS2_DATA_PORT           0x60
#define PS2_CMD_PORT            0x64

/* ---- PS/2 controller commands ---- */

#define PS2_CMD_READ_CONFIG     0x20
#define PS2_CMD_WRITE_CONFIG    0x60
#define PS2_CMD_ENABLE_AUX      0xA8
#define PS2_CMD_WRITE_MOUSE     0xD4

/* ---- PS/2 mouse device commands ---- */

#define MOUSE_CMD_SET_DEFAULTS      0xF6
#define MOUSE_CMD_SET_SAMPLE_RATE   0xF3
#define MOUSE_CMD_GET_DEVICE_ID     0xF2
#define MOUSE_CMD_ENABLE_REPORTING  0xF4

/* ---- PS/2 mouse protocol bits ---- */

#define MOUSE_ID_INTELLIMOUSE       0x03
#define MOUSE_BYTE0_ALWAYS_SET      0x08
#define MOUSE_BYTE0_OVERFLOW        0xC0
#define MOUSE_BYTE0_X_SIGN          0x10
#define MOUSE_BYTE0_Y_SIGN          0x20

/* ---- PS/2 controller config bits ---- */

#define PS2_CFG_AUX_IRQ_ENABLE      0x02

/* ---- scancode constants ---- */

#define SCANCODE_RELEASE_BIT        0x80
#define SCANCODE_MAKE_MASK          0x7F

#endif /* PS2_H */
