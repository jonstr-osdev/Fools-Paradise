#ifndef SPEAKER_H
#define SPEAKER_H

#include <stdint.h>

#define SPEAKER_DEFAULT_FREQ    880     /* A5 -- default beep frequency (Hz) */
#define SPEAKER_DEFAULT_MS      200     /* default beep duration (ms) */

void speaker_on(uint32_t freq_hz);
void speaker_off(void);
void speaker_beep(uint32_t freq_hz, uint32_t duration_ms);

#endif /* SPEAKER_H */
