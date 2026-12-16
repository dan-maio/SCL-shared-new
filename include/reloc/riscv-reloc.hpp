/**
 * @file riscv-reloc.hpp
 * @brief RV32 relocation applier for scl::reloc (ET_REL objects, SHT_RELA).
 *
 * The objects come from `gcc -r` with `-mcmodel=medany -mno-relax`: code
 * reaches everything PC-relative (`auipc` + `addi`/`lw`/`sw`/`jalr`), and
 * no linker relaxation is expected, so R_RISCV_RELAX and R_RISCV_ALIGN are
 * ignored (the padding the assembler wrote stays, and nothing moves).
 *
 * Header-only and freestanding, like the ARM applier: no allocation, no
 * exceptions, every function noexcept. The loader gives the symbol value
 * S, the explicit addend A (RELA) and the site P; apply() writes the
 * instruction or the data word and reports an out-of-range value instead
 * of truncating it.
 *
 * R_RISCV_PCREL_LO12_I / _S do not name the target: their symbol is the
 * `auipc` that holds the high part. The loader finds that R_RISCV_PCREL_HI20
 * and passes its full value (S + A - P of the auipc) as `hi_value`.
 */
#ifndef RELOC_RISCV_RELOC_HPP
#define RELOC_RISCV_RELOC_HPP

#include "loader/error.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace loader::riscv {

enum : std::uint8_t {
    R_32           = 1,
    R_BRANCH       = 16,
    R_JAL          = 17,
    R_CALL         = 18,
    R_CALL_PLT     = 19,
    R_PCREL_HI20   = 23,
    R_PCREL_LO12_I = 24,
    R_PCREL_LO12_S = 25,
    R_HI20         = 26,
    R_LO12_I       = 27,
    R_LO12_S       = 28,
    R_ADD8         = 33,
    R_ADD16        = 34,
    R_ADD32        = 35,
    R_SUB8         = 37,
    R_SUB16        = 38,
    R_SUB32        = 39,
    R_ALIGN        = 43,
    R_RVC_BRANCH   = 44,
    R_RVC_JUMP     = 45,
    R_RELAX        = 51,
    R_SUB6         = 52,
    R_SET6         = 53,
    R_SET8         = 54,
    R_SET16        = 55,
    R_SET32        = 56,
    R_32_PCREL     = 57,
};

struct context {
    std::uint32_t S;        ///< Symbol value.
    std::uint32_t A;        ///< Addend (RELA r_addend).
    std::uint32_t P;        ///< Address of the relocation site.
    std::uint32_t hi_value; ///< PCREL_LO12_*: S + A - P of the matching PCREL_HI20.
};

// ---- little-endian access (sites may be only 2-byte aligned, with RVC) ----
inline std::uint32_t ld32(const std::byte* p) noexcept { std::uint32_t v; std::memcpy(&v, p, 4); return v; }
inline std::uint16_t ld16(const std::byte* p) noexcept { std::uint16_t v; std::memcpy(&v, p, 2); return v; }
inline void st32(std::byte* p, std::uint32_t v) noexcept { std::memcpy(p, &v, 4); }
inline void st16(std::byte* p, std::uint16_t v) noexcept { std::memcpy(p, &v, 2); }

inline bool fits_signed(std::int32_t v, unsigned bits) noexcept {
    const std::int32_t lim = 1 << (bits - 1u);
    return v >= -lim && v < lim;
}

/// High 20 bits for `lui` / `auipc`, rounded so the sign-extended low 12
/// bits add back to @p v.
inline std::uint32_t hi20(std::uint32_t v) noexcept { return (v + 0x800u) & 0xfffff000u; }
inline std::uint32_t lo12(std::uint32_t v) noexcept { return v - hi20(v); }   // as a signed 12-bit

inline void set_u(std::byte* p, std::uint32_t v) noexcept {           // U-type: imm[31:12]
    st32(p, (ld32(p) & 0x00000fffu) | hi20(v));
}
inline void set_i(std::byte* p, std::uint32_t v) noexcept {           // I-type: imm[11:0] at 31:20
    st32(p, (ld32(p) & 0x000fffffu) | (lo12(v) << 20));
}
inline void set_s(std::byte* p, std::uint32_t v) noexcept {           // S-type: imm[11:5] 31:25, [4:0] 11:7
    const std::uint32_t l = lo12(v);
    st32(p, (ld32(p) & 0x01fff07fu) | ((l & 0xfe0u) << 20) | ((l & 0x1fu) << 7));
}
inline void set_b(std::byte* p, std::uint32_t d) noexcept {           // B-type, 13-bit offset
    std::uint32_t w = ld32(p) & 0x01fff07fu;
    w |= ((d >> 12) & 1u) << 31 | ((d >> 5) & 0x3fu) << 25 |
         ((d >> 1) & 0xfu) << 8 | ((d >> 11) & 1u) << 7;
    st32(p, w);
}
inline void set_j(std::byte* p, std::uint32_t d) noexcept {           // J-type, 21-bit offset
    std::uint32_t w = ld32(p) & 0x00000fffu;
    w |= ((d >> 20) & 1u) << 31 | ((d >> 1) & 0x3ffu) << 21 |
         ((d >> 11) & 1u) << 20 | ((d >> 12) & 0xffu) << 12;
    st32(p, w);
}
inline void set_cb(std::byte* p, std::uint32_t d) noexcept {          // c.beqz / c.bnez, 9-bit offset
    std::uint16_t h = ld16(p) & 0xe383u;
    h |= ((d >> 8) & 1u) << 12 | ((d >> 3) & 3u) << 10 | ((d >> 6) & 3u) << 5 |
         ((d >> 1) & 3u) << 3 | ((d >> 5) & 1u) << 2;
    st16(p, h);
}
inline void set_cj(std::byte* p, std::uint32_t d) noexcept {          // c.j / c.jal, 12-bit offset
    std::uint16_t h = ld16(p) & 0xe003u;
    h |= ((d >> 11) & 1u) << 12 | ((d >> 4) & 1u) << 11 | ((d >> 8) & 3u) << 9 |
         ((d >> 10) & 1u) << 8 | ((d >> 6) & 1u) << 7 | ((d >> 7) & 1u) << 6 |
         ((d >> 1) & 7u) << 3 | ((d >> 5) & 1u) << 2;
    st16(p, h);
}

/// @brief Apply one relocation at @p p.
inline loader::error apply(std::uint8_t type, std::byte* p, const context& c) noexcept {
    using loader::error;
    const std::uint32_t v  = c.S + c.A;
    const std::uint32_t pc = v - c.P;
    const std::int32_t  d  = static_cast<std::int32_t>(pc);
    switch (type) {
    case R_32:       st32(p, v);  return error::OK;
    case R_32_PCREL: st32(p, pc); return error::OK;

    case R_BRANCH:
        if ((d & 1) || !fits_signed(d, 13)) return error::RELOC_OVERFLOW;
        set_b(p, pc); return error::OK;
    case R_JAL:
        if ((d & 1) || !fits_signed(d, 21)) return error::RELOC_OVERFLOW;
        set_j(p, pc); return error::OK;
    case R_RVC_BRANCH:
        if ((d & 1) || !fits_signed(d, 9)) return error::RELOC_OVERFLOW;
        set_cb(p, pc); return error::OK;
    case R_RVC_JUMP:
        if ((d & 1) || !fits_signed(d, 12)) return error::RELOC_OVERFLOW;
        set_cj(p, pc); return error::OK;

    case R_CALL:
    case R_CALL_PLT:                     // auipc ra, hi ; jalr ra, lo(ra)
        set_u(p, pc);
        set_i(p + 4, pc);
        return error::OK;

    case R_PCREL_HI20: set_u(p, pc);         return error::OK;
    case R_PCREL_LO12_I: set_i(p, c.hi_value); return error::OK;
    case R_PCREL_LO12_S: set_s(p, c.hi_value); return error::OK;
    case R_HI20:   set_u(p, v); return error::OK;
    case R_LO12_I: set_i(p, v); return error::OK;
    case R_LO12_S: set_s(p, v); return error::OK;

    // Label differences (switch tables, .eh_frame): the word keeps what the
    // assembler put there, plus or minus the symbol.
    case R_ADD8:  *p = static_cast<std::byte>(std::to_integer<std::uint8_t>(*p) + v); return error::OK;
    case R_SUB8:  *p = static_cast<std::byte>(std::to_integer<std::uint8_t>(*p) - v); return error::OK;
    case R_ADD16: st16(p, static_cast<std::uint16_t>(ld16(p) + v)); return error::OK;
    case R_SUB16: st16(p, static_cast<std::uint16_t>(ld16(p) - v)); return error::OK;
    case R_ADD32: st32(p, ld32(p) + v); return error::OK;
    case R_SUB32: st32(p, ld32(p) - v); return error::OK;
    case R_SUB6:
        *p = static_cast<std::byte>((std::to_integer<std::uint8_t>(*p) & 0xc0u) |
                                    ((std::to_integer<std::uint8_t>(*p) - v) & 0x3fu));
        return error::OK;
    case R_SET6:
        *p = static_cast<std::byte>((std::to_integer<std::uint8_t>(*p) & 0xc0u) | (v & 0x3fu));
        return error::OK;
    case R_SET8:  *p = static_cast<std::byte>(v); return error::OK;
    case R_SET16: st16(p, static_cast<std::uint16_t>(v)); return error::OK;
    case R_SET32: st32(p, v); return error::OK;

    case R_ALIGN:   // no relaxation: the assembler's padding stays as it is
    case R_RELAX:
        return error::OK;
    default:
        return error::UNSUPPORTED_RELOC;
    }
}

} // namespace loader::riscv

#endif // RELOC_RISCV_RELOC_HPP
