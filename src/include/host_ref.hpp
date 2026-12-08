#pragma once
// Reference implementations of the host helpers emitted by moteir for i64 and
// f64 values. Header-only so the CLI, tests and embedders can register the
// same table without another translation unit.
//
// Two-call convention: an operation returning 64 bits is exposed as
// <name>_lo and <name>_hi. Both take the same arguments and compute the full
// result; one returns the low dword and the other the high dword.

#include <bit>
#include <cmath>
#include <cstdint>

#include "define.hpp"

namespace HOST::REF
{
    using Function = dword (*)(void *, const dword *, int);

    namespace detail
    {
        inline std::uint64_t join(const dword *args)
        {
            return static_cast<std::uint64_t>(args[0]) |
                   (static_cast<std::uint64_t>(args[1]) << 32);
        }

        inline std::int64_t joinSigned(const dword *args)
        {
            return std::bit_cast<std::int64_t>(join(args));
        }

        inline double joinDouble(const dword *args)
        {
            return std::bit_cast<double>(join(args));
        }

        inline dword low(std::uint64_t value) { return static_cast<dword>(value); }
        inline dword high(std::uint64_t value)
        {
            return static_cast<dword>(value >> 32);
        }

        inline std::uint64_t f64Bits(double value)
        {
            return std::bit_cast<std::uint64_t>(value);
        }

        inline double f32Value(dword bits)
        {
            return static_cast<double>(std::bit_cast<float>(bits));
        }

        inline std::int64_t doubleToI64(double value)
        {
            // The translator traps out-of-range/NaN before calling; clamp
            // defensively so the host function itself never has UB.
            if (std::isnan(value) || value < -9223372036854775808.0 ||
                value >= 9223372036854775808.0)
                return 0;
            return static_cast<std::int64_t>(value);
        }

        inline std::uint64_t doubleToU64(double value)
        {
            if (std::isnan(value) || value <= -1.0 ||
                value >= 18446744073709551616.0)
                return 0;
            if (value < 0.0)
                return 0;
            return static_cast<std::uint64_t>(value);
        }

    }

    // --- i64 arithmetic -----------------------------------------------------

    inline dword i64MulLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        const std::uint64_t left = detail::join(args);
        const std::uint64_t right = detail::join(args + 2);
        return detail::low(left * right);
    }
    inline dword i64MulHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        const std::uint64_t left = detail::join(args);
        const std::uint64_t right = detail::join(args + 2);
        return detail::high(left * right);
    }

    inline std::uint64_t signedDiv(const dword *args, bool remainder)
    {
        const std::int64_t left = detail::joinSigned(args);
        const std::int64_t right = detail::joinSigned(args + 2);
        if (right == 0 || (left == INT64_MIN && right == -1))
            return 0;
        return std::bit_cast<std::uint64_t>(remainder ? left % right : left / right);
    }

    inline std::uint64_t unsignedDiv(const dword *args, bool remainder)
    {
        const std::uint64_t left = detail::join(args);
        const std::uint64_t right = detail::join(args + 2);
        if (right == 0)
            return 0;
        return remainder ? left % right : left / right;
    }

    inline dword i64SDivLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::low(signedDiv(args, false));
    }
    inline dword i64SDivHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::high(signedDiv(args, false));
    }
    inline dword i64UDivLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::low(unsignedDiv(args, false));
    }
    inline dword i64UDivHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::high(unsignedDiv(args, false));
    }
    inline dword i64SRemLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::low(signedDiv(args, true));
    }
    inline dword i64SRemHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::high(signedDiv(args, true));
    }
    inline dword i64URemLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::low(unsignedDiv(args, true));
    }
    inline dword i64URemHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::high(unsignedDiv(args, true));
    }

    inline std::uint64_t shiftBits(const dword *args, int kind)
    {
        const std::uint64_t value = detail::join(args);
        const unsigned count = args[2] & 63u;
        if (kind == 0)
            return value << count;
        if (kind == 1)
            return value >> count;
        return std::bit_cast<std::uint64_t>(
            std::bit_cast<std::int64_t>(value) >> count);
    }

    inline dword i64ShlLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 3)
            return 0;
        return detail::low(shiftBits(args, 0));
    }
    inline dword i64ShlHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 3)
            return 0;
        return detail::high(shiftBits(args, 0));
    }
    inline dword i64LShrLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 3)
            return 0;
        return detail::low(shiftBits(args, 1));
    }
    inline dword i64LShrHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 3)
            return 0;
        return detail::high(shiftBits(args, 1));
    }
    inline dword i64AShrLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 3)
            return 0;
        return detail::low(shiftBits(args, 2));
    }
    inline dword i64AShrHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 3)
            return 0;
        return detail::high(shiftBits(args, 2));
    }

    // --- f64 arithmetic -----------------------------------------------------

    inline double binaryDouble(const dword *args, char op)
    {
        const double left = detail::joinDouble(args);
        const double right = detail::joinDouble(args + 2);
        switch (op)
        {
        case '+':
            return left + right;
        case '-':
            return left - right;
        case '*':
            return left * right;
        default:
            return left / right;
        }
    }

    inline dword f64AddLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::low(detail::f64Bits(binaryDouble(args, '+')));
    }
    inline dword f64AddHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::high(detail::f64Bits(binaryDouble(args, '+')));
    }
    inline dword f64SubLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::low(detail::f64Bits(binaryDouble(args, '-')));
    }
    inline dword f64SubHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::high(detail::f64Bits(binaryDouble(args, '-')));
    }
    inline dword f64MulLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::low(detail::f64Bits(binaryDouble(args, '*')));
    }
    inline dword f64MulHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::high(detail::f64Bits(binaryDouble(args, '*')));
    }
    inline dword f64DivLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::low(detail::f64Bits(binaryDouble(args, '/')));
    }
    inline dword f64DivHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        return detail::high(detail::f64Bits(binaryDouble(args, '/')));
    }

    inline dword f64SqrtLo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        return detail::low(detail::f64Bits(std::sqrt(detail::joinDouble(args))));
    }
    inline dword f64SqrtHi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        return detail::high(detail::f64Bits(std::sqrt(detail::joinDouble(args))));
    }

    inline dword f64Cmp(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        const double left = detail::joinDouble(args);
        const double right = detail::joinDouble(args + 2);
        const bool unordered = std::isnan(left) || std::isnan(right);
        dword mask = 0;
        if (!unordered)
        {
            if (left == right)
                mask |= 1u;
            if (left < right)
                mask |= 2u;
            if (left > right)
                mask |= 4u;
        }
        if (unordered)
            mask |= 8u;
        return mask;
    }

    // --- conversions --------------------------------------------------------

    inline dword i64ToF64Lo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        const double value = static_cast<double>(detail::joinSigned(args));
        return detail::low(detail::f64Bits(value));
    }
    inline dword i64ToF64Hi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        const double value = static_cast<double>(detail::joinSigned(args));
        return detail::high(detail::f64Bits(value));
    }
    inline dword u64ToF64Lo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        const double value = static_cast<double>(detail::join(args));
        return detail::low(detail::f64Bits(value));
    }
    inline dword u64ToF64Hi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        const double value = static_cast<double>(detail::join(args));
        return detail::high(detail::f64Bits(value));
    }

    inline dword f64ToI64Lo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        const std::int64_t value = detail::doubleToI64(detail::joinDouble(args));
        return detail::low(std::bit_cast<std::uint64_t>(value));
    }
    inline dword f64ToI64Hi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        const std::int64_t value = detail::doubleToI64(detail::joinDouble(args));
        return detail::high(std::bit_cast<std::uint64_t>(value));
    }
    inline dword f64ToU64Lo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        return detail::low(detail::doubleToU64(detail::joinDouble(args)));
    }
    inline dword f64ToU64Hi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        return detail::high(detail::doubleToU64(detail::joinDouble(args)));
    }

    // 1 when a double fits in a signed/unsigned integer of args[2] bits.
    // args[3] selects signed (non-zero) or unsigned.
    inline dword f64ToIntValid(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 4)
            return 0;
        const double value = detail::joinDouble(args);
        const unsigned bits = args[2];
        const bool signedTarget = args[3] != 0;
        if (bits == 0 || bits > 64 || !std::isfinite(value))
            return 0;
        const double lower =
            signedTarget ? -std::ldexp(1.0, static_cast<int>(bits) - 1) : 0.0;
        const double upper =
            std::ldexp(1.0, static_cast<int>(bits) - (signedTarget ? 1 : 0));
        return value >= lower && value < upper ? 1u : 0u;
    }

    inline dword i64ToF32(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        return std::bit_cast<std::uint32_t>(
            static_cast<float>(detail::joinSigned(args)));
    }
    inline dword u64ToF32(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        return std::bit_cast<std::uint32_t>(static_cast<float>(detail::join(args)));
    }

    inline std::uint64_t f32ToI64(const dword *args)
    {
        return std::bit_cast<std::uint64_t>(
            detail::doubleToI64(detail::f32Value(args[0])));
    }
    inline std::uint64_t f32ToU64(const dword *args)
    {
        return detail::doubleToU64(detail::f32Value(args[0]));
    }
    inline dword f32ToI64Lo(void *, const dword *args, int arity)
    {
        return args == nullptr || arity != 1 ? 0 : detail::low(f32ToI64(args));
    }
    inline dword f32ToI64Hi(void *, const dword *args, int arity)
    {
        return args == nullptr || arity != 1 ? 0 : detail::high(f32ToI64(args));
    }
    inline dword f32ToU64Lo(void *, const dword *args, int arity)
    {
        return args == nullptr || arity != 1 ? 0 : detail::low(f32ToU64(args));
    }
    inline dword f32ToU64Hi(void *, const dword *args, int arity)
    {
        return args == nullptr || arity != 1 ? 0 : detail::high(f32ToU64(args));
    }

    inline dword f32ToF64Lo(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 1)
            return 0;
        const double value = detail::f32Value(args[0]);
        return detail::low(detail::f64Bits(value));
    }
    inline dword f32ToF64Hi(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 1)
            return 0;
        const double value = detail::f32Value(args[0]);
        return detail::high(detail::f64Bits(value));
    }

    inline dword f64ToF32(void *, const dword *args, int arity)
    {
        if (args == nullptr || arity != 2)
            return 0;
        return std::bit_cast<std::uint32_t>(
            static_cast<float>(detail::joinDouble(args)));
    }

    struct Registration
    {
        const char *name;
        int arity;
        Function function;
    };

    inline constexpr Registration FUNCTIONS[] = {
        {"i64_mul_lo", 4, &i64MulLo},       {"i64_mul_hi", 4, &i64MulHi},
        {"i64_sdiv_lo", 4, &i64SDivLo},     {"i64_sdiv_hi", 4, &i64SDivHi},
        {"i64_udiv_lo", 4, &i64UDivLo},     {"i64_udiv_hi", 4, &i64UDivHi},
        {"i64_srem_lo", 4, &i64SRemLo},     {"i64_srem_hi", 4, &i64SRemHi},
        {"i64_urem_lo", 4, &i64URemLo},     {"i64_urem_hi", 4, &i64URemHi},
        {"i64_shl_lo", 3, &i64ShlLo},       {"i64_shl_hi", 3, &i64ShlHi},
        {"i64_lshr_lo", 3, &i64LShrLo},     {"i64_lshr_hi", 3, &i64LShrHi},
        {"i64_ashr_lo", 3, &i64AShrLo},     {"i64_ashr_hi", 3, &i64AShrHi},
        {"f64_add_lo", 4, &f64AddLo},       {"f64_add_hi", 4, &f64AddHi},
        {"f64_sub_lo", 4, &f64SubLo},       {"f64_sub_hi", 4, &f64SubHi},
        {"f64_mul_lo", 4, &f64MulLo},       {"f64_mul_hi", 4, &f64MulHi},
        {"f64_div_lo", 4, &f64DivLo},       {"f64_div_hi", 4, &f64DivHi},
        {"f64_sqrt_lo", 2, &f64SqrtLo},     {"f64_sqrt_hi", 2, &f64SqrtHi},
        {"f64_cmp", 4, &f64Cmp},
        {"i64_to_f64_lo", 2, &i64ToF64Lo},  {"i64_to_f64_hi", 2, &i64ToF64Hi},
        {"u64_to_f64_lo", 2, &u64ToF64Lo},  {"u64_to_f64_hi", 2, &u64ToF64Hi},
        {"f64_to_i64_lo", 2, &f64ToI64Lo},  {"f64_to_i64_hi", 2, &f64ToI64Hi},
        {"f64_to_u64_lo", 2, &f64ToU64Lo},  {"f64_to_u64_hi", 2, &f64ToU64Hi},
        {"f64_to_int_valid", 4, &f64ToIntValid},
        {"i64_to_f32", 2, &i64ToF32},       {"u64_to_f32", 2, &u64ToF32},
        {"f32_to_i64_lo", 1, &f32ToI64Lo},  {"f32_to_i64_hi", 1, &f32ToI64Hi},
        {"f32_to_u64_lo", 1, &f32ToU64Lo},  {"f32_to_u64_hi", 1, &f32ToU64Hi},
        {"f32_to_f64_lo", 1, &f32ToF64Lo},  {"f32_to_f64_hi", 1, &f32ToF64Hi},
        {"f64_to_f32", 2, &f64ToF32},
    };
}
