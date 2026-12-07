// SPDX-License-Identifier: MIT
// memcpy / memset for the driver itself.
//
// Why: the WDK's ARM64 ntoskrnl.lib provides memcpy/memset as static code whose objects carry
// "function override" metadata sections (memcpy_$fo_bdd$, memcpy_$fo_rvas$, ...).  Microsoft's linker
// turns those into a load-time override table; lld-link does not know them and copies them into the
// image as flagless sections, and Windows then refuses to load the driver (StartService error 487,
// seen on the Air 2026-12-03).  Defining the two functions here keeps those objects out of the link.
//
// Built with -fno-builtin so the compiler cannot turn these loops back into memcpy/memset calls.
#include <stddef.h>
#include <stdint.h>

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    if ((((uintptr_t)d | (uintptr_t)s) & 7) == 0) {
        for (; n >= 8; n -= 8, d += 8, s += 8)
            *(uint64_t *)d = *(const uint64_t *)s;
    }
    while (n--)
        *d++ = *s++;
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = dst;
    if (((uintptr_t)d & 7) == 0) {
        uint64_t v = (unsigned char)c;
        v |= v << 8;
        v |= v << 16;
        v |= v << 32;
        for (; n >= 8; n -= 8, d += 8)
            *(uint64_t *)d = v;
    }
    while (n--)
        *d++ = (unsigned char)c;
    return dst;
}

// memmove (RtlMoveMemory) for the same reason: ntoskrnl.lib's object for it also defines memcpy.
void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    if (d == s || n == 0)
        return dst;
    if (d < s || d >= s + n)
        return memcpy(dst, src, n); // no overlap that a forward copy would clobber
    d += n, s += n;
    while (n--)
        *--d = *--s;
    return dst;
}
