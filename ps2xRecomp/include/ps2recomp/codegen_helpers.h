#ifndef PS2RECOMP_CODEGEN_HELPERS_H
#define PS2RECOMP_CODEGEN_HELPERS_H

#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <fmt/format.h>

namespace ps2recomp::codegen
{
    inline std::string formatFloatLiteral(float value)
    {
        if (!std::isfinite(value))
        {
            return (value < 0.0f) ? "-INFINITY" : "INFINITY";
        }

        std::string literal = fmt::format("{:.9g}", value);
        if (literal.find_first_of(".eE") == std::string::npos)
        {
            literal += ".0";
        }
        literal += 'f';
        return literal;
    }

    // Whether translated code hands the context to the runtime (syscalls, traps,
    // MMIO, VU0 programs), which may read the guest pc. Everything else runs without
    // it: see PS2_GUEST_PC in ps2_runtime_macros.h.
    inline bool readsGuestPc(const std::string &code)
    {
        return code.find("runtime->") != std::string::npos || code.find("runtime)") != std::string::npos ||
               code.find("ctx->pc") != std::string::npos;
    }

    // A jump, a branch or simply running on into another function, one that has its
    // own pointer (CodeGenerator::hasCallSlot). See PS2_GUEST_CONTINUE.
    inline std::string continueInFunction(uint32_t target, uint32_t sourcePc, std::string_view indent)
    {
        return fmt::format("{0}{{\n"
                           "{0}    extern PS2Runtime::RecompiledFunction ps2_call_{1:x};\n"
                           "{0}    PS2_GUEST_CONTINUE(ps2_call_{1:x}, 0x{1:X}u, 0x{2:X}u);\n"
                           "{0}}}\n",
                           indent, target, sourcePc);
    }

    inline std::string vuMaskExpr(uint8_t dest_mask)
    {
        return fmt::format("_mm_castsi128_ps(_mm_set_epi32({}, {}, {}, {}))",
                           (dest_mask & 0x1) ? -1 : 0,
                           (dest_mask & 0x2) ? -1 : 0,
                           (dest_mask & 0x4) ? -1 : 0,
                           (dest_mask & 0x8) ? -1 : 0);
    }
}

#endif // PS2RECOMP_CODEGEN_HELPERS_H
