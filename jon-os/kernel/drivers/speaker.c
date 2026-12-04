/*************************************************************************************//*
/
/ JON-STR 03-09-2026
/  - PC speaker driver -- PIT channel 2 → speaker gate
/  - speaker_beep() uses pit_sleep_ms() for timed tones
/
*//*************************************************************************************/

#include "drivers/speaker.h"
#include "arch/io.h"
#include "arch/pit.h"

#define PIT_CHANNEL2        0x42
#define PIT_CMD             0x43
#define SPEAKER_PORT        0x61

/* PIT channel 2, lobyte/hibyte, mode 3 (square wave), binary */
#define PIT_CH2_MODE3       0xB6

/* speaker gate control bits: bit 0 = PIT ch2 gate, bit 1 = speaker enable */
#define SPEAKER_GATE_BITS   0x03

void speaker_on(uint32_t freq_hz)
{
    if (freq_hz == 0)
    {
        return;
    }

    uint16_t divisor = (uint16_t)(PIT_BASE_FREQ / freq_hz);

    /* channel 2, lobyte/hibyte, mode 3 (square wave) */
    outb(PIT_CMD, PIT_CH2_MODE3);
    outb(PIT_CHANNEL2, (uint8_t)(divisor & 0xFF));
    outb(PIT_CHANNEL2, (uint8_t)((divisor >> 8) & 0xFF));

    /* enable speaker gate + PIT channel 2 gate */
    uint8_t tmp = inb(SPEAKER_PORT);
    outb(SPEAKER_PORT, tmp | SPEAKER_GATE_BITS);
}

void speaker_off(void)
{
    uint8_t tmp = inb(SPEAKER_PORT);
    outb(SPEAKER_PORT, tmp & ~SPEAKER_GATE_BITS);
}

void speaker_beep(uint32_t freq_hz, uint32_t duration_ms)
{
    speaker_on(freq_hz);
    pit_sleep_ms(duration_ms);
    speaker_off();
}
