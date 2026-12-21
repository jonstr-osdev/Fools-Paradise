#ifndef STRING_H
#define STRING_H

#include <stdint.h>
#include <stddef.h>

void   *memcpy(void *dest, const void *src, size_t count);
void   *memmove(void *dest, const void *src, size_t n);
void   *memset(void *dest, int val, size_t count);
int     memcmp(const void *s1, const void *s2, size_t n);
size_t  strlen(const char *str);
int     strcmp(const char *s1, const char *s2);
int     strncmp(const char *s1, const char *s2, size_t n);
char   *strcpy(char *dest, const char *src);
char   *strncpy(char *dest, const char *src, size_t n);
char   *kstrdup(const char *s);
int     isspace(int c);
char   *uint64_to_dec(uint64_t val, char *buf, size_t buf_len);

void    reverse(char *s);
char   *itoa(int64_t n, char *buf, int base);
char   *utoa(uint64_t n, char *buf, int base);

#endif /* STRING_H */
