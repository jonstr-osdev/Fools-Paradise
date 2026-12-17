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

static int mouse_cycle = 0;
static unsigned char mouse_packet[4];
static int has_scroll = 0;               /* 1 = Intellimouse mode (4-byte packets) */
static unsigned long last_byte_ms = 0;   /* uptime of previous packet byte */

static uint8_t prev_buttons = 0;         /* previous button state for edge detection */
static volatile bool _mouse_irq_ready = false;
static volatile bool _mouse_probing = false;
static bool _mouse_initialized = false;


/* ---- controller wait & command helpers ---- */

static bool mouse_wait_timeout(int type, unsigned long timeout_ms)
{
    unsigned long start = pit_get_uptime_ms();

    if (type == 0)
    {
        while (!pit_deadline_reached(start, timeout_ms))
        {
            if (inb(PS2_CMD_PORT) & PS2_STATUS_OBF)
            {
                return true;
            }
        }
    }
    else
    {
        while (!pit_deadline_reached(start, timeout_ms))
        {
            if ((inb(PS2_CMD_PORT) & PS2_STATUS_IBF) == 0)
            {
                return true;
            }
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

/* Atomically read-modify-write the i8042 command byte with IRQs masked so
 * IRQ1 cannot steal the READ_CONFIG response or inject a scancode. */
static bool mouse_update_ctrl_config(uint8_t set_mask, uint8_t clear_mask)
{
    uint8_t kbd_q[16];
    int kbd_n = 0;
    bool ok = false;

    uint64_t flags = cpu_save_cli();

    for (int i = 0; i < 16; i++)
    {
        uint8_t st = inb(PS2_CMD_PORT);
        if (!(st & PS2_STATUS_OBF))
        {
            break;
        }
        uint8_t d = inb(PS2_DATA_PORT);
        if (!(st & PS2_STATUS_AUX_DATA) && kbd_n < 16)
        {
            kbd_q[kbd_n++] = d;
        }
    }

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
    for (int i = 0; i < 64; i++)
    {
        uint64_t flags = cpu_save_cli();
        uint8_t status = inb(PS2_CMD_PORT);
        if (!(status & PS2_STATUS_OBF))
        {
            cpu_restore_flags(flags);
            break;
        }
        uint8_t data = inb(PS2_DATA_PORT);
        cpu_restore_flags(flags);
        if (!(status & PS2_STATUS_AUX_DATA))
        {
            keyboard_rx_byte(data);
        }
    }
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
        int x_off = mouse_packet[1];
        int y_off = mouse_packet[2];
        if (mouse_packet[0] & MOUSE_BYTE0_X_OVF)
        {
            x_off = (mouse_packet[0] & MOUSE_BYTE0_X_SIGN) ? -255 : 255;
        }
        else if (mouse_packet[0] & MOUSE_BYTE0_X_SIGN)
        {
            x_off |= ~0xFF;   /* sign-extend X */
        }

        if (mouse_packet[0] & MOUSE_BYTE0_Y_OVF)
        {
            y_off = (mouse_packet[0] & MOUSE_BYTE0_Y_SIGN) ? -255 : 255;
        }
        else if (mouse_packet[0] & MOUSE_BYTE0_Y_SIGN)
        {
            y_off |= ~0xFF;   /* sign-extend Y */
        }

        if (x_off != 0 || y_off != 0)
        {
            input_mouse_delta(x_off, -y_off);
        }

        uint8_t buttons = mouse_packet[0] & MOUSE_BUTTON_MASK;
        for (uint8_t i = 0; i < MOUSE_BUTTON_COUNT; i++)
        {
            uint8_t mask = (1 << i);
            if ((buttons & mask) != (prev_buttons & mask))
            {
                input_mouse_button(i, (buttons & mask) != 0);
            }
        }
        prev_buttons = buttons;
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
    mouse_flush();
    mouse_cycle = 0;
    prev_buttons = 0;
    last_byte_ms = 0;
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

    mouse_flush();
    mouse_cycle = 0;
    prev_buttons = 0;
    last_byte_ms = 0;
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

    (void)mouse_cmd(MOUSE_CMD_SET_DEFAULTS);
    (void)mouse_cmd(MOUSE_CMD_SET_SCALING_1_1);
    (void)mouse_cmd_arg(MOUSE_CMD_SET_RESOLUTION, 0x03); /* 8 counts/mm */

    /* Intellimouse probe: set sample rate 200, 100, 80 (all must ACK),
       then read device ID -- 0x03 means 4-byte packets with scroll wheel */
    has_scroll = 0;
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

    /* enable data reporting */
    bool rep_ok = mouse_cmd(MOUSE_CMD_ENABLE_REPORTING);
    mouse_flush();
    mouse_cycle = 0;
    prev_buttons = 0;
    last_byte_ms = 0;
    _mouse_initialized = true;
    _mouse_irq_ready = true;
    _mouse_probing = false;

    irq_install_and_unmask(MOUSE_IRQ, mouse_handler);
    dbg_printf("MOUSE: bat=0x%x id=0x%x scroll=%d rep=%d\r\n",
               bat, dev_id_boot, has_scroll, rep_ok ? 1 : 0);
    dbg_serial(has_scroll ? "MOUSE:OK+SCROLL\r\n" : "MOUSE:OK\r\n");
}

int mouse_get_x(void) 
{ 
    return input_mouse_x(); 
}

int mouse_get_y(void) 
{ 
    return input_mouse_y(); 
}

