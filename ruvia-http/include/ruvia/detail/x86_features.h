#pragma once

#if defined(_MSC_VER) && (defined(__x86_64__) || defined(_M_X64))
#include <intrin.h>
#endif

namespace ruvia::detail {

[[nodiscard]] inline bool has_avx2() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER)
    static const bool supported = [] {
        int regs[4];
        __cpuid(regs, 0);
        if (regs[0] < 7) {
            return false;
        }
        __cpuidex(regs, 1, 0);
        // XGETBV requires OSXSAVE. Both XMM and YMM state must be enabled.
        constexpr int avx_os = (1 << 27) | (1 << 28);
        if ((regs[2] & avx_os) != avx_os || (_xgetbv(0) & 6) != 6) {
            return false;
        }
        __cpuidex(regs, 7, 0);
        return (regs[1] & (1 << 5)) != 0;
    }();
    return supported;
#else
    return __builtin_cpu_supports("avx2");
#endif
#else
    return false;
#endif
}

}  // namespace ruvia::detail
