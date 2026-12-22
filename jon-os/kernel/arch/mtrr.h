#ifndef MTRR_H
#define MTRR_H

#include <stdint.h>
#include <stdbool.h>

void mtrr_init(void);
void mtrr_set_wc(uint64_t phys_base, uint64_t size);
bool mtrr_set_uc(uint64_t phys_base, uint64_t size);
void mtrr_sync_ap(void);

#endif /* MTRR_H */
