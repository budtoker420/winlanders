// SPDX-License-Identifier: GPL-2.0-or-later
// The only C runtime pieces a game DLL needs. Game DLLs link with /NODEFAULTLIB /NOENTRY: no CRT, no
// Windows SDK libraries, so the toolchain shipped with Winlanders (clang-cl + lld-link) is all it takes.
// The compiler may still emit calls to these for block copies and large stack frames.
typedef __SIZE_TYPE__ size_t;

extern "C" {

int _fltused = 0x9875;  // marks floating-point use (MSVC ABI)

// Plain byte loops, kept from being turned back into calls to themselves.
#pragma clang optimize off
void* memcpy(void* dst, const void* src, size_t n) {
    unsigned char* d = (unsigned char*)dst;
    const unsigned char* s = (const unsigned char*)src;
    while (n--) *d++ = *s++;
    return dst;
}
void* memmove(void* dst, const void* src, size_t n) {
    unsigned char* d = (unsigned char*)dst;
    const unsigned char* s = (const unsigned char*)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}
void* memset(void* dst, int v, size_t n) {
    unsigned char* d = (unsigned char*)dst;
    while (n--) *d++ = (unsigned char)v;
    return dst;
}
int memcmp(const void* a, const void* b, size_t n) {
    const unsigned char *x = (const unsigned char*)a, *y = (const unsigned char*)b;
    for (; n; n--, x++, y++)
        if (*x != *y) return *x < *y ? -1 : 1;
    return 0;
}
#pragma clang optimize on

// Stack probe for frames over one page (x64 ABI: RAX = frame size; preserves every register but R10/R11
// and flags). Touches each page from the current stack pointer down, so the guard page of the fiber
// stacks the game threads run on grows the stack one page at a time.
__attribute__((naked)) void __chkstk(void) {
    __asm__ volatile(
        "movq %rax, %r10\n"
        "leaq 8(%rsp), %r11\n"  // the caller's stack pointer (above our return address)
        "1:\n"
        "cmpq $0x1000, %r10\n"
        "jb 2f\n"
        "subq $0x1000, %r11\n"
        "testq %r11, (%r11)\n"
        "subq $0x1000, %r10\n"
        "jmp 1b\n"
        "2:\n"
        "subq %r10, %r11\n"
        "testq %r11, (%r11)\n"
        "ret\n");
}

}  // extern "C"
