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
#define MOUSE_CMD_STATUS_REQUEST    0xE9
#define MOUSE_CMD_GET_DEVICE_ID     0xF2
#define MOUSE_CMD_SET_SAMPLE_RATE   0xF3
#define MOUSE_CMD_ENABLE_REPORTING  0xF4
#define MOUSE_CMD_DISABLE_REPORTING 0xF5
#define MOUSE_CMD_SET_DEFAULTS      0xF6
#define MOUSE_CMD_RESET             0xFF

#define MOUSE_RESP_ACK              0xFA
#define MOUSE_RESP_BAT_OK           0xAA

/* ---- Synaptics PS/2 touchpad protocol ---- */

#define SYN_QUE_IDENTIFY            0x00
#define SYN_QUE_MODES               0x01
#define SYN_QUE_CAPABILITIES        0x02
#define SYN_QUE_MODEL               0x03
#define SYN_QUE_RESOLUTION          0x08
#define SYN_QUE_EXT_CAPAB           0x09
#define SYN_QUE_EXT_CAPAB_0C        0x0C
#define SYN_QUE_EXT_MAX_COORDS      0x0D
#define SYN_QUE_EXT_MIN_COORDS      0x0F
#define SYN_QUE_MEXT_CAPAB_10       0x10

#define SYN_PS_SET_MODE2            0x14
#define SYN_PS_CLIENT_CMD           0x28

#define SYN_BIT_ABSOLUTE_MODE       0x80
#define SYN_BIT_HIGH_RATE           0x40
#define SYN_BIT_DISABLE_GESTURE     0x04
#define SYN_BIT_W_MODE              0x01

#define SYN_ID_MAGIC                0x47
#define SYN_MODEL_NEWABS_BIT        (1u << 7)
#define SYN_CAP_EXTENDED_BIT        (1u << 23)
#define SYN_CAP_MIDDLE_BTN_BIT      (1u << 18)
#define SYN_CAP_PASS_THROUGH_BIT    (1u << 7)
#define SYN_CAP_MULTIFINGER_BIT     (1u << 1)
#define SYN_CAP_PALMDETECT_BIT      (1u << 0)
#define SYN_CAP_CLICKPAD_BIT        (1u << 20)
#define SYN_CAP_ADV_GESTURE_BIT     (1u << 19)
#define SYN_CAP_MAX_DIM_BIT         (1u << 17)
#define SYN_CAP_MIN_DIM_BIT         (1u << 13)
#define SYN_CAP_IMAGE_SENSOR_BIT    (1u << 11)
#define SYN_CAP_EXT_BTN_STICK_BIT   (1u << 16)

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
