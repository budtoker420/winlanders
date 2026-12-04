// SPDX-License-Identifier: GPL-2.0-or-later
// The few standard-library names that recompiled game code uses, implemented with clang builtins.
// Game DLLs are compiled with WL_FREESTANDING, on the player's PC, by the bundled clang-cl: no MSVC STL,
// UCRT or Windows SDK headers are involved, so the toolchain needs nothing that cannot be redistributed.
// Every function here compiles to the same instructions as its <cmath>/<bit>/<cstring> counterpart
// (MSVC targets build without errno for maths, and the DLL flags enable FMA, AVX2 and LZCNT).
#pragma once

using int8_t = __INT8_TYPE__;
using int16_t = __INT16_TYPE__;
using int32_t = __INT32_TYPE__;
using int64_t = __INT64_TYPE__;
using uint8_t = __UINT8_TYPE__;
using uint16_t = __UINT16_TYPE__;
using uint32_t = __UINT32_TYPE__;
using uint64_t = __UINT64_TYPE__;
using size_t = __SIZE_TYPE__;
using uintptr_t = __UINTPTR_TYPE__;

#define INT32_MIN (-2147483647 - 1)
#define INT32_MAX 2147483647

extern "C" {
void* memcpy(void* dst, const void* src, size_t n);
void* memset(void* dst, int v, size_t n);
}

namespace std {
using ::size_t;
using ::uint32_t;
template <class To, class From>
constexpr To bit_cast(const From& v) noexcept { return __builtin_bit_cast(To, v); }
inline double fma(double a, double b, double c) { return __builtin_fma(a, b, c); }
inline double fabs(double x) { return __builtin_fabs(x); }
inline double sqrt(double x) { return __builtin_sqrt(x); }
inline double trunc(double x) { return __builtin_trunc(x); }
inline double nearbyint(double x) { return __builtin_nearbyint(x); }
inline bool isnan(double x) { return __builtin_isnan(x); }
constexpr uint32_t rotl(uint32_t x, int s) noexcept { return __builtin_rotateleft32(x, (uint32_t)s); }
constexpr int countl_zero(uint32_t x) noexcept { return x ? __builtin_clz(x) : 32; }
inline void* memcpy(void* d, const void* s, size_t n) { return __builtin_memcpy(d, s, n); }
inline void* memset(void* d, int v, size_t n) { return __builtin_memset(d, v, n); }
}  // namespace std
