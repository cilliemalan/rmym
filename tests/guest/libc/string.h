/* The declarations the `v` environment of riscv-tests needs from a C library.
 * It defines the functions itself (env/v/string.c); the cross compiler used
 * for guests comes with no C library headers. */
#ifndef MYM_GUEST_STRING_H
#define MYM_GUEST_STRING_H

#include <stddef.h>

void* memcpy(void* dest, const void* src, size_t len);
void* memset(void* dest, int byte, size_t len);
size_t strlen(const char* s);
int strcmp(const char* s1, const char* s2);
int memcmp(const void* s1, const void* s2, size_t n);
char* strcpy(char* dest, const char* src);
long atol(const char* str);

#endif
