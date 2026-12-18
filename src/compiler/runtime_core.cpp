#include <iostream>
#include <compiler/runtime_core.hpp>

#include <parser/parser.hpp>
#include <sema/sema.hpp>
#include <utilities/errors.hpp>

#include <memory>
#include <string>
#include <unordered_map>


namespace {

const char* kCoreSource = R"Insty(
module core

fun [name(__ins_memcpy)] memcpy(u8* dest, u8* src, u64 size) -> void {
    unsafe {
        u64 i = 0
        while i < size {
            dest[i] = src[i]
            i = i + 1
        }
    }
}

fun [name(__ins_memset)] memset(u8* ptr, u8 value, u64 size) -> void {
    unsafe {
        u64 i = 0
        while i < size {
            ptr[i] = value
            i = i + 1
        }
    }
}

// --- string interpolation formatters -------------------------------------
// Cursor convention: append into `buf` starting at `off`, never writing at or
// past `cap`, returning the new offset (may equal cap once full).

// Copy up to (cap-off) of the first `n` bytes of `src` into buf at off.
fun [name(__ins_fmt_raw)] fmtRaw(u8* buf, i64 cap, i64 off, u8* src, i64 n) -> i64 {
    unsafe {
        i64 i = 0
        i64 o = off
        while i < n {
            if o >= cap {
                return o
            }
            buf[o] = src[i]
            i = i + 1
            o = o + 1
        }
        return o
    }
}

// Append the decimal representation of `n` (signed when isSigned is true).
fun [name(__ins_fmt_int)] fmtInt(u8* buf, i64 cap, i64 off, i64 n, bool isSigned) -> i64 {
    unsafe {
        u8[32] scratch
        u8* digits = cast<u8*>(&scratch)
        i64 v = n
        bool neg = false
        if isSigned {
            if v < 0 {
                neg = true
                v = 0 -% v
            }
        }
        // Generate digits (reversed). At least one digit (handles 0).
        i64 di = 0
        bool more = true
        while more {
            i64 q = cast<i64>(cast<u64>(v) / 10)
            i64 r = cast<i64>(cast<u64>(v) - cast<u64>(q) * 10)
            digits[di] = cast<u8>(48 + r)
            di = di + 1
            v = q
            if v == 0 {
                more = false
            }
        }
        i64 o = off
        if neg {
            if o < cap {
                buf[o] = 45
                o = o + 1
            }
        }
        // Emit digits in forward order (reverse of scratch).
        i64 k = di
        while k > 0 {
            if o >= cap {
                return o
            }
            k = k - 1
            buf[o] = digits[k]
            o = o + 1
        }
        return o
    }
}

// Append one byte, honouring `cap`.
fun [name(__ins_fmt_put)] fmtPut(u8* buf, i64 cap, i64 off, i64 c) -> i64 {
    unsafe {
        if off >= cap {
            return off
        }
        buf[off] = cast<u8>(c)
        return off + 1
    }
}

// Append the decimal representation of the 128-bit integer hi:lo (signed when
// isSigned). Long division by 10 over four 32-bit limbs, so it needs no 128-bit
// arithmetic of its own.
fun [name(__ins_fmt_i128)] fmtI128(u8* buf, i64 cap, i64 off, u64 lo, u64 hi, bool isSigned) -> i64 {
    unsafe {
        i64 o = off
        u64 l = lo
        u64 h = hi
        if isSigned && (h >> 63) != 0 {
            o = fmtPut(buf, cap, o, 45)
            l = l ^ 18446744073709551615
            h = h ^ 18446744073709551615
            l = l + 1
            if l == 0 {
                h = h + 1
            }
        }
        u64 a3 = h >> 32
        u64 a2 = h & 4294967295
        u64 a1 = l >> 32
        u64 a0 = l & 4294967295
        u8[40] scratch
        u8* d = cast<u8*>(&scratch)
        i64 n = 0
        bool more = true
        while more {
            u64 cur = a3
            a3 = cur / 10
            u64 r = cur % 10
            cur = (r << 32) | a2
            a2 = cur / 10
            r = cur % 10
            cur = (r << 32) | a1
            a1 = cur / 10
            r = cur % 10
            cur = (r << 32) | a0
            a0 = cur / 10
            r = cur % 10
            d[n] = cast<u8>(r + 48)
            n = n + 1
            if (a3 | a2 | a1 | a0) == 0 {
                more = false
            }
        }
        while n > 0 {
            n = n - 1
            o = fmtPut(buf, cap, o, cast<i64>(d[n]))
        }
        return o
    }
}

// Append the exact decimal digits of a finite integral f64 >= 2^63 (too big
// for an i64). Such a value is m * 2^e with m < 2^53: the digits are built in
// base-1e9 limbs by doubling m e times. 40 limbs hold the 309 digits of the
// largest double.
fun [name(__ins_fmt_bigfloat)] fmtBigfloat(u8* buf, i64 cap, i64 off, f64 v) -> i64 {
    unsafe {
        f64 m = v
        i64 e = 0
        while m >= 9007199254740992.0 {
            m = m / 2.0
            e = e + 1
        }
        u64 mant = cast<u64>(m)
        u64[40] limbs
        u64* l = cast<u64*>(&limbs)
        l[0] = mant % 1000000000
        l[1] = mant / 1000000000
        i64 n = 2
        while e > 0 {
            u64 carry = 0
            i64 i = 0
            while i < n {
                u64 x = l[i] * 2 + carry
                l[i] = x % 1000000000
                carry = x / 1000000000
                i = i + 1
            }
            if carry != 0 {
                l[n] = carry
                n = n + 1
            }
            e = e - 1
        }
        while n > 1 && l[n - 1] == 0 {
            n = n - 1
        }
        i64 o = fmtInt(buf, cap, off, cast<i64>(l[n - 1]), false)
        i64 k = n - 1
        while k > 0 {
            k = k - 1
            u64 limb = l[k]
            u64 d = 100000000
            while d > 0 {
                o = fmtPut(buf, cap, o, cast<i64>(limb / d) + 48)
                limb = limb % d
                d = d / 10
            }
        }
        return o
    }
}

// Append `v` with a fixed 6 fractional decimal places (`nan`, `inf`, `-inf`
// for the non-finite values).
fun [name(__ins_fmt_float)] fmtFloat(u8* buf, i64 cap, i64 off, f64 v) -> i64 {
    unsafe {
        f64 a = v
        i64 o = off
        if a != a {
            o = fmtPut(buf, cap, o, 110)
            o = fmtPut(buf, cap, o, 97)
            return fmtPut(buf, cap, o, 110)
        }
        if a < 0.0 {
            a = 0.0 - a
            o = fmtPut(buf, cap, o, 45)
        }
        if a > 1.7976931348623157e+308 {
            o = fmtPut(buf, cap, o, 105)
            o = fmtPut(buf, cap, o, 110)
            return fmtPut(buf, cap, o, 102)
        }
        if a >= 9223372036854775808.0 {
            // Integral already: no fraction to round.
            o = fmtBigfloat(buf, cap, o, a)
            o = fmtPut(buf, cap, o, 46)
            i64 z = 0
            while z < 6 {
                o = fmtPut(buf, cap, o, 48)
                z = z + 1
            }
            return o
        }
        i64 ipart = cast<i64>(a)
        f64 frac = a - cast<f64>(ipart)
        f64 t = frac * 1000000.0
        i64 scaled = cast<i64>(t)
        if t - cast<f64>(scaled) >= 0.5 {
            scaled = scaled + 1
        }
        // Rounding the fraction up can carry into the integer part
        // (1.9999999 -> 2.000000); otherwise the first digit would be ':'.
        if scaled >= 1000000 {
            scaled = scaled - 1000000
            ipart = ipart + 1
        }
        o = fmtInt(buf, cap, o, ipart, false)
        o = fmtPut(buf, cap, o, 46)
        // Emit exactly 6 fractional digits with leading zeros.
        i64 divisor = 100000
        while divisor > 0 {
            if o >= cap {
                return o
            }
            i64 dgt = cast<i64>(cast<u64>(scaled) / cast<u64>(divisor))
            i64 rem = cast<i64>(cast<u64>(scaled) - cast<u64>(dgt) * cast<u64>(divisor))
            buf[o] = cast<u8>(48 + dgt)
            o = o + 1
            scaled = rem
            divisor = cast<i64>(cast<u64>(divisor) / 10)
        }
        return o
    }
}

// Finalize: on overflow stamp a ".." marker, then NUL-terminate within bounds.
fun [name(__ins_fmt_finish)] fmtFinish(u8* buf, i64 cap, i64 off) -> void {
    unsafe {
        if off >= cap {
            buf[cap - 1] = 46
            buf[cap - 2] = 46
            buf[cap] = 0
            return
        }
        buf[off] = 0
    }
}

// --- half-precision (f16) conversion --------------------------------------
// Software IEEE-754 binary16 <-> binary32 conversion, operating on raw bit
// patterns. x86-64 has these in hardware (F16C: vcvtph2ps / vcvtps2ph), so the
// native backends never call these; WebAssembly has no f16 at all, and its
// backend lowers CvtF16ToF32 / CvtF32ToF16 to them.
//
// f32 -> f16 rounds to nearest, ties to even -- the same mode vcvtps2ph uses
// with its immediate set to 0 -- so both backends agree bit for bit. Subnormals,
// infinities and NaNs are all handled; overflow becomes infinity and underflow
// becomes a signed zero.

// The half is in the low 16 bits of `h`; the result is an f32 bit pattern.
fun [name(__ins_f16_to_f32)] f16ToF32(u32 h) -> u32 {
    u32 sign = (h & 0x8000) << 16
    u32 exp = (h >> 10) & 0x1F
    u32 mant = h & 0x3FF

    if exp == 0 {
        if mant == 0 {
            return sign
        }
        // Subnormal: shift left until the implicit bit surfaces, then remove it.
        u32 e = 0
        u32 m = mant
        while (m & 0x400) == 0 {
            m = m << 1
            e = e + 1
        }
        m = m & 0x3FF
        return sign | ((127 - 14 - e) << 23) | (m << 13)
    }
    if exp == 31 {
        // Infinity (mant == 0) or NaN, preserving the payload.
        return sign | 0x7F800000 | (mant << 13)
    }
    // exp - 15 + 127
    return sign | ((exp + 112) << 23) | (mant << 13)
}

// `f` is an f32 bit pattern; the result is a half in the low 16 bits.
fun [name(__ins_f32_to_f16)] f32ToF16(u32 f) -> u32 {
    u32 sign = (f >> 16) & 0x8000
    u32 exp = (f >> 23) & 0xFF
    u32 mant = f & 0x7FFFFF

    if exp == 255 {
        if mant != 0 {
            return sign | 0x7E00
        }
        return sign | 0x7C00
    }

    // Re-bias for half: exp - 127 + 15.
    i32 e = cast<i32>(exp) - 112

    if e >= 31 {
        return sign | 0x7C00
    }

    if e <= 0 {
        if e < 0 - 10 {
            return sign
        }
        // Subnormal result: restore the implicit 1 and shift it down into place.
        u32 m = mant | 0x800000
        u32 shift = cast<u32>(14 - e)
        u32 h = m >> shift
        u32 roundBit = (m >> (shift - 1)) & 1
        u32 lowMask = (cast<u32>(1) << (shift - 1)) - 1
        u32 sticky = 0
        if (m & lowMask) != 0 {
            sticky = 1
        }
        if roundBit == 1 {
            if sticky == 1 || (h & 1) == 1 {
                h = h + 1
            }
        }
        return sign | h
    }

    // Normal result. A mantissa carry propagates into the exponent, and an
    // exponent carry to 31 yields infinity, which is the correct saturation.
    u32 h = (cast<u32>(e) << 10) | (mant >> 13)
    u32 roundBit = (mant >> 12) & 1
    u32 sticky = 0
    if (mant & 0xFFF) != 0 {
        sticky = 1
    }
    if roundBit == 1 {
        if sticky == 1 || (h & 1) == 1 {
            h = h + 1
        }
    }
    return sign | h
}

// --- 128-bit integer division/modulo helpers ------------------------------
// Each public helper takes pointers to three 16-byte little-endian operands:
//   result (out), a (dividend), b (divisor); low word at [+0], high at [+8].
// The custom backend lowers i128 `/` and `%` to calls to these symbols using a
// fixed by-pointer convention (result,a,b in the first three int arg regs),
// which is identical on System V and Win64. The bodies use only u64-half
// arithmetic (binary long division) so they never recurse into i128 div/mod.

// Unsigned worker: quot = a / b, rem = a % b. Any of quot_*/rem_* may be null.
fun [name(__ins_u128_divmod)] u128Divmod(u8* a, u8* b, u8* quot, u8* rem) -> void {
    unsafe {
        u64* ap = cast<u64*>(a)
        u64* bp = cast<u64*>(b)
        u64 aLo = ap[0]
        u64 aHi = ap[1]
        u64 bLo = bp[0]
        u64 bHi = bp[1]

        // Running remainder (rHi:rLo) and quotient (qHi:qLo).
        u64 rLo = 0
        u64 rHi = 0
        u64 qLo = 0
        u64 qHi = 0

        // Process bits from most-significant (127) down to 0.
        i64 i = 127
        while i >= 0 {
            // remainder <<= 1
            u64 carryR = rLo >> 63
            rHi = (rHi << 1) | carryR
            rLo = rLo << 1
            // bring in bit i of the dividend as the new low bit of remainder
            u64 bit = 0
            if i >= 64 {
                bit = (aHi >> cast<u64>(i - 64)) & 1
            } else {
                bit = (aLo >> cast<u64>(i)) & 1
            }
            rLo = rLo | bit

            // if remainder >= divisor: remainder -= divisor; set quotient bit i
            bool ge = false
            if rHi > bHi {
                ge = true
            } else {
                if rHi == bHi {
                    if rLo >= bLo {
                        ge = true
                    }
                }
            }
            if ge {
                // remainder -= divisor (128-bit subtract with borrow)
                u64 newLo = rLo - bLo
                u64 borrow = 0
                if rLo < bLo {
                    borrow = 1
                }
                rHi = rHi - bHi - borrow
                rLo = newLo
                // set bit i of the quotient
                if i >= 64 {
                    qHi = qHi | (cast<u64>(1) << cast<u64>(i - 64))
                } else {
                    qLo = qLo | (cast<u64>(1) << cast<u64>(i))
                }
            }
            i = i - 1
        }

        if cast<u64>(quot) != 0 {
            u64* qp = cast<u64*>(quot)
            qp[0] = qLo
            qp[1] = qHi
        }
        if cast<u64>(rem) != 0 {
            u64* rp = cast<u64*>(rem)
            rp[0] = rLo
            rp[1] = rHi
        }
    }
}

// Negate a 16-byte value in place: x = -x (two's complement).
fun [name(__ins_i128_neg)] i128Neg(u8* x) -> void {
    unsafe {
        u64* p = cast<u64*>(x)
        u64 lo = p[0]
        u64 hi = p[1]
        u64 nlo = (cast<u64>(0) - lo)
        u64 nhi = (cast<u64>(0) - hi)
        if lo != 0 {
            nhi = nhi - 1
        }
        p[0] = nlo
        p[1] = nhi
    }
}

// Copy 16 bytes a -> dst.
fun [name(__ins_i128_copy)] i128Copy(u8* dst, u8* a) -> void {
    unsafe {
        u64* d = cast<u64*>(dst)
        u64* s = cast<u64*>(a)
        d[0] = s[0]
        d[1] = s[1]
    }
}

// Sign bit of a 16-byte value (true if negative).
fun [name(__ins_i128_neg_p)] i128NegP(u8* a) -> bool {
    unsafe {
        u64* p = cast<u64*>(a)
        return (p[1] >> 63) != 0
    }
}

// result = a / b  (unsigned).
fun [name(__ins_udivti3)] udivti3(u8* result, u8* a, u8* b) -> void {
    unsafe {
        u128Divmod(a, b, result, cast<u8*>(0))
    }
}

// result = a % b  (unsigned).
fun [name(__ins_umodti3)] umodti3(u8* result, u8* a, u8* b) -> void {
    unsafe {
        u128Divmod(a, b, cast<u8*>(0), result)
    }
}

// result = a / b  (signed): divide magnitudes, apply sign = sign(a) ^ sign(b).
fun [name(__ins_divti3)] divti3(u8* result, u8* a, u8* b) -> void {
    unsafe {
        u8[16] uaS
        u8[16] ubS
        u8* ua = cast<u8*>(&uaS)
        u8* ub = cast<u8*>(&ubS)
        i128Copy(ua, a)
        i128Copy(ub, b)
        bool na = i128NegP(ua)
        bool nb = i128NegP(ub)
        if na {
            i128Neg(ua)
        }
        if nb {
            i128Neg(ub)
        }
        u128Divmod(ua, ub, result, cast<u8*>(0))
        if na != nb {
            i128Neg(result)
        }
    }
}

// result = a % b  (signed): remainder takes the sign of the dividend.
fun [name(__ins_modti3)] modti3(u8* result, u8* a, u8* b) -> void {
    unsafe {
        u8[16] uaS
        u8[16] ubS
        u8* ua = cast<u8*>(&uaS)
        u8* ub = cast<u8*>(&ubS)
        i128Copy(ua, a)
        i128Copy(ub, b)
        bool na = i128NegP(ua)
        bool nb = i128NegP(ub)
        if na {
            i128Neg(ua)
        }
        if nb {
            i128Neg(ub)
        }
        u128Divmod(ua, ub, cast<u8*>(0), result)
        if na {
            i128Neg(result)
        }
    }
}

// --- allocator ------------------------------------------------------------
// The custom backend lowers these builtin calls to the platform allocator:
//   Win64       HeapAlloc / HeapFree
//   SysV/Linux  mmap / munmap
//
// `realloc` takes the old allocation size so mmap-backed targets can release
// the previous mapping. The legacy @realloc(ptr, newSize[, align]) builtin
// remains accepted by sema, but cannot free on every target.

fun [name(__ins_alloc)] alloc(u64 size, u64 align) -> u8* {
    unsafe {
        return @malloc(size, align)
    }
}

// Linux brk bump allocator. brk syscall is number 12. asm<i64> performs the
// syscall and yields rax; the standard x86_64 convention is rax=num, rdi=arg0.
fun [name(core_alloc_brk)] allocBrk(u64 size, u64 align) -> u8* {
    unsafe {
        u64 effSize = size
        if effSize == 0 {
            effSize = 1
        }
        u64 effAlign = align
        if effAlign < 16 {
            effAlign = 16
        }
        // Round effSize up to a multiple of effAlign without bitwise-not.
        u64 aligned = ((effSize + effAlign - 1) / effAlign) * effAlign

        // Query the current program break: brk(0).
        i64 oldBreak = asm<i64>("syscall", "={rax},{rax},{rdi},~{rcx},~{r11},~{memory}", 12, 0)
        u64 ub = cast<u64>(oldBreak)
        u64 newBreak = ub + aligned
        if newBreak < ub {
            return cast<u8*>(0)
        }
        i64 ret = asm<i64>("syscall", "={rax},{rax},{rdi},~{rcx},~{r11},~{memory}", 12, cast<i64>(newBreak))
        if cast<u64>(ret) == newBreak {
            return cast<u8*>(ub)
        }
        return cast<u8*>(0)
    }
}

// InstantOS mmap allocator. Raw syscall with the InstantOS register convention
// (rax=num, rbx=addr, r10=len, rdx=prot); syscall number 12.
fun [name(core_alloc_mmap)] allocMmap(u64 size, u64 align) -> u8* {
    unsafe {
        u64 effSize = size
        if effSize == 0 {
            effSize = 1
        }
        i64 r = asm<i64>("syscall", "={rax},{rax},{rbx},{r10},{rdx},~{rcx},~{r11},~{memory}", 12, 0, cast<i64>(effSize), 0)
        if cast<u64>(r) == cast<u64>(0 - 1) {
            return cast<u8*>(0)
        }
        return cast<u8*>(r)
    }
}

fun [name(__ins_free)] free(u8* ptr, u64 size, u64 align) -> void {
    unsafe {
        @free(ptr, size, align)
    }
    return
}

// Reallocate: allocate a new block, copy min(oldSize, newSize), free the old.
fun [name(__ins_realloc)] realloc(u8* ptr, u64 oldSize, u64 newSize, u64 align) -> u8* {
    unsafe {
        return @realloc(ptr, oldSize, newSize, align)
    }
}

// --- heap (System V) ------------------------------------------------------
// The allocator behind new/delete, @malloc/@free and the std containers on
// System V targets (Windows uses HeapAlloc, wasm its own bump allocator).
//
// Every block starts with a 16-byte header: [class or mapping size, tag]. The
// user pointer follows it, so it stays 16-byte aligned. Blocks of up to 64 KiB
// (header included) come in 12 power-of-two classes (32 B .. 64 KiB) carved
// from 1 MiB arenas and recycled through one free list per class; larger
// blocks are mapped on their own and unmapped when freed. Inside these two
// functions @malloc/@free lower to the raw mmap/munmap calls.
//
// State lives at __ins_heap_state, 128 bytes of .bss the backend defines when
// these functions are linked in: slots 0..11 are the free-list heads, 12 the
// arena cursor, 13 the arena end, 14 a spin lock.
extern fun __ins_heap_state() -> void

fun [name(__ins_heap_alloc)] heapAlloc(u64 size) -> u8* {
    unsafe {
        u64* st = cast<u64*>(&__ins_heap_state)
        // Slot 14: a spin lock, as std::thread's threads share the heap.
        u64* lock = st + 14
        while !atomicCompareExchange<u64>(lock, 0, 1, "acquire") {
            while atomicLoad<u64>(lock, "relaxed") != 0 {
                asm(pause)
            }
        }
        u64 need = size + 16
        if need < size {
            atomicStore<u64>(lock, 0, "release")
            return cast<u8*>(0)
        }
        if need > 65536 {
            u64 total = (need + 4095) / 4096 * 4096
            u64 big = cast<u64>(@malloc(total))
            if cast<i64>(big) <= 0 {
                atomicStore<u64>(lock, 0, "release")
                return cast<u8*>(0)
            }
            u64* bh = cast<u64*>(big)
            ~bh = total
            u64* btag = bh + 1
            ~btag = 1279349319
            atomicStore<u64>(lock, 0, "release")
            return cast<u8*>(big + 16)
        }
        u64 k = 0
        u64 bsize = 32
        while bsize < need {
            bsize = bsize * 2
            k = k + 1
        }
        u64* head = st + k
        u64 blk = ~head
        if blk != 0 {
            u64* next = cast<u64*>(blk)
            ~head = ~next
        } else {
            u64* cur = st + 12
            u64* end = st + 13
            if ~cur + bsize > ~end {
                u64 chunk = cast<u64>(@malloc(1048576))
                if cast<i64>(chunk) <= 0 {
                    atomicStore<u64>(lock, 0, "release")
                    return cast<u8*>(0)
                }
                ~cur = chunk
                ~end = chunk + 1048576
            }
            blk = ~cur
            ~cur = blk + bsize
        }
        u64* h = cast<u64*>(blk)
        ~h = k
        u64* tag = h + 1
        ~tag = 1396788300
        atomicStore<u64>(lock, 0, "release")
        return cast<u8*>(blk + 16)
    }
}

fun [name(__ins_heap_free)] heapFree(u8* ptr) -> void {
    unsafe {
        u64 p = cast<u64>(ptr)
        if p == 0 {
            return
        }
        u64* h = cast<u64*>(p - 16)
        u64* st = cast<u64*>(&__ins_heap_state)
        u64* lock = st + 14
        while !atomicCompareExchange<u64>(lock, 0, 1, "acquire") {
            while atomicLoad<u64>(lock, "relaxed") != 0 {
                asm(pause)
            }
        }
        u64* tag = h + 1
        if ~tag == 1279349319 {
            ~tag = 0
            atomicStore<u64>(lock, 0, "release")
            @free(cast<u8*>(h), ~h, 16)
            return
        }
        if ~tag != 1396788300 {
            atomicStore<u64>(lock, 0, "release")
            return
        }
        // Clearing the tag turns a second free of this block into a no-op.
        ~tag = 0
        u64* head = st + ~h
        ~h = ~head
        ~head = cast<u64>(h)
        atomicStore<u64>(lock, 0, "release")
    }
}

// --- string hashing ------------------------------------------------------
// Portable word-wise multiply/xor-shift hash. MUST stay bit-for-bit identical
// to Hashing::portableStringHash in include/utilities/string_hash.hpp so a
// compile-time-folded literal hash equals the runtime hash of the same bytes.
// Reads 8-byte native (little-endian) words over [0, len); the trailing partial
// word is assembled byte-wise. len is scanned within the string, so no read
// occurs at or past the NUL terminator.
fun [name(__ins_hash_bytes)] hashBytes(u8* ptr, u64 len) -> u64 {
    u64 mul = 11400714819323198485      // 0x9E3779B97F4A7C15 (golden ratio)
    u64 h = 14695981039346656037        // 0xCBF29CE484222325 (FNV offset basis)
    h = h ^ (len * mul)
    unsafe {
        u64 base = cast<u64>(ptr)
        u64 i = 0
        while i + 8 <= len {
            u64 k = ~cast<u64*>(base + i)
            h = h ^ k
            h = h * mul
            h = h ^ (h >> 47)
            i = i + 8
        }
        u64 tail = 0
        u64 s = 0
        while i < len {
            tail = tail | (cast<u64>(ptr[i]) << s)
            s = s + 8
            i = i + 1
        }
        h = h ^ tail
        h = h * mul
        h = h ^ (h >> 47)
    }
    h = h ^ (h >> 32)
    h = h * mul
    h = h ^ (h >> 29)
    return h
}

// Hash a NUL-terminated string: find its length, then hash those bytes.
fun [name(__ins_hash)] hash(text s) -> u64 {
    unsafe {
        u8* p = cast<u8*>(s)
        u64 len = 0
        while p[len] != 0 {
            len = len + 1
        }
        return hashBytes(p, len)
    }
}

// Null-safe content equality for `text` (`==`/`!=` lower to this). Returns 1 when
// equal, 0 otherwise. If either side is null, falls back to pointer equality so a
// `text == cast<text>(0)` null check stays correct (no dereference of null).
fun [name(__ins_streq)] streq(text a, text b) -> i64 {
    unsafe {
        u64 ua = cast<u64>(a)
        u64 ub = cast<u64>(b)
        if ua == 0 {
            if ub == 0 {
                return 1
            }
            return 0
        }
        if ub == 0 {
            return 0
        }
        u8* pa = cast<u8*>(a)
        u8* pb = cast<u8*>(b)
        u64 i = 0
        while true {
            u8 ca = pa[i]
            u8 cb = pb[i]
            if ca != cb {
                return 0
            }
            if ca == 0 {
                return 1
            }
            i = i + 1
        }
    }
    return 1
}
)Insty";

struct CoreModule {
    std::shared_ptr<AST::ProgramRoot> ast;
    Sema::SemaResult sema;
    bool ok = false;
};

}

namespace {

// Cache of the analyzed core module, keyed by the owning TypeContext's
// process-unique id (not its address). The CoreModule's SemaResult holds
// TypeRefs (raw const Type*) owned by that TypeContext; keying on the raw
// pointer is unsafe because a destroyed context can be recreated at the same
// address, which would return a stale CoreModule full of dangling TypeRefs.
std::unordered_map<uint64_t, std::unique_ptr<CoreModule>> g_coreCache;

CoreModule* getCoreModule(Types::TypeContext& types) {
    auto it = g_coreCache.find(types.id());
    if (it != g_coreCache.end()) {
        return it->second.get();
    }
    auto cm = std::make_unique<CoreModule>();

    std::string source = kCoreSource;
    ErrorReporting::ErrorReporter scratch(source, "<core>");
    Parser parser;
    std::string mutableSource = source;
    cm->ast = parser.produceAST(mutableSource);
    if (cm->ast && !scratch.hasError()) {
        Sema::Analyzer analyzer(types, &scratch);
        cm->sema = analyzer.analyze(cm->ast, {});
        cm->ok = cm->sema.ok && !scratch.hasError();
    }
    // The core is part of the compiler: if it stops checking, say so rather
    // than fail later with "string interpolation requires the runtime module".
    if (!cm->ok) {
        std::cerr << "internal error: the built-in core runtime (<core>) does not compile:\n";
        scratch.printAll();
    }

    CoreModule* raw = cm.get();
    g_coreCache[types.id()] = std::move(cm);
    return raw;
}

}

const Sema::SemaResult* getCoreRuntimeModule(Types::TypeContext& types) {
    CoreModule* core = getCoreModule(types);
    if (!core || !core->ok) return nullptr;
    return &core->sema;
}
