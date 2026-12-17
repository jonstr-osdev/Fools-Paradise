#ifndef USB_MSC_BOT_H
#define USB_MSC_BOT_H

#include <stdint.h>
#include <stdbool.h>

#define MSC_CSW_SIGNATURE 0x53425355U

typedef struct __attribute__((packed)) {
    uint32_t signature;
    uint32_t tag;
    uint32_t residue;
    uint8_t status;
} msc_csw_t;

_Static_assert(sizeof(msc_csw_t) == 13, "BOT command status wrapper size");

/* A partial wrapper may have a matching signature and tag but a missing
 * status byte. Never interpret zero-filled padding as command success. */
static inline bool msc_valid_csw(const msc_csw_t *csw, uint32_t tag,
                                 bool complete, uint32_t missing)
{
    return complete && missing == 0 && csw->signature == MSC_CSW_SIGNATURE &&
           csw->tag == tag && csw->status <= 2;
}

static inline bool msc_data_complete(uint8_t opcode, bool input, uint32_t requested,
                                     uint32_t missing, uint32_t residue, const void *data)
{
    if (!missing && !residue) { return true; }
    /* A descriptor-format sense reply needs at least its eight-byte header. */
    return opcode == 0x03 && input && requested == 18 && data &&
           missing <= 10 && residue == missing &&
           (((const uint8_t *)data)[0] & 0x7F) == 0x72;
}

#endif
