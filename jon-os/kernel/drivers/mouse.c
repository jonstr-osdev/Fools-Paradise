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
#include "drivers/ps2.h"
#include "arch/idt.h"
#include "arch/io.h"
#include "arch/pit.h"
#include "dbg.h"

#define MOUSE_IRQ          12

#define MOUSE_WAIT_TIMEOUT_MS  50        /* PS/2 controller timeout (ms) */
#define MOUSE_BUTTON_MASK   0x07        /* bits [2:0] of byte 0 = L,R,M   */
#define MOUSE_BUTTON_COUNT  3

/* Intellimouse magic sequence sample rates */
#define INTELLIMOUSE_RATE_1 200
#define INTELLIMOUSE_RATE_2 100
#define INTELLIMOUSE_RATE_3 80

static int mouse_cycle = 0;
static unsigned char mouse_packet[4];
static int has_scroll = 0;               /* 1 = Intellimouse mode (4-byte packets) */

static uint8_t prev_buttons = 0;        /* previous button state for edge detection */


/* ---- controller wait ---- */

static void mouse_wait(int type)
{
    unsigned long start = pit_get_uptime_ms();

    if (type == 0) 
    {
        /* -- wait for output buffer full (bit 0) */
        while (!pit_deadline_reached(start, MOUSE_WAIT_TIMEOUT_MS)) 
        {
            if (inb(PS2_CMD_PORT) & 1)
            {
                return;
            }
        }
    } 
    else 
    {
        /* -- wait for input buffer empty (bit 1 clear) */
        while (!pit_deadline_reached(start, MOUSE_WAIT_TIMEOUT_MS)) 
        {
            if ((inb(PS2_CMD_PORT) & 2) == 0)
            {
                return;
            }
        }
    }
}

static void mouse_write(unsigned char val)
{
    mouse_wait(1);
    outb(PS2_CMD_PORT, PS2_CMD_WRITE_MOUSE);    /* -- tell controller: next byte → mouse */
    mouse_wait(1);
    outb(PS2_DATA_PORT, val);
}

static unsigned char mouse_read(void)
{
    mouse_wait(0);
    return inb(PS2_DATA_PORT);
}


/* ---- IRQ 12 handler ---- */

static void mouse_handler(registers_t *r)
{
    (void) r;

    switch (mouse_cycle) 
    {
    case 0:
        mouse_packet[0] = inb(PS2_DATA_PORT);
        /* bit 3 of byte 0 is always set in a valid PS/2 packet --
           if it's clear we're reading mid-packet, so re-sync */
        if (mouse_packet[0] & MOUSE_BYTE0_ALWAYS_SET)
        {
            mouse_cycle++;
        }

        break;
    case 1:
        mouse_packet[1] = inb(PS2_DATA_PORT);
        mouse_cycle++;
        break;
    case 2:
        mouse_packet[2] = inb(PS2_DATA_PORT);
        if (has_scroll)
        {
            mouse_cycle++;
            break;
        }
        mouse_cycle = 0;
        goto process_packet;
    case 3:
        mouse_packet[3] = inb(PS2_DATA_PORT);
        mouse_cycle = 0;

        /* byte 3 is signed scroll delta -- post event if non-zero */
        {
            int8_t zdelta = (int8_t)mouse_packet[3];
            if (zdelta != 0)
            {
                input_mouse_scroll((zdelta > 0) ? 1 : -1);
            }
        }

    process_packet:
        /* discard if overflow bits set (bits 6/7) */
        if (mouse_packet[0] & MOUSE_BYTE0_OVERFLOW)
        {
            break;
        }

        /* 9-bit two's complement: low 8 bits in bytes 1/2,
           sign (9th bit) in byte 0 bits 4 (X) and 5 (Y) */
        int x_off = mouse_packet[1];
        int y_off = mouse_packet[2];
        if (mouse_packet[0] & MOUSE_BYTE0_X_SIGN) 
        {
            x_off |= ~0xFF;   /* sign-extend X */
        }

        if (mouse_packet[0] & MOUSE_BYTE0_Y_SIGN) 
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


/* ---- public API ---- */

void mouse_init(unsigned int s_width, unsigned int s_height)
{
    unsigned char status;

    (void)s_width;
    (void)s_height;

    /* enable auxiliary device */
    mouse_wait(1);
    outb(PS2_CMD_PORT, PS2_CMD_ENABLE_AUX);

    /* enable interrupt in controller config byte */
    mouse_wait(1);
    outb(PS2_CMD_PORT, PS2_CMD_READ_CONFIG);    /* -- read config */
    mouse_wait(0);
    status = inb(PS2_DATA_PORT) | PS2_CFG_AUX_IRQ_ENABLE; /* -- set bit 1: aux interrupt enable */
    mouse_wait(1);
    outb(PS2_CMD_PORT, PS2_CMD_WRITE_CONFIG);   /* -- write config */
    mouse_wait(1);
    outb(PS2_DATA_PORT, status);

    /* set defaults */
    mouse_write(MOUSE_CMD_SET_DEFAULTS);        /* -- set defaults */
    mouse_read();                               /* -- ACK */

    /* Intellimouse magic sequence: set sample rate 200, 100, 80
       then read device ID -- if it returns 0x03, scroll wheel is active */
    mouse_write(MOUSE_CMD_SET_SAMPLE_RATE); 
    mouse_read(); 
    mouse_write(INTELLIMOUSE_RATE_1); 
    mouse_read();
    mouse_write(MOUSE_CMD_SET_SAMPLE_RATE); 
    mouse_read(); 
    mouse_write(INTELLIMOUSE_RATE_2); 
    mouse_read();
    mouse_write(MOUSE_CMD_SET_SAMPLE_RATE); 
    mouse_read(); 
    mouse_write(INTELLIMOUSE_RATE_3);  
    mouse_read();

    mouse_write(MOUSE_CMD_GET_DEVICE_ID);       /* -- get device ID */
    mouse_read();                               /* -- ACK */
    if (mouse_read() == MOUSE_ID_INTELLIMOUSE)
    {
        has_scroll = 1;
    }

    /* enable data reporting */
    mouse_write(MOUSE_CMD_ENABLE_REPORTING);    /* -- enable data reporting */
    mouse_read();                               /* -- ACK */

    irq_install_and_unmask(MOUSE_IRQ, mouse_handler);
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

