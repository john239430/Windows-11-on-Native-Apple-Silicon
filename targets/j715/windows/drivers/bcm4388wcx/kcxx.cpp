// SPDX-License-Identifier: ISC
// Runtime pieces Microsoft's WiFiCx TLV parser/generator library (WificxTLVGenParse.lib) expects from a driver.
// Everything is defined here so no CRT archive member is pulled in: the kit's checkcfg/dispatchcfg objects
// carry "function override" sections that lld-link emits as flagless sections, which Windows refuses to load.
#include <ntddk.h>

void *__cdecl operator new(unsigned __int64 size, unsigned __int64 /* allocation context */)
{
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, size ? size : 1, 'xT88');
}

void __cdecl operator delete(void *p)
{
    if (p)
        ExFreePool(p);
}

// Control Flow Guard is not enforced for this driver: a check passes, a dispatch jumps to the target (ARM64: x15).
__asm__(".text\n"
        ".p2align 2\n"
        ".globl _guard_check_icall\n"
        ".globl \"_guard_check_icall_$fo$\"\n"
        ".globl _guard_check_icall_nop\n"
        "_guard_check_icall:\n"
        "\"_guard_check_icall_$fo$\":\n"
        "_guard_check_icall_nop:\n"
        "    ret\n"
        ".p2align 2\n"
        ".globl _guard_dispatch_icall\n"
        ".globl \"_guard_dispatch_icall_$fo$\"\n"
        ".globl _guard_dispatch_icall_nop\n"
        "_guard_dispatch_icall:\n"
        "\"_guard_dispatch_icall_$fo$\":\n"
        "_guard_dispatch_icall_nop:\n"
        "    br x15\n");

extern "C" {
void _guard_check_icall_nop(void);
void _guard_dispatch_icall_nop(void);
void *const __guard_check_icall_fptr = (void *)_guard_check_icall_nop;
void *const __guard_dispatch_icall_fptr = (void *)_guard_dispatch_icall_nop;
// /GS on ARM64: the library's prologue/epilogue cookie helpers (no cookie checking here)
void __security_push_cookie(void) {}
void __security_pop_cookie(void) {}
}
