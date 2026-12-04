#ifndef MTRR_H
#define MTRR_H

#include <stdint.h>

void mtrr_init(void);
void mtrr_set_wc(uint64_t phys_base, uint64_t size);

#endif /* MTRR_H */
