/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - PS/2 Mouse driver -- IRQ 12
/  - Ported from strawberry mouse.c
/  - Fixed: mouse_wait type==1 had premature return inside while loop
/
*//*************************************************************************************/

#include "drivers/mouse.h"
#include "drivers/input.h"
#include "drivers/keyboard.h"
#include "drivers/ps2.h"
#include "arch/asm.h"
#include "arch/idt.h"
#include "arch/io.h"
#include "arch/pit.h"
#include "dbg.h"

#define MOUSE_IRQ              12

#define MOUSE_WAIT_TIMEOUT_MS  50        /* PS/2 controller timeout (ms) */
#define MOUSE_RESET_TIMEOUT_MS 500       /* PS/2 BAT self-test timeout (ms) */
#define MOUSE_PACKET_TIMEOUT_MS 150      /* inter-byte resync threshold (ms) */
#define MOUSE_BUTTON_MASK      0x07      /* bits [2:0] of byte 0 = L,R,M   */
#define MOUSE_BUTTON_COUNT     3

/* Intellimouse magic sequence sample rates */
#define INTELLIMOUSE_RATE_1    200
#define INTELLIMOUSE_RATE_2    100
#define INTELLIMOUSE_RATE_3    80

/* Synaptics nominal defaults & smooth absolute->relative conversion tuning */
#define SYN_XMIN_NOMINAL       1472
#define SYN_XMAX_NOMINAL       5472
#define SYN_YMIN_NOMINAL       1408
#define SYN_YMAX_NOMINAL       4448
#define SYN_RES_DEFAULT_X      42        /* ~42 raw units/mm on ThinkPad T470 */
#define SYN_RES_DEFAULT_Y      46        /* ~46 raw units/mm on ThinkPad T470 */
#define SYN_COUNTS_PER_MM      14        /* ~355 CPI linear (smooth 1px steps + full swipe turn) */
#define SYN_Z_TOUCH_ON         32        /* pressure threshold to start finger tracking */
#define SYN_Z_TOUCH_OFF        24        /* hysteresis release threshold */
#define SYN_MAX_STEP_RAW       320       /* reject multi-finger / thumb-rest centroid teleports */
#define SYN_AGM_STEP_RAW       160       /* tighter guard right after an AGM 2nd-finger packet */
#define SYN_MAX_DELTA_PX       28        /* per-80Hz-packet clamp (~2240 px/s max, zero 200px spikes) */
#define SYN_GAP_RESET_MS       65        /* re-anchor cleanly after missed-packet / lift gap */
#define SYN_SCROLL_STEP_RAW    180       /* ~4 mm two-finger vertical drag per scroll notch */

static int mouse_cycle = 0;
static unsigned char mouse_packet[6];
static int has_scroll = 0;               /* 1 = Intellimouse mode (4-byte packets) */
static unsigned long last_byte_ms = 0;   /* uptime of previous packet byte */

/* Synaptics native 6-byte 80 Hz absolute mode state */
static bool     syn_abs_mode      = false;
static uint32_t syn_identity      = 0;
static uint32_t syn_model_id      = 0;
static uint32_t syn_caps          = 0;
static uint32_t syn_ext_cap       = 0;
static uint32_t syn_ext_cap_0c    = 0;
static uint32_t syn_ext_cap_10    = 0;
static int      syn_x_min         = SYN_XMIN_NOMINAL;
static int      syn_x_max         = SYN_XMAX_NOMINAL;
static int      syn_y_min         = SYN_YMIN_NOMINAL;
static int      syn_y_max         = SYN_YMAX_NOMINAL;
static int      syn_x_res         = SYN_RES_DEFAULT_X;
static int      syn_y_res         = SYN_RES_DEFAULT_Y;

static bool     syn_touch_active  = false;
static int      syn_prev_x        = 0;
static int      syn_prev_y        = 0;
static int      syn_prev_w        = 0;
static int      syn_prev_z        = 0;
static int      syn_settle_pkts   = 0;
static int      syn_rem_x         = 0;
static int      syn_rem_y         = 0;
static unsigned long syn_last_touch_ms = 0;
static unsigned long syn_last_agm_ms   = 0;
static bool     syn_2f_active     = false;
static int      syn_2f_prev_y     = 0;
static int      syn_scroll_acc    = 0;
static uint8_t  syn_pad_btns      = 0;
static uint8_t  syn_stick_btns    = 0;
static uint8_t  syn_pt_btns       = 0;
static uint8_t  syn_click_latched = 0;

static uint8_t prev_buttons = 0;         /* previous button state for edge detection */
static volatile bool _mouse_irq_ready = false;
static volatile bool _mouse_probing = false;
static bool _mouse_initialized = false;


/* ---- controller wait & command helpers ---- */

static bool mouse_wait_timeout(int type, unsigned long timeout_ms)
{
    unsigned long start = pit_get_uptime_ms();
    uint8_t mask     = (type == 0) ? PS2_STATUS_OBF : PS2_STATUS_IBF;
    uint8_t expected = (type == 0) ? PS2_STATUS_OBF : 0;

    while (!pit_deadline_reached(start, timeout_ms))
    {
        if ((inb(PS2_CMD_PORT) & mask) == expected)
        {
            return true;
        }
    }
    return false;
}

static bool mouse_wait(int type)
{
    return mouse_wait_timeout(type, MOUSE_WAIT_TIMEOUT_MS);
}

static bool mouse_write(unsigned char val)
{
    if (!mouse_wait(1))
    {
        return false;
    }
    outb(PS2_CMD_PORT, PS2_CMD_WRITE_MOUSE);
    if (!mouse_wait(1))
    {
        return false;
    }
    outb(PS2_DATA_PORT, val);
    return true;
}

/* Bounded i8042 waits safe to run with IRQs masked (no PIT tick dependency). */
static bool _mouse_wait_ibf_cli(void)
{
    for (uint32_t i = 0; i < 100000; i++)
    {
        if ((inb(PS2_CMD_PORT) & PS2_STATUS_IBF) == 0)
        {
            return true;
        }
        __asm__ volatile("pause");
    }
    return false;
}

static bool _mouse_read_ctrl_cli(uint8_t *out)
{
    for (uint32_t i = 0; i < 100000; i++)
    {
        uint8_t status = inb(PS2_CMD_PORT);
        if (status & PS2_STATUS_OBF)
        {
            uint8_t data = inb(PS2_DATA_PORT);
            if (status & PS2_STATUS_AUX_DATA)
            {
                continue; /* discard stale aux byte while waiting for ctrl cfg */
            }
            *out = data;
            return true;
        }
        __asm__ volatile("pause");
    }
    return false;
}

/* Drain pending i8042 OBF bytes with IRQs already masked, buffering non-AUX
 * keyboard bytes so the caller can replay them after restoring interrupts. */
static void _mouse_drain_obf_cli(uint8_t *kbd_q, int max_bytes, int *kbd_n)
{
    for (int i = 0; i < max_bytes; i++)
    {
        uint8_t st = inb(PS2_CMD_PORT);
        if (!(st & PS2_STATUS_OBF))
        {
            break;
        }
        uint8_t d = inb(PS2_DATA_PORT);
        if (!(st & PS2_STATUS_AUX_DATA) && *kbd_n < max_bytes)
        {
            kbd_q[(*kbd_n)++] = d;
        }
    }
}

/* Atomically read-modify-write the i8042 command byte with IRQs masked so
 * IRQ1 cannot steal the READ_CONFIG response or inject a scancode. */
static bool mouse_update_ctrl_config(uint8_t set_mask, uint8_t clear_mask)
{
    uint8_t kbd_q[16];
    int kbd_n = 0;
    bool ok = false;

    uint64_t flags = cpu_save_cli();
    _mouse_drain_obf_cli(kbd_q, 16, &kbd_n);

    if (_mouse_wait_ibf_cli())
    {
        outb(PS2_CMD_PORT, PS2_CMD_READ_CONFIG);
        uint8_t cfg = 0;
        if (_mouse_read_ctrl_cli(&cfg))
        {
            cfg = (uint8_t)((cfg | set_mask) & (uint8_t)~clear_mask);
            if (_mouse_wait_ibf_cli())
            {
                outb(PS2_CMD_PORT, PS2_CMD_WRITE_CONFIG);
                if (_mouse_wait_ibf_cli())
                {
                    outb(PS2_DATA_PORT, cfg);
                    ok = true;
                }
            }
        }
    }

    cpu_restore_flags(flags);

    for (int i = 0; i < kbd_n; i++)
    {
        keyboard_rx_byte(kbd_q[i]);
    }
    return ok;
}

/* Read one byte from the PS/2 AUX device (AUX_DATA == 1), forwarding any
 * interleaved keyboard bytes so we never steal or lose keystrokes. */
static bool mouse_read_aux_byte(uint8_t *out, unsigned long timeout_ms)
{
    unsigned long start = pit_get_uptime_ms();

    while (!pit_deadline_reached(start, timeout_ms))
    {
        uint64_t flags = cpu_save_cli();
        uint8_t status = inb(PS2_CMD_PORT);
        if (status & PS2_STATUS_OBF)
        {
            uint8_t data = inb(PS2_DATA_PORT);
            cpu_restore_flags(flags);
            if (status & PS2_STATUS_AUX_DATA)
            {
                *out = data;
                return true;
            }
            keyboard_rx_byte(data);
            continue;
        }
        cpu_restore_flags(flags);
        __asm__ volatile("pause");
    }
    return false;
}

static bool mouse_cmd(uint8_t cmd)
{
    uint8_t ack = 0;
    if (!mouse_write(cmd) || !mouse_read_aux_byte(&ack, MOUSE_WAIT_TIMEOUT_MS))
    {
        return false;
    }
    return ack == MOUSE_RESP_ACK;
}

static bool mouse_cmd_arg(uint8_t cmd, uint8_t arg)
{
    return mouse_cmd(cmd) && mouse_cmd(arg);
}

static void mouse_flush(void)
{
    uint8_t kbd_q[64];
    int kbd_n = 0;

    uint64_t flags = cpu_save_cli();
    _mouse_drain_obf_cli(kbd_q, 64, &kbd_n);
    cpu_restore_flags(flags);

    for (int i = 0; i < kbd_n; i++)
    {
        keyboard_rx_byte(kbd_q[i]);
    }
}

static void mouse_reset_parser(void)
{
    mouse_flush();
    mouse_cycle       = 0;
    prev_buttons      = 0;
    last_byte_ms      = 0;
    syn_touch_active  = false;
    syn_prev_w        = 0;
    syn_prev_z        = 0;
    syn_settle_pkts   = 0;
    syn_rem_x         = 0;
    syn_rem_y         = 0;
    syn_last_touch_ms = 0;
    syn_last_agm_ms   = 0;
    syn_2f_active     = false;
    syn_scroll_acc    = 0;
    syn_pad_btns      = 0;
    syn_stick_btns    = 0;
    syn_pt_btns       = 0;
    syn_click_latched = 0;
}

/* ---- Synaptics PS/2 command & 6-byte absolute packet helpers ---- */

/* Linux libps2 ps2_sliced_command: 0xE6 then 4x (0xE8, 2-bit slice MSB->LSB). */
static bool _syn_sliced_cmd(uint8_t cmd)
{
    if (!mouse_cmd(MOUSE_CMD_SET_SCALING_1_1))
    {
        return false;
    }
    for (int shift = 6; shift >= 0; shift -= 2)
    {
        if (!mouse_cmd_arg(MOUSE_CMD_SET_RESOLUTION, (uint8_t)((cmd >> shift) & 0x03u)))
        {
            return false;
        }
    }
    return true;
}

/* Query 3-byte Synaptics info register via sliced command + 0xE9 Status Request. */
static bool _syn_query_raw(uint8_t query, uint8_t resp[3])
{
    if (!_syn_sliced_cmd(query) || !mouse_cmd(MOUSE_CMD_STATUS_REQUEST))
    {
        return false;
    }
    for (int i = 0; i < 3; i++)
    {
        if (!mouse_read_aux_byte(&resp[i], MOUSE_WAIT_TIMEOUT_MS))
        {
            return false;
        }
    }
    return true;
}

static bool _syn_query_u24(uint8_t query, uint32_t *out)
{
    uint8_t r[3] = { 0, 0, 0 };
    if (!_syn_query_raw(query, r))
    {
        return false;
    }
    *out = ((uint32_t)r[0] << 16) | ((uint32_t)r[1] << 8) | (uint32_t)r[2];
    return true;
}

static bool _syn_set_mode(uint8_t mode)
{
    if (!_syn_sliced_cmd(mode))
    {
        return false;
    }
    return mouse_cmd_arg(MOUSE_CMD_SET_SAMPLE_RATE, SYN_PS_SET_MODE2);
}

/* Send a byte to the Synaptics pass-through child (ThinkPad TrackPoint). */
static bool _syn_pt_write(uint8_t byte)
{
    if (!_syn_sliced_cmd(byte))
    {
        return false;
    }
    return mouse_cmd_arg(MOUSE_CMD_SET_SAMPLE_RATE, SYN_PS_CLIENT_CMD);
}

static void _mouse_decode_rel3(uint8_t b0, uint8_t b1, uint8_t b2,
                               int *out_dx, int *out_dy)
{
    int x_off = b1;
    int y_off = b2;
    if (b0 & MOUSE_BYTE0_X_OVF)
    {
        x_off = (b0 & MOUSE_BYTE0_X_SIGN) ? -255 : 255;
    }
    else if (b0 & MOUSE_BYTE0_X_SIGN)
    {
        x_off |= ~0xFF;
    }

    if (b0 & MOUSE_BYTE0_Y_OVF)
    {
        y_off = (b0 & MOUSE_BYTE0_Y_SIGN) ? -255 : 255;
    }
    else if (b0 & MOUSE_BYTE0_Y_SIGN)
    {
        y_off |= ~0xFF;
    }

    *out_dx = x_off;
    *out_dy = -y_off;
}

static void _syn_process_packet(const uint8_t b[6])
{
    unsigned long now = pit_get_uptime_ms();

    if (!input_ps2_mouse_enabled())
    {
        prev_buttons      = 0;
        syn_touch_active  = false;
        syn_settle_pkts   = 0;
        syn_2f_active     = false;
        syn_pad_btns      = 0;
        syn_stick_btns    = 0;
        syn_pt_btns       = 0;
        syn_click_latched = 0;
        return;
    }

    /* Pass-through packet from TrackPoint child: Linux synaptics_is_pt_packet() */
    if ((syn_caps & SYN_CAP_PASS_THROUGH_BIT) &&
        (b[0] & 0xFCu) == 0x84u && (b[3] & 0xCCu) == 0xC4u)
    {
        /* Embedded 3-byte PS/2 packet resides in (b[1], b[4], b[5]).
         * Require bit 3 of b[1] set so stray 0xFA ACKs are ignored. */
        if (b[1] & MOUSE_BYTE0_ALWAYS_SET)
        {
            int dx = 0;
            int dy = 0;
            _mouse_decode_rel3(b[1], b[4], b[5], &dx, &dy);
            if (dx != 0 || dy != 0)
            {
                input_mouse_delta(dx, dy);
            }
            syn_pt_btns = (uint8_t)(b[1] & MOUSE_BUTTON_MASK);
            input_mouse_buttons(&prev_buttons,
                                (uint8_t)(syn_pad_btns | syn_stick_btns | syn_pt_btns));
        }
        return;
    }

    /* Decode Synaptics NewAbs 6-byte packet (Linux synaptics_parse_hw_state). */
    int w = (int)(((b[0] & 0x30u) >> 2) |
                  ((b[0] & 0x04u) >> 1) |
                  ((b[3] & 0x04u) >> 2));

    /* AGM secondary-finger packet (w == 2 on AGM/ImageSensor pads): record
     * timestamp so adjacent primary packets guard against finger-slot swaps. */
    bool has_agm = ((syn_ext_cap_0c & (SYN_CAP_ADV_GESTURE_BIT | SYN_CAP_IMAGE_SENSOR_BIT)) != 0);
    if (has_agm && w == 2)
    {
        syn_last_agm_ms = now;
        return;
    }

    int x = (int)(((b[3] & 0x10u) << 8) |
                  ((b[1] & 0x0Fu) << 8) |
                  b[4]);
    int y = (int)(((b[3] & 0x20u) << 7) |
                  ((b[1] & 0xF0u) << 4) |
                  b[5]);
    int z = (int)b[2];

    /* Extended buttons (ThinkPad T470 physical TrackPoint L/M/R buttons above pad). */
    uint32_t n_ext_btn = (syn_ext_cap >> 12) & 0x0Fu;
    if (n_ext_btn > 0 && n_ext_btn <= 8)
    {
        uint32_t fw_major = syn_identity & 0x0Fu;
        uint32_t fw_minor = (syn_identity >> 16) & 0xFFu;
        uint32_t fw_full  = (fw_major << 8) | fw_minor;

        if ((b[0] ^ b[3]) & 0x02u)
        {
            uint32_t ext_bits = (n_ext_btn + 1u) >> 1;
            uint32_t ext_mask = (1u << ext_bits) - 1u;
            uint32_t eb       = (b[4] & ext_mask) | ((b[5] & ext_mask) << ext_bits);

            /* Low ext_bits of b[4]/b[5] carry button bits, not position bits. */
            x &= ~(int)ext_mask;
            y &= ~(int)ext_mask;

            if (syn_ext_cap_10 & SYN_CAP_EXT_BTN_STICK_BIT)
            {
                uint8_t sb = 0;
                if (eb & 0x01u)
                {
                    sb |= 0x01u; /* TrackPoint Left   -> Mouse Left */
                }
                if (eb & 0x04u)
                {
                    sb |= 0x02u; /* TrackPoint Right  -> Mouse Right */
                }
                if (eb & 0x02u)
                {
                    sb |= 0x04u; /* TrackPoint Middle -> Mouse Middle */
                }
                syn_stick_btns = sb;
            }
        }
        else if (fw_full != 0x801u && fw_full != 0x802u)
        {
            /* Linux quirk: only FW 8.1/8.2 omit buttons when ExtBit is 0;
             * all other firmware reports released buttons with ExtBit == 0. */
            syn_stick_btns = 0;
        }
    }

    if (x > 8176)
    {
        x -= 8192;
    }
    else if (x == 8176)
    {
        x = syn_x_max;
    }
    if (y > 8176)
    {
        y -= 8192;
    }
    else if (y == 8176)
    {
        y = syn_y_max;
    }

    /* TouchPad physical buttons / ClickPad bottom-right right-click zone. */
    uint8_t prev_pad_btns = syn_pad_btns;
    if (syn_ext_cap_0c & SYN_CAP_CLICKPAD_BIT)
    {
        bool click_down = (((b[0] ^ b[3]) & 0x01u) != 0);
        if (!click_down)
        {
            syn_click_latched = 0;
        }
        else if (syn_click_latched == 0)
        {
            int x_span = (syn_x_max > syn_x_min) ? (syn_x_max - syn_x_min) : 4000;
            int y_span = (syn_y_max > syn_y_min) ? (syn_y_max - syn_y_min) : 3000;
            bool in_rzone = (z >= SYN_Z_TOUCH_OFF && x > 1 && y > 1 &&
                             x > (syn_x_min + (x_span * 55) / 100) &&
                             y < (syn_y_min + (y_span * 28) / 100));
            bool two_finger = ((syn_caps & SYN_CAP_EXTENDED_BIT) != 0 && w == 0 && z >= SYN_Z_TOUCH_OFF);
            syn_click_latched = (in_rzone || two_finger) ? 0x02u : 0x01u;
        }
        syn_pad_btns = syn_click_latched;
    }
    else
    {
        uint8_t pb = (uint8_t)(b[0] & 0x03u);
        if ((syn_caps & SYN_CAP_MIDDLE_BTN_BIT) && ((b[0] ^ b[3]) & 0x01u))
        {
            pb |= 0x04u;
        }
        syn_pad_btns = pb;
    }
    bool pad_click_edge = ((syn_ext_cap_0c & SYN_CAP_CLICKPAD_BIT) != 0) &&
                          (syn_pad_btns != prev_pad_btns);

    /* Finger contact tracking & sub-pixel fixed-point delta generation at 80 Hz. */
    bool has_ext = ((syn_caps & SYN_CAP_EXTENDED_BIT) != 0);
    bool lifted  = (x <= 1) || (y <= 1) || (syn_touch_active || syn_2f_active
                                            ? (z < SYN_Z_TOUCH_OFF)
                                            : (z < SYN_Z_TOUCH_ON));

    if (lifted)
    {
        syn_touch_active = false;
        syn_settle_pkts  = 0;
        syn_2f_active    = false;
        syn_rem_x        = 0;
        syn_rem_y        = 0;
        syn_scroll_acc   = 0;
    }
    else if (has_ext && w == 0)
    {
        /* Two fingers on touchpad -> vertical scroll (Synaptics Y increases upward). */
        syn_touch_active = false;
        syn_settle_pkts  = 0;
        syn_rem_x        = 0;
        syn_rem_y        = 0;
        if (!syn_2f_active)
        {
            syn_2f_active  = true;
            syn_2f_prev_y  = y;
            syn_scroll_acc = 0;
        }
        else
        {
            int dy_raw = y - syn_2f_prev_y;
            syn_2f_prev_y = y;
            if (dy_raw > -SYN_MAX_STEP_RAW && dy_raw < SYN_MAX_STEP_RAW)
            {
                syn_scroll_acc += dy_raw;
                while (syn_scroll_acc >= SYN_SCROLL_STEP_RAW)
                {
                    input_mouse_scroll(1);
                    syn_scroll_acc -= SYN_SCROLL_STEP_RAW;
                }
                while (syn_scroll_acc <= -SYN_SCROLL_STEP_RAW)
                {
                    input_mouse_scroll(-1);
                    syn_scroll_acc += SYN_SCROLL_STEP_RAW;
                }
            }
        }
    }
    else if (!has_ext || (w >= 4 && w <= 11))
    {
        /* Single normal finger (w >= 12 is palm; w == 1..3 is 3-finger/AGM/PT). */
        bool from_2f = syn_2f_active;
        syn_2f_active  = false;
        syn_scroll_acc = 0;

        bool gap_reset = syn_touch_active &&
                         ((now - syn_last_touch_ms) > SYN_GAP_RESET_MS);
        syn_last_touch_ms = now;

        if (!syn_touch_active || gap_reset || from_2f)
        {
            syn_touch_active = true;
            syn_settle_pkts  = 2; /* let capacitive centroid settle 2 packets on touch-down / 2f release */
            syn_prev_x       = x;
            syn_prev_y       = y;
            syn_prev_w       = w;
            syn_prev_z       = z;
            syn_rem_x        = 0;
            syn_rem_y        = 0;
        }
        else if (syn_settle_pkts > 0 || pad_click_edge)
        {
            if (syn_settle_pkts > 0)
            {
                syn_settle_pkts--;
            }
            syn_prev_x = x;
            syn_prev_y = y;
            syn_prev_w = w;
            syn_prev_z = z;
            syn_rem_x  = 0;
            syn_rem_y  = 0;
        }
        else
        {
            int rx = x - syn_prev_x;
            int ry = syn_prev_y - y; /* invert Y: Synaptics bottom-to-top -> screen down */
            int dw = w - syn_prev_w;
            int dz = z - syn_prev_z;
            if (dw < 0)
            {
                dw = -dw;
            }
            if (dz < 0)
            {
                dz = -dz;
            }
            syn_prev_x = x;
            syn_prev_y = y;
            syn_prev_w = w;
            syn_prev_z = z;

            bool near_agm  = has_agm && (syn_last_agm_ms != 0) &&
                             ((now - syn_last_agm_ms) <= 40);
            int  max_step  = near_agm ? SYN_AGM_STEP_RAW : SYN_MAX_STEP_RAW;
            bool unstable  = (has_ext && dw >= 3) || (z < 45 && dz > 28);

            if (!unstable &&
                rx > -max_step && rx < max_step &&
                ry > -max_step && ry < max_step)
            {
                int den_x = (syn_x_res > 0) ? syn_x_res : SYN_RES_DEFAULT_X;
                int den_y = (syn_y_res > 0) ? syn_y_res : SYN_RES_DEFAULT_Y;

                syn_rem_x += rx * SYN_COUNTS_PER_MM;
                syn_rem_y += ry * SYN_COUNTS_PER_MM;

                int dx = syn_rem_x / den_x;
                int dy = syn_rem_y / den_y;
                syn_rem_x -= dx * den_x;
                syn_rem_y -= dy * den_y;

                if (dx > SYN_MAX_DELTA_PX)
                {
                    dx = SYN_MAX_DELTA_PX;
                }
                else if (dx < -SYN_MAX_DELTA_PX)
                {
                    dx = -SYN_MAX_DELTA_PX;
                }
                if (dy > SYN_MAX_DELTA_PX)
                {
                    dy = SYN_MAX_DELTA_PX;
                }
                else if (dy < -SYN_MAX_DELTA_PX)
                {
                    dy = -SYN_MAX_DELTA_PX;
                }

                if (dx != 0 || dy != 0)
                {
                    input_mouse_delta(dx, dy);
                }
            }
            else
            {
                syn_rem_x = 0;
                syn_rem_y = 0;
            }
        }
    }
    else
    {
        /* Palm or 3+ finger gesture: break tracking cleanly to prevent cursor jump. */
        syn_touch_active = false;
        syn_settle_pkts  = 0;
        syn_2f_active    = false;
        syn_rem_x        = 0;
        syn_rem_y        = 0;
    }

    input_mouse_buttons(&prev_buttons,
                        (uint8_t)(syn_pad_btns | syn_stick_btns | syn_pt_btns));
}

static bool _syn_probe_and_init(void)
{
    uint8_t id_resp[3] = { 0, 0, 0 };
    if (!_syn_query_raw(SYN_QUE_IDENTIFY, id_resp) || id_resp[1] != SYN_ID_MAGIC)
    {
        return false;
    }

    syn_identity   = ((uint32_t)id_resp[0] << 16) | ((uint32_t)id_resp[1] << 8) | (uint32_t)id_resp[2];
    syn_model_id   = 0;
    syn_caps       = 0;
    syn_ext_cap    = 0;
    syn_ext_cap_0c = 0;
    syn_ext_cap_10 = 0;
    syn_x_min      = SYN_XMIN_NOMINAL;
    syn_x_max      = SYN_XMAX_NOMINAL;
    syn_y_min      = SYN_YMIN_NOMINAL;
    syn_y_max      = SYN_YMAX_NOMINAL;
    syn_x_res      = SYN_RES_DEFAULT_X;
    syn_y_res      = SYN_RES_DEFAULT_Y;

    uint32_t fw_major = syn_identity & 0x0Fu;
    uint32_t fw_minor = (syn_identity >> 16) & 0xFFu;
    uint32_t fw_full  = (fw_major << 8) | fw_minor;

    (void)_syn_query_u24(SYN_QUE_MODEL, &syn_model_id);
    if (fw_full >= 0x705u)
    {
        uint8_t m_resp[3] = { 0, 0, 0 };
        if (_syn_query_raw(SYN_QUE_MODES, m_resp) && (m_resp[0] & 0x02u))
        {
            (void)_syn_query_u24(SYN_QUE_MEXT_CAPAB_10, &syn_ext_cap_10);
        }
    }
    if (_syn_query_u24(SYN_QUE_CAPABILITIES, &syn_caps))
    {
        if (!(syn_caps & SYN_CAP_EXTENDED_BIT))
        {
            syn_caps = 0;
        }
        uint32_t ext_reqs = (syn_caps >> 20) & 0x07u;
        if (ext_reqs >= 1u)
        {
            (void)_syn_query_u24(SYN_QUE_EXT_CAPAB, &syn_ext_cap);
        }
        if (ext_reqs >= 4u)
        {
            (void)_syn_query_u24(SYN_QUE_EXT_CAPAB_0C, &syn_ext_cap_0c);
        }
        if (fw_major >= 4u)
        {
            uint8_t res_r[3] = { 0, 0, 0 };
            if (_syn_query_raw(SYN_QUE_RESOLUTION, res_r) &&
                res_r[0] != 0 && (res_r[1] & 0x80u) && res_r[2] != 0)
            {
                syn_x_res = (int)res_r[0];
                syn_y_res = (int)res_r[2];
            }
            if (ext_reqs >= 5u && (syn_ext_cap_0c & SYN_CAP_MAX_DIM_BIT))
            {
                uint8_t max_r[3] = { 0, 0, 0 };
                if (_syn_query_raw(SYN_QUE_EXT_MAX_COORDS, max_r))
                {
                    syn_x_max = (int)(((uint32_t)max_r[0] << 5) | (((uint32_t)max_r[1] & 0x0Fu) << 1));
                    syn_y_max = (int)(((uint32_t)max_r[2] << 5) | (((uint32_t)max_r[1] & 0xF0u) >> 3));
                }
            }
            if ((syn_ext_cap_0c & SYN_CAP_MIN_DIM_BIT) && (ext_reqs >= 7u || fw_full == 0x801u))
            {
                uint8_t min_r[3] = { 0, 0, 0 };
                if (_syn_query_raw(SYN_QUE_EXT_MIN_COORDS, min_r))
                {
                    syn_x_min = (int)(((uint32_t)min_r[0] << 5) | (((uint32_t)min_r[1] & 0x0Fu) << 1));
                    syn_y_min = (int)(((uint32_t)min_r[2] << 5) | (((uint32_t)min_r[1] & 0xF0u) >> 3));
                }
            }
        }
    }

    uint8_t mode = SYN_BIT_HIGH_RATE;
    bool use_abs = ((syn_model_id & SYN_MODEL_NEWABS_BIT) != 0);
    if (use_abs)
    {
        mode |= SYN_BIT_ABSOLUTE_MODE;
        if (fw_major >= 4u)
        {
            mode |= SYN_BIT_DISABLE_GESTURE;
        }
        if (syn_caps & SYN_CAP_EXTENDED_BIT)
        {
            mode |= SYN_BIT_W_MODE;
        }
    }

    if (!_syn_set_mode(mode))
    {
        return false;
    }

    /* Let firmware settle mode switch; enable TrackPoint pass-through if present. */
    pit_sleep_ms(10);
    if (use_abs && (syn_caps & SYN_CAP_PASS_THROUGH_BIT))
    {
        (void)_syn_pt_write(MOUSE_CMD_ENABLE_REPORTING);
        pit_sleep_ms(10);
        mouse_flush();
    }

    syn_abs_mode = use_abs;
    dbg_printf("MOUSE: Synaptics fw=%d.%d model=0x%x cap=0x%x ext=0x%x ex0c=0x%x ex10=0x%x "
               "res=%dx%d x=%d..%d y=%d..%d mode=0x%x\r\n",
               fw_major, fw_minor, syn_model_id, syn_caps, syn_ext_cap,
               syn_ext_cap_0c, syn_ext_cap_10, syn_x_res, syn_y_res,
               syn_x_min, syn_x_max, syn_y_min, syn_y_max, (uint32_t)mode);
    return true;
}

/* ---- PS/2 aux byte decoder & IRQ 12 handler ---- */

bool mouse_irq_ready(void)
{
    return _mouse_irq_ready;
}

bool mouse_probing(void)
{
    return _mouse_probing;
}

void mouse_rx_byte(uint8_t byte)
{
    unsigned long now = pit_get_uptime_ms();
    if (mouse_cycle != 0 && (now - last_byte_ms) > MOUSE_PACKET_TIMEOUT_MS)
    {
        mouse_cycle = 0;
    }
    last_byte_ms = now;

    if (syn_abs_mode)
    {
        /* Synaptics NewAbs 6-byte framing: byte 0 bits[7:6]==10, byte 3 bits[7:6]==11. */
        if (mouse_cycle == 0)
        {
            if ((byte & 0xC0u) != 0x80u)
            {
                return;
            }
            mouse_packet[0] = byte;
            mouse_cycle = 1;
            return;
        }
        if (mouse_cycle == 3 && (byte & 0xC0u) != 0xC0u)
        {
            if ((byte & 0xC0u) == 0x80u)
            {
                mouse_packet[0] = byte;
                mouse_cycle = 1;
            }
            else
            {
                mouse_cycle = 0;
            }
            return;
        }
        mouse_packet[mouse_cycle++] = byte;
        if (mouse_cycle >= 6)
        {
            mouse_cycle = 0;
            _syn_process_packet(mouse_packet);
        }
        return;
    }

    switch (mouse_cycle)
    {
    case 0:
        mouse_packet[0] = byte;
        /* bit 3 of byte 0 is always set in a valid PS/2 packet --
           if it's clear we're reading mid-packet, so re-sync */
        if (mouse_packet[0] & MOUSE_BYTE0_ALWAYS_SET)
        {
            mouse_cycle++;
        }
        break;
    case 1:
        mouse_packet[1] = byte;
        mouse_cycle++;
        break;
    case 2:
        mouse_packet[2] = byte;
        if (has_scroll)
        {
            mouse_cycle++;
            break;
        }
        mouse_cycle = 0;
        goto process_packet;
    case 3:
        mouse_packet[3] = byte;
        mouse_cycle = 0;

        /* byte 3 is signed scroll delta -- post event if non-zero */
        if (input_ps2_mouse_enabled())
        {
            int8_t zdelta = (int8_t)mouse_packet[3];
            if (zdelta != 0)
            {
                input_mouse_scroll((zdelta > 0) ? 1 : -1);
            }
        }

    process_packet:
        if (!input_ps2_mouse_enabled())
        {
            prev_buttons = 0;
            break;
        }

        /* 9-bit two's complement: low 8 bits in bytes 1/2,
           sign (9th bit) in byte 0 bits 4 (X) and 5 (Y).
           Clamp on overflow instead of dropping fast flicks or clicks. */
        int dx = 0;
        int dy = 0;
        _mouse_decode_rel3(mouse_packet[0], mouse_packet[1], mouse_packet[2], &dx, &dy);
        if (dx != 0 || dy != 0)
        {
            input_mouse_delta(dx, dy);
        }

        input_mouse_buttons(&prev_buttons, mouse_packet[0] & MOUSE_BUTTON_MASK);
        break;
    }
}

void mouse_set_reporting(bool enable)
{
    if (!_mouse_initialized)
    {
        return;
    }

    _mouse_probing = true;
    _mouse_irq_ready = false;
    (void)mouse_cmd(enable ? MOUSE_CMD_ENABLE_REPORTING
                           : MOUSE_CMD_DISABLE_REPORTING);
    mouse_reset_parser();
    _mouse_irq_ready = enable;
    _mouse_probing = false;
}

void mouse_disable(void)
{
    _mouse_probing = true;
    _mouse_irq_ready = false;
    (void)mouse_cmd(MOUSE_CMD_DISABLE_REPORTING);

    (void)mouse_update_ctrl_config(PS2_CFG_AUX_CLOCK_DIS, PS2_CFG_AUX_IRQ_ENABLE);

    if (mouse_wait(1))
    {
        outb(PS2_CMD_PORT, PS2_CMD_DISABLE_AUX);
    }

    mouse_reset_parser();
    _mouse_probing = false;
}

static void mouse_handler(registers_t *r)
{
    (void) r;
    ps2_drain(false);
}


/* ---- public API ---- */

void mouse_init(unsigned int s_width, unsigned int s_height)
{
    (void)s_width;
    (void)s_height;

    _mouse_probing = true;
    _mouse_irq_ready = false;

    /* flush stale controller output before touching aux config */
    mouse_flush();

    /* enable auxiliary device */
    if (mouse_wait(1))
    {
        outb(PS2_CMD_PORT, PS2_CMD_ENABLE_AUX);
    }

    /* enable aux IRQ and clear aux clock disable (bit 5) atomically */
    (void)mouse_update_ctrl_config(PS2_CFG_AUX_IRQ_ENABLE, PS2_CFG_AUX_CLOCK_DIS);

    /* stop any active BIOS streaming before reset/probing */
    (void)mouse_cmd(MOUSE_CMD_DISABLE_REPORTING);
    mouse_flush();

    /* reset mouse and drain BAT (0xAA 0x00) cleanly */
    uint8_t bat = 0, dev_id_boot = 0;
    if (mouse_write(MOUSE_CMD_RESET))
    {
        uint8_t resp = 0;
        if (mouse_read_aux_byte(&resp, MOUSE_RESET_TIMEOUT_MS) && resp == MOUSE_RESP_ACK)
        {
            (void)mouse_read_aux_byte(&bat, MOUSE_RESET_TIMEOUT_MS);
            (void)mouse_read_aux_byte(&dev_id_boot, MOUSE_WAIT_TIMEOUT_MS);
        }
    }
    mouse_flush();

    /* Probe Synaptics TouchPad (ThinkPad T470): unlock 80 Hz 6-byte Absolute Mode.
     * Standard PS/2 mice return resolution (0..3) in status byte 1, never 0x47. */
    syn_abs_mode = false;
    has_scroll   = 0;
    bool is_syn  = _syn_probe_and_init();

    if (!is_syn)
    {
        (void)mouse_cmd(MOUSE_CMD_SET_DEFAULTS);
        (void)mouse_cmd(MOUSE_CMD_SET_SCALING_1_1);
        (void)mouse_cmd_arg(MOUSE_CMD_SET_RESOLUTION, 0x03); /* 8 counts/mm */

        /* Intellimouse probe: set sample rate 200, 100, 80 (all must ACK),
           then read device ID -- 0x03 means 4-byte packets with scroll wheel */
        if (mouse_cmd_arg(MOUSE_CMD_SET_SAMPLE_RATE, INTELLIMOUSE_RATE_1) &&
            mouse_cmd_arg(MOUSE_CMD_SET_SAMPLE_RATE, INTELLIMOUSE_RATE_2) &&
            mouse_cmd_arg(MOUSE_CMD_SET_SAMPLE_RATE, INTELLIMOUSE_RATE_3) &&
            mouse_cmd(MOUSE_CMD_GET_DEVICE_ID))
        {
            uint8_t dev_id = 0;
            if (mouse_read_aux_byte(&dev_id, MOUSE_WAIT_TIMEOUT_MS) &&
                dev_id == MOUSE_ID_INTELLIMOUSE)
            {
                has_scroll = 1;
            }
        }

        /* higher report rate after Intellimouse probe for responsive tracking */
        (void)mouse_cmd_arg(MOUSE_CMD_SET_SAMPLE_RATE, 200);
    }

    /* enable data reporting */
    bool rep_ok = mouse_cmd(MOUSE_CMD_ENABLE_REPORTING);
    mouse_reset_parser();
    _mouse_initialized = true;
    _mouse_irq_ready = true;
    _mouse_probing = false;

    irq_install_and_unmask(MOUSE_IRQ, mouse_handler);
    dbg_printf("MOUSE: bat=0x%x id=0x%x scroll=%d syn=%d rep=%d\r\n",
               bat, dev_id_boot, has_scroll, syn_abs_mode ? 1 : 0, rep_ok ? 1 : 0);
    dbg_serial(syn_abs_mode ? "MOUSE:OK+SYNAPTICS\r\n"
                            : (has_scroll ? "MOUSE:OK+SCROLL\r\n" : "MOUSE:OK\r\n"));
}

int mouse_get_x(void) 
{ 
    return input_mouse_x(); 
}

int mouse_get_y(void) 
{ 
    return input_mouse_y(); 
}

