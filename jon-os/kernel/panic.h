#ifndef PANIC_H
#define PANIC_H

#include <stdint.h>

void panic(const char *msg);
void isa_debug_exit(uint64_t code);

#define STRINGIFY_(x) #x
#define STRINGIFY(x)  STRINGIFY_(x)

#define assert(expr) \
    do { if (!(expr)) panic("assert failed: " #expr " at " __FILE__ ":" STRINGIFY(__LINE__)); } while (0)

#endif /* PANIC_H */
