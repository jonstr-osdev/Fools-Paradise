/*************************************************************************************//*
/
/ JON-STR 12-12-2026
/  - Shared PS/2 (i8042) output buffer drain and channel router
/  - Prevents IRQ1/IRQ12 and flush paths from stealing each other's bytes
/
*//*************************************************************************************/

#include "drivers/ps2.h"
#include "drivers/keyboard.h"
#include "drivers/mouse.h"
#include "arch/asm.h"
#include "arch/io.h"

#define PS2_DRAIN_LIMIT 32

void ps2_drain(bool discard_kbd)
{
    uint64_t flags = cpu_save_cli();

    for (int i = 0; i < PS2_DRAIN_LIMIT; i++)
    {
        uint8_t status = inb(PS2_CMD_PORT);
        if (!(status & PS2_STATUS_OBF))
        {
            break;
        }

        if (status & PS2_STATUS_AUX_DATA)
        {
            /* Leave aux ACKs untouched while mouse_init() synchronously probes. */
            if (!mouse_irq_ready())
            {
                break;
            }
            uint8_t byte = inb(PS2_DATA_PORT);
            mouse_rx_byte(byte);
        }
        else
        {
            uint8_t byte = inb(PS2_DATA_PORT);
            if (!discard_kbd)
            {
                keyboard_rx_byte(byte);
            }
        }
    }

    cpu_restore_flags(flags);
}
