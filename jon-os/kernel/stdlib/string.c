/*************************************************************************************//*
/
/ JON-STR 03-08-2026
/  - String / memory utilities
/  - Ported from bootable-barebones string.c
/
*//*************************************************************************************/

#include "string.h"

void *memcpy(void *dest, const void *src, size_t count)
{
    void *ret = dest;
    size_t qwords = count >> 3;
    size_t bytes  = count & 7;

    /* REP mutates RSI/RDI/RCX before the tail count is read.  Keep the
       pointer/count outputs separate from the later [tail] input. */
    __asm__ volatile(
        "rep movsq\n"
        "mov rcx, %[tail]\n"
        "rep movsb"
        : "+&D"(dest), "+&S"(src), "+&c"(qwords)
        : [tail] "r"(bytes)
        : "memory"
    );

    return ret;
}

void *memmove(void *dest, const void *src, size_t n)
{
    uint8_t *d = dest;
    const uint8_t *s = src;

    if (d == s || n == 0)
    {
        return dest;
    }

    if (d > s && d < s + n)
    {
        /* overlapping: copy backward with std + rep movsb */
        d += n - 1;
        s += n - 1;
        __asm__ volatile(
            "std\n"
            "rep movsb\n"
            "cld"
            : "+D"(d), "+S"(s), "+c"(n)
            :
            : "memory"
        );
    }
    else
    {
        /* forward copy -- same as memcpy */
        size_t qwords = n >> 3;
        size_t bytes  = n & 7;
        __asm__ volatile(
            "rep movsq\n"
            "mov rcx, %[tail]\n"
            "rep movsb"
            : "+D"(d), "+S"(s), "+c"(qwords)
            : [tail] "r"(bytes)
            : "memory"
        );
    }

    return dest;
}

void *memset(void *dest, int val, size_t count)
{
    void *ret = dest;
    uint64_t fill = (uint8_t)val;
    fill |= fill << 8;
    fill |= fill << 16;
    fill |= fill << 32;

    size_t qwords = count >> 3;
    size_t bytes  = count & 7;

    __asm__ volatile(
        "rep stosq\n"
        "mov rcx, %[tail]\n"
        "rep stosb"
        : "+D"(dest), "+c"(qwords)
        : "a"(fill), [tail] "r"(bytes)
        : "memory"
    );

    return ret;
}

int memcmp(const void *s1, const void *s2, size_t n)
{
    const uint8_t *a = s1;
    const uint8_t *b = s2;

    while (n--)
    {
        if (*a != *b)
        {
            return *a - *b;
        }
        a++;
        b++;
    }

    return 0;
}

size_t strlen(const char *str)
{
    const char *s = str;
    while (*s)
    {
        ++s;
    }
    return s - str;
}

int strcmp(const char *s1, const char *s2)
{
    while (*s1 && (*s1 == *s2)) 
    {
        s1++;
        s2++;
    }
    return *(const uint8_t *)s1 - *(const uint8_t *)s2;
}

int strncmp(const char *s1, const char *s2, size_t n)
{
    while (n && *s1 && (*s1 == *s2))
    {
        s1++;
        s2++;
        n--;
    }

    if (n == 0)
    {
        return 0;
    }

    return *(const uint8_t *)s1 - *(const uint8_t *)s2;
}

char *strcpy(char *dest, const char *src)
{
    if (!dest || !src)
    { 
        return dest;
    }
    
    size_t len = strlen(src) + 1;
    memcpy(dest, src, len);
    return dest;
}

char *strncpy(char *dest, const char *src, size_t n)
{
    size_t i;

    for (i = 0; i < n && src[i]; i++)
    {
        dest[i] = src[i];
    }

    for (; i < n; i++)
    {
        dest[i] = '\0';
    }

    return dest;
}

int isspace(int c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

char *uint64_to_dec(uint64_t val, char *buf, size_t buf_len)
{
    if (buf_len == 0) return buf;

    /* build digits in reverse */
    char tmp[21];       /* max uint64 is 20 digits */
    int  n = 0;

    if (val == 0)
    {
        tmp[n++] = '0';
    }
    else
    {
        while (val > 0)
        {
            tmp[n++] = '0' + (char)(val % 10);
            val /= 10;
        }
    }

    /* copy reversed into buf */
    size_t i;
    for (i = 0; i < (size_t)n && i < buf_len - 1; i++)
    {
        buf[i] = tmp[n - 1 - i];
    }
    buf[i] = '\0';

    return buf;
}


void reverse(char *s)
{
    size_t len = strlen(s);
    if (len < 2) return;

    for (size_t i = 0, j = len - 1; i < j; i++, j--)
    {
        char tmp = s[i];
        s[i] = s[j];
        s[j] = tmp;
    }
}

char *itoa(int64_t n, char *buf, int base)
{
    size_t i = 0;
    uint64_t un;

    if (n < 0 && base == 10)
    {
        buf[i++] = '-';
        un = (uint64_t)(-(n + 1)) + 1;   /* handles INT64_MIN */
    }
    else
    {
        un = (uint64_t)n;
    }

    char *digits = buf + i;
    size_t d = 0;

    do {
        int digit = (int)(un % (uint64_t)base);
        digits[d++] = (digit > 9) ? (digit - 10 + 'a') : (digit + '0');
        un /= (uint64_t)base;
    } while (un > 0);

    digits[d] = '\0';
    reverse(digits);

    return buf;
}

char *utoa(uint64_t n, char *buf, int base)
{
    size_t i = 0;

    do {
        int digit = (int)(n % (uint64_t)base);
        buf[i++] = (digit > 9) ? (digit - 10 + 'a') : (digit + '0');
        n /= (uint64_t)base;
    } while (n > 0);

    buf[i] = '\0';
    reverse(buf);

    return buf;
}
