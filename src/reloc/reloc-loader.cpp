/**
 * @file reloc-loader.cpp
 * @brief scl::reloc — ET_REL (relocatable) module loader implementation.
 * @see reloc/reloc-loader.hpp
 */
#include "reloc/reloc-loader.hpp"
#include "loader/arm-reloc.hpp"
#include "reloc/riscv-reloc.hpp"
#include "loader/elf-types.hpp"
#include "loader/detail/bytes.hpp"     // load_word / name_at
#include "scl/os-hooks.h"
#include "scl/log.h"
#include "scl/unwind-exidx.h"
#include "scl/cache.h"

#include <cstring>

namespace reloc {
namespace {

using loader::error;

struct loader_guard {
    loader_guard() noexcept  { scl_loader_lock(); }
    ~loader_guard() noexcept { scl_loader_unlock(); }
};
using loader::detail::load_word;
using loader::detail::name_at;
using std::uint8_t;
using std::uint16_t;
using std::uint32_t;

// ---- ELF constants we need (ET_REL side; the rest live in elf-types.hpp) ----
constexpr uint16_t ET_REL   = 1;
constexpr uint16_t EM_ARM   = 40;
constexpr uint16_t EM_RISCV = 243;
constexpr uint32_t SHT_RELA       = 4;
constexpr uint32_t SHT_PROGBITS   = 1;
constexpr uint32_t SHT_SYMTAB     = 2;
constexpr uint32_t SHT_NOBITS     = 8;
constexpr uint32_t SHT_REL        = 9;
constexpr uint32_t SHT_INIT_ARRAY = 14;
constexpr uint32_t SHF_WRITE      = 1;
constexpr uint32_t SHF_ALLOC      = 2;
constexpr uint16_t SHN_UNDEF = 0;
constexpr uint16_t SHN_ABS   = 0xfff1;

// Elf32 struct field offsets.
constexpr uint32_t EH_TYPE = 16, EH_MACHINE = 18, EH_SHOFF = 32,
                   EH_SHENTSIZE = 46, EH_SHNUM = 48;
constexpr uint32_t SH_NAME = 0, SH_TYPE = 4, SH_FLAGS = 8, SH_OFFSET = 16,
                   SH_SIZE = 20, SH_LINK = 24, SH_INFO = 28, SH_ADDRALIGN = 32,
                   SH_ENTSIZE = 36;
constexpr uint32_t ST_NAME = 0, ST_VALUE = 4, ST_INFO = 12, ST_SHNDX = 14;
constexpr uint32_t REL_OFFSET = 0, REL_INFO = 4, RELA_ADDEND = 8;
constexpr uint32_t SYMSZ = 16, RELSZ = 8, RELASZ = 12;

inline uint16_t load16(std::span<const std::byte> s, uint32_t off) noexcept {
    if (off + 2u > s.size()) return 0;
    return static_cast<uint16_t>(std::to_integer<uint8_t>(s[off]) |
                                 (std::to_integer<uint8_t>(s[off + 1]) << 8));
}
inline uint8_t load8(std::span<const std::byte> s, uint32_t off) noexcept {
    return off < s.size() ? std::to_integer<uint8_t>(s[off]) : 0;
}
inline uint32_t align_up(uint32_t v, uint32_t a) noexcept {
    return (a <= 1) ? v : (v + a - 1u) & ~(a - 1u);
}

/// Read one Shdr word field for section @p i.
struct sh_reader {
    std::span<const std::byte> img;
    uint32_t shoff; uint16_t shentsize;
    uint32_t f(uint16_t i, uint32_t field) const {
        return load_word(img, shoff + uint32_t(i) * shentsize + field);
    }
};

// ---- source-backed ELF reads (for streamed loads) ---------------------------
inline uint16_t le16p(const std::byte* p) noexcept {
    return static_cast<uint16_t>(std::to_integer<uint8_t>(p[0]) |
                                 (std::to_integer<uint8_t>(p[1]) << 8));
}
inline uint32_t le32p(const std::byte* p) noexcept {
    return static_cast<uint32_t>(std::to_integer<uint8_t>(p[0])) |
           (static_cast<uint32_t>(std::to_integer<uint8_t>(p[1])) << 8) |
           (static_cast<uint32_t>(std::to_integer<uint8_t>(p[2])) << 16) |
           (static_cast<uint32_t>(std::to_integer<uint8_t>(p[3])) << 24);
}

struct sh_info {
    uint32_t name{}, type{}, flags{}, offset{}, size{}, link{}, info{}, addralign{}, entsize{};
};

struct elf_view {
    std::span<const std::byte> img{};
    const loader::byte_source* src{};
    uint32_t size() const noexcept {
        return src ? static_cast<uint32_t>(src->size()) : static_cast<uint32_t>(img.size());
    }
    bool read(uint32_t off, void* dst, uint32_t len) const noexcept {
        if (off > size() || len > size() - off) return false;
        if (len == 0) return true;
        if (src != nullptr) {
            auto r = const_cast<loader::byte_source*>(src)->read_at(
                off, std::span<std::byte>(static_cast<std::byte*>(dst), len));
            return static_cast<bool>(r);
        }
        std::memcpy(dst, img.data() + off, len);
        return true;
    }
};

inline elf_view view_of(const module& m) noexcept {
    if (m.source != nullptr) return elf_view{{}, m.source};
    return elf_view{m.image, nullptr};
}

inline bool read_shdr(const elf_view& v, uint32_t shoff, uint16_t shentsize,
                      uint16_t idx, sh_info& out) noexcept {
    if (shentsize < 40) return false;
    const uint64_t off = uint64_t(shoff) + uint64_t(idx) * shentsize;
    if (off + 40u > v.size()) return false;
    std::byte b[40];
    if (!v.read(static_cast<uint32_t>(off), b, 40)) return false;
    out.name      = le32p(b + SH_NAME);
    out.type      = le32p(b + SH_TYPE);
    out.flags     = le32p(b + SH_FLAGS);
    out.offset    = le32p(b + SH_OFFSET);
    out.size      = le32p(b + SH_SIZE);
    out.link      = le32p(b + SH_LINK);
    out.info      = le32p(b + SH_INFO);
    out.addralign = le32p(b + SH_ADDRALIGN);
    out.entsize   = le32p(b + SH_ENTSIZE);
    return true;
}

inline error parse_ehdr_src(const elf_view& v, uint16_t& machine, uint32_t& shoff,
                            uint16_t& shentsize, uint16_t& shnum) noexcept {
    if (v.size() < 52) return error::NOT_ELF;
    std::byte h[52];
    if (!v.read(0, h, 52)) return error::NOT_ELF;
    if (std::to_integer<uint8_t>(h[0]) != 0x7f || std::to_integer<uint8_t>(h[1]) != 'E' ||
        std::to_integer<uint8_t>(h[2]) != 'L' || std::to_integer<uint8_t>(h[3]) != 'F')
        return error::NOT_ELF;
    machine = le16p(h + EH_MACHINE);
    if (machine != EM_ARM && machine != EM_RISCV) return error::NOT_ARM32;
    if (le16p(h + EH_TYPE) != ET_REL) return error::BAD_SECTION;
    shoff     = le32p(h + EH_SHOFF);
    shentsize = le16p(h + EH_SHENTSIZE);
    shnum     = le16p(h + EH_SHNUM);
    if (shnum == 0 || shnum > MAX_SECTIONS || shentsize < 40) return error::BAD_SECTION;
    const uint64_t end = uint64_t(shoff) + uint64_t(shnum) * shentsize;
    if (end > v.size()) return error::BAD_SECTION;
    return error::OK;
}

constexpr uint32_t kMaxSymName = 256;

inline bool read_name_src(const elf_view& v, uint32_t tab_off, uint32_t tab_sz, uint32_t off,
                          char* buf, uint32_t cap, std::string_view& out) noexcept {
    if (off >= tab_sz || cap == 0) { out = {}; return false; }
    const uint32_t avail = tab_sz - off;
    const uint32_t take  = avail < cap ? avail : cap;
    if (!v.read(tab_off + off, buf, take)) { out = {}; return false; }
    for (uint32_t i = 0; i < take; ++i) {
        if (buf[i] == '\0') { out = std::string_view(buf, i); return true; }
    }
    out = {};
    return false;
}

inline bool name_equals_src(const elf_view& v, uint32_t tab_off, uint32_t tab_sz, uint32_t off,
                            std::string_view target) noexcept {
    if (off >= tab_sz) return false;
    const uint32_t avail = tab_sz - off;
    if (target.size() >= avail) return false;
    char buf[64];
    uint32_t pos = 0;
    while (pos <= target.size()) {
        uint32_t need = static_cast<uint32_t>(target.size() + 1u - pos);
        if (need > sizeof(buf)) need = sizeof(buf);
        if (!v.read(tab_off + off + pos, buf, need)) return false;
        for (uint32_t i = 0; i < need; ++i) {
            const uint32_t at = pos + i;
            if (at == target.size()) return buf[i] == '\0';
            if (buf[i] != target[at]) return false;
        }
        pos += need;
    }
    return false;
}

// ---- source-backed symbol resolution ----------------------------------------
struct sym_env_src {
    const module* m{};
    elf_view v{};
    uint32_t symtab_off{}, symtab_sz{}, stride{SYMSZ};
    uint32_t strtab_off{}, strtab_sz{};
    loader::symbol_source resolve{};
    bool ok{false};
    bool last_valid{false};
    uint32_t last_si{}, last_addr{};

    bool init(const module& mod, loader::symbol_source r) noexcept {
        m = &mod; v = view_of(mod); resolve = r; ok = false; last_valid = false;
        sh_info st{}, sb{};
        if (!read_shdr(v, mod.shoff, mod.shentsize, mod.symtab_idx, st) || st.type != SHT_SYMTAB)
            return false;
        if (!read_shdr(v, mod.shoff, mod.shentsize, static_cast<uint16_t>(st.link), sb))
            return false;
        symtab_off = st.offset; symtab_sz = st.size;
        stride = st.entsize >= SYMSZ ? st.entsize : SYMSZ;
        strtab_off = sb.offset; strtab_sz = sb.size;
        ok = true;
        return true;
    }

    bool sym_entry(uint32_t si, std::byte out[SYMSZ]) const noexcept {
        const uint64_t rel = uint64_t(si) * stride;
        if (rel + SYMSZ > symtab_sz) return false;
        const uint64_t off = uint64_t(symtab_off) + rel;
        if (off + SYMSZ > v.size()) return false;
        return v.read(static_cast<uint32_t>(off), out, SYMSZ);
    }

    uint32_t addr_of(uint32_t si) {
        if (!ok) return 0;
        if (last_valid && last_si == si) return last_addr;
        std::byte sb[SYMSZ];
        if (!sym_entry(si, sb)) { ok = false; return 0; }
        const uint32_t val   = le32p(sb + ST_VALUE);
        const uint16_t shndx = le16p(sb + ST_SHNDX);
        if (shndx == SHN_UNDEF) {
            const uint32_t no = le32p(sb + ST_NAME);
            char nb[kMaxSymName];
            std::string_view nm;
            if (!read_name_src(v, strtab_off, strtab_sz, no, nb, sizeof(nb), nm)) {
                ok = false;
                return 0;
            }
            auto r = resolve(nm);
            if (!r) {
                scl_log_puts("[scl] unresolved import: ");
                for (char c : nm) scl_log_putc(c);
                scl_log_putc('\n');
                ok = false;
                return 0;
            }
            last_valid = true; last_si = si; last_addr = *r;
            return *r;
        }
        if (shndx == SHN_ABS) {
            last_valid = true; last_si = si; last_addr = val;
            return val;
        }
        if (shndx >= m->shnum || !m->valid) { ok = false; return 0; }
        const uint32_t a = m->sec_base[shndx] + val;
        last_valid = true; last_si = si; last_addr = a;
        return a;
    }
};

struct rel_entry {
    uint32_t offset{}, info{}, addend{};
};

inline bool read_rel_entry(const elf_view& v, uint32_t off, bool rela, rel_entry& out) noexcept {
    std::byte b[12];
    if (!v.read(off, b, rela ? 12u : 8u)) return false;
    out.offset = le32p(b + REL_OFFSET);
    out.info   = le32p(b + REL_INFO);
    out.addend = rela ? le32p(b + RELA_ADDEND) : 0u;
    return true;
}

// ---- symbol resolution ------------------------------------------------------
// Returns the runtime address of symbol @p si.  Defined symbols keep their own
// ARM/Thumb bit: ET_REL `st_value` is odd for Thumb and even for ARM.  External
// (UND) symbols come from the resolver, which already returns the correct bit.
struct sym_env {
    const module& m;
    std::span<const std::byte> img;
    uint32_t symtab_off, symtab_sz;
    std::span<const std::byte> strtab;
    loader::symbol_source resolve;

    bool ok = true;

    uint32_t addr_of(uint32_t si) {
        const uint32_t so = symtab_off + si * SYMSZ;
        if (so + SYMSZ > symtab_off + symtab_sz) { ok = false; return 0; }
        const uint16_t shndx = load16(img, so + ST_SHNDX);
        const uint32_t value = load_word(img, so + ST_VALUE);
        if (shndx == SHN_UNDEF) {                     // external -> resolver
            auto nm = name_at(strtab, load_word(img, so + ST_NAME));
            auto r = resolve(nm);
            if (!r) {
                scl_log_puts("[scl] unresolved import: ");
                for (char c : nm) scl_log_putc(c);
                scl_log_putc('\n');
                ok = false;
                return 0;
            }
            return *r;                                // already Thumb-correct
        }
        if (shndx == SHN_ABS) return value;           // absolute (bit 0 preserved)
        if (shndx >= m.shnum) { ok = false; return 0; }
        // `st_value` already carries the ARM/Thumb bit: GCC writes an odd
        // value for a Thumb function and an even value for an ARM function.
        // Do not OR bit 0 here — that turns every ARM function into Thumb.
        return m.sec_base[shndx] + value;
    }
};

// ---- phase helpers (shared by load and load_set) ----------------------------

inline uint32_t addr_of_buf(std::span<std::byte> b) noexcept {
    return static_cast<uint32_t>(reinterpret_cast<std::uintptr_t>(b.data()));
}

// Write address of section @p i (its run address + its area's delta).
inline std::byte* write_ptr(const module& m, uint16_t i, uint32_t run_addr) noexcept {
    const int32_t d = ((m.in_data >> i) & 1u) ? m.data_delta : m.code_delta;
    return reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(run_addr + static_cast<uint32_t>(d)));
}

// Place @p image's SHF_ALLOC sections: into @p code from *cu (packed, so
// load_set can pack several modules) and, if @p split, the writable ones into
// @p data from *du instead. Fill @p m and mark it placed. Does NOT apply
// relocations or run constructors.
error place_split(std::span<const std::byte> image, area code, uint32_t& cu,
                  area data, uint32_t& du, bool split, module& m) noexcept {
    if (image.size() < 52) return error::NOT_ELF;
    if (!(load8(image, 0) == 0x7f && load8(image, 1) == 'E' &&
          load8(image, 2) == 'L' && load8(image, 3) == 'F')) return error::NOT_ELF;
    const uint16_t machine = load16(image, EH_MACHINE);
    if (machine != EM_ARM && machine != EM_RISCV) return error::NOT_ARM32;
    if (load16(image, EH_TYPE)    != ET_REL) return error::BAD_SECTION;

    m = module{};
    m.machine = machine;
    m.image = image; m.arena = code.buf;
    const uint32_t cbuf = addr_of_buf(code.buf), dbuf = addr_of_buf(data.buf);
    m.code_run   = code.run ? code.run : cbuf;
    m.data_run   = split ? (data.run ? data.run : dbuf) : m.code_run;
    m.code_delta = static_cast<int32_t>(cbuf - m.code_run);
    m.data_delta = split ? static_cast<int32_t>(dbuf - m.data_run) : m.code_delta;
    m.shoff = load_word(image, EH_SHOFF);
    m.shentsize = load16(image, EH_SHENTSIZE);
    m.shnum = load16(image, EH_SHNUM);
    if (m.shnum == 0 || m.shnum > MAX_SECTIONS) return error::BAD_SECTION;
    sh_reader sh{image, m.shoff, m.shentsize};
    for (uint16_t i = 0; i < m.shnum; ++i) {
        if (sh.f(i, SH_TYPE) == SHT_SYMTAB) m.symtab_idx = i;
        const uint32_t flags = sh.f(i, SH_FLAGS);
        if (!(flags & SHF_ALLOC)) continue;
        const bool to_data = split && (flags & SHF_WRITE);
        std::span<std::byte> buf = to_data ? data.buf : code.buf;
        uint32_t& used = to_data ? du : cu;
        const uint32_t sz = sh.f(i, SH_SIZE), align = sh.f(i, SH_ADDRALIGN);
        used = align_up(used, align ? align : 4);
        if (used + sz > buf.size()) return error::OUT_OF_MEMORY;
        m.sec_base[i] = (to_data ? m.data_run : m.code_run) + used;
        if (to_data) m.in_data |= (std::uint64_t{1} << i);
        if (sh.f(i, SH_TYPE) == SHT_NOBITS) {
            std::memset(buf.data() + used, 0, sz);                // .bss
        } else {
            const uint32_t off = sh.f(i, SH_OFFSET);
            if (off + sz > image.size()) return error::BAD_SECTION;
            std::memcpy(buf.data() + used, image.data() + off, sz);
        }
        if (!to_data) m.used += sz;
        used += sz;
    }
    m.data_used = split ? du : 0;
    if (m.symtab_idx == 0) return error::BAD_SECTION;
    m.valid = true;   // "placed" — sym() works now (needed for cross-module resolve)
    return error::OK;
}

// Single arena (load, load_no_init, load_set): everything packed into @p arena.
error place_module(std::span<const std::byte> image, std::span<std::byte> arena,
                   uint32_t& used, module& m) noexcept {
    uint32_t unused = 0;
    return place_split(image, area{arena, 0}, used, area{}, unused, false, m);
}

// RISC-V: SHT_RELA sections (explicit addends). A PCREL_LO12_I/_S names the
// auipc of its PCREL_HI20 (a label at that instruction), so the matching
// HI20 is looked up in the same section by its site address.
error apply_relocs_riscv(module& m, const sh_reader& sh, sym_env& env) noexcept {
    for (uint16_t i = 0; i < m.shnum; ++i) {
        if (sh.f(i, SH_TYPE) != SHT_RELA) continue;
        const uint16_t tgt = static_cast<uint16_t>(sh.f(i, SH_INFO));
        if (tgt >= m.shnum || m.sec_base[tgt] == 0) continue;   // reloc for a non-loaded section
        const uint32_t tbase = m.sec_base[tgt], roff = sh.f(i, SH_OFFSET), rsz = sh.f(i, SH_SIZE);
        for (uint32_t o = 0; o + RELASZ <= rsz; o += RELASZ) {
            const uint32_t r_offset = load_word(m.image, roff + o + REL_OFFSET);
            const uint32_t r_info   = load_word(m.image, roff + o + REL_INFO);
            const uint32_t r_addend = load_word(m.image, roff + o + RELA_ADDEND);
            const uint8_t  type     = static_cast<uint8_t>(r_info & 0xffu);
            if (type == loader::riscv::R_ALIGN || type == loader::riscv::R_RELAX) continue;
            const uint32_t P  = tbase + r_offset;
            std::byte*     pp = write_ptr(m, tgt, P);
            const uint32_t S  = env.addr_of(r_info >> 8);
            if (!env.ok) return error::SYMBOL_NOT_FOUND;
            loader::riscv::context ctx{S, r_addend, P, 0};
            if (type == loader::riscv::R_PCREL_LO12_I || type == loader::riscv::R_PCREL_LO12_S) {
                const uint32_t auipc = S + r_addend;
                bool found = false;
                for (uint32_t q = 0; q + RELASZ <= rsz; q += RELASZ) {
                    const uint32_t qi = load_word(m.image, roff + q + REL_INFO);
                    if ((qi & 0xffu) != loader::riscv::R_PCREL_HI20) continue;
                    const uint32_t qp = tbase + load_word(m.image, roff + q + REL_OFFSET);
                    if (qp != auipc) continue;
                    const uint32_t qs = env.addr_of(qi >> 8);
                    if (!env.ok) return error::SYMBOL_NOT_FOUND;
                    ctx.hi_value = qs + load_word(m.image, roff + q + RELA_ADDEND) - qp;
                    found = true;
                    break;
                }
                if (!found) {
                    scl_log_puts("[scl] riscv: PCREL_LO12 without its PCREL_HI20\n");
                    return error::BAD_SECTION;
                }
            }
            if (auto e = loader::riscv::apply(type, pp, ctx); e != error::OK) {
                if (e == error::UNSUPPORTED_RELOC) {
                    scl_log_puts("[scl] riscv: unsupported relocation type ");
                    scl_log_putc(static_cast<char>('0' + type / 10));
                    scl_log_putc(static_cast<char>('0' + type % 10));
                    scl_log_putc('\n');
                }
                return e;
            }
        }
    }
    return error::OK;
}

// Apply @p m's relocations; UND symbols resolved through @p und.
error apply_relocs(module& m, loader::symbol_source und) noexcept {
    sh_reader sh{m.image, m.shoff, m.shentsize};
    const uint32_t symtab_off = sh.f(m.symtab_idx, SH_OFFSET);
    const uint32_t symtab_sz  = sh.f(m.symtab_idx, SH_SIZE);
    const uint16_t strtab_idx = static_cast<uint16_t>(sh.f(m.symtab_idx, SH_LINK));
    auto strtab = m.image.subspan(sh.f(strtab_idx, SH_OFFSET), sh.f(strtab_idx, SH_SIZE));
    sym_env env{m, m.image, symtab_off, symtab_sz, strtab, und};

    if (m.machine == EM_RISCV) return apply_relocs_riscv(m, sh, env);

    for (uint16_t i = 0; i < m.shnum; ++i) {
        if (sh.f(i, SH_TYPE) != SHT_REL) continue;
        const uint16_t tgt = static_cast<uint16_t>(sh.f(i, SH_INFO));
        if (tgt >= m.shnum || m.sec_base[tgt] == 0) continue;   // reloc for a non-loaded section
        const uint32_t tbase = m.sec_base[tgt], roff = sh.f(i, SH_OFFSET), rsz = sh.f(i, SH_SIZE);
        for (uint32_t o = 0; o + RELSZ <= rsz; o += RELSZ) {
            const uint32_t r_offset = load_word(m.image, roff + o + REL_OFFSET);
            const uint32_t r_info   = load_word(m.image, roff + o + REL_INFO);
            const uint8_t  type     = static_cast<uint8_t>(r_info & 0xffu);
            const uint32_t P        = tbase + r_offset;
            std::byte*     pp = write_ptr(m, tgt, P);
            const uint32_t S  = env.addr_of(r_info >> 8);
            if (!env.ok) return error::SYMBOL_NOT_FOUND;

            std::uint32_t A = 0;
            if (!loader::arm::decode_addend(type, pp, A))
                return error::UNSUPPORTED_RELOC;
            const loader::arm::isa site =
                loader::arm::is_thumb_branch(type) ? loader::arm::isa::thumb
                                                   : loader::arm::isa::arm;
            const loader::arm::context ctx{S, A, P, site};
            if (auto e = loader::arm::apply(type, pp, ctx); e != error::OK)
                return e;
        }
    }
    return error::OK;
}

constexpr uint32_t SHT_ARM_EXIDX = 0x70000001u;

inline uint32_t prel31_target(uint32_t where, uint32_t w) noexcept {
    const uint32_t a = (w & 0x40000000u) ? (w | 0x80000000u) : (w & 0x7fffffffu);
    return where + a;
}

// A partial link leaves one .ARM.exidx section per function group, unsorted, but the
// unwinder binary-searches one table. Build that table at the end of the arena and
// register it for the whole arena. Entries hold PREL31 values, so they are recomputed.
// @p arena is the code area's buffer, @p run_base its run address; the table is
// read and written through the buffer, its values are run addresses. Registered
// only if @p do_register (the code is at its run address).
error register_unwind(module* mods, int n, std::span<std::byte> arena, uint32_t& used,
                      uint32_t run_base, bool do_register) noexcept {
    struct entry { uint32_t fn, tab; };   // tab: an inline word, or the extab's address
    used = align_up(used, 8);
    auto* table = reinterpret_cast<entry*>(arena.data() + used);
    const uint32_t trun = run_base + used;
    const uint32_t cap = static_cast<uint32_t>((arena.size() - used) / sizeof(entry));
    uint32_t count = 0;
    for (int k = 0; k < n; ++k) {
        const module& m = mods[k];
        sh_reader sh{m.image, m.shoff, m.shentsize};
        for (uint16_t i = 0; i < m.shnum; ++i) {
            if (sh.f(i, SH_TYPE) != SHT_ARM_EXIDX || m.sec_base[i] == 0) continue;
            const uint32_t base = m.sec_base[i], sz = sh.f(i, SH_SIZE);
            for (uint32_t o = 0; o + 8 <= sz; o += 8) {
                if (count >= cap) return error::OUT_OF_MEMORY;
                const auto* w = reinterpret_cast<const uint32_t*>(write_ptr(m, i, base + o));
                entry e{prel31_target(base + o, w[0]), w[1]};
                if (e.tab != 1u && !(e.tab & 0x80000000u)) e.tab = prel31_target(base + o + 4, e.tab);
                uint32_t j = count++;
                for (; j > 0 && table[j - 1].fn > e.fn; --j) table[j] = table[j - 1];
                table[j] = e;
            }
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t at = trun + i * 8u;
        const uint32_t tab = table[i].tab;
        const uint32_t fn = (table[i].fn - at) & 0x7fffffffu;
        table[i].fn = fn;
        if (tab != 1u && !(tab & 0x80000000u)) table[i].tab = (tab - (at + 4u)) & 0x7fffffffu;
    }
    used += count * sizeof(entry);
    if (n == 1) {
        mods[0].exidx_base  = count ? trun : 0;
        mods[0].exidx_count = count;
    }
    if (do_register) {
        dl_exidx_unregister(run_base);
        if (count) dl_exidx_register(run_base, used, trun, static_cast<int>(count));
    }
    return error::OK;
}

// Run @p m's .init_array constructors (now ABS32-relocated to runtime addresses).
void run_ctors(module& m) noexcept {
    sh_reader sh{m.image, m.shoff, m.shentsize};
    for (uint16_t i = 0; i < m.shnum; ++i) {
        if (sh.f(i, SH_TYPE) != SHT_INIT_ARRAY || m.sec_base[i] == 0) continue;
        const uint32_t base = m.sec_base[i], sz = sh.f(i, SH_SIZE);
        for (uint32_t o = 0; o + 4 <= sz; o += 4) {
            uint32_t fp = *reinterpret_cast<const uint32_t*>(static_cast<std::uintptr_t>(base + o));
            // The relocation stored the constructor's own ARM/Thumb bit.
            if (fp) reinterpret_cast<void (*)()>(static_cast<std::uintptr_t>(fp))();
        }
    }
}

}  // namespace

std::uint32_t sym(const module& m, std::string_view name) noexcept;   // fwd (below)

namespace {
// Cross-module resolver for load_set: each placed module's exports first, then
// the external resolver (main).
struct set_ctx { module* mods; int n; loader::symbol_source ext; bool ext_first = false; };
loader::result<std::uint32_t> set_resolve(void* c, std::string_view nm) noexcept {
    auto* s = static_cast<set_ctx*>(c);
    if (s->ext_first)
        if (auto r = s->ext(nm)) return r;
    for (int i = 0; i < s->n; ++i)
        if (std::uint32_t a = sym(s->mods[i], nm)) return a;
    if (s->ext_first) return loader::unexpected(error::SYMBOL_NOT_FOUND);
    return s->ext(nm);
}
}  // namespace

namespace {
loader::result<module> load_impl(std::span<const std::byte> image, std::span<std::byte> arena,
                                 loader::symbol_source resolve, bool ctors) noexcept {
    loader_guard guard;
    module m{};
    uint32_t used = 0;
    if (auto e = place_module(image, arena, used, m); e != error::OK) return loader::unexpected(e);
    if (auto e = apply_relocs(m, resolve);            e != error::OK) return loader::unexpected(e);
    if (auto e = register_unwind(&m, 1, arena, used, m.code_run, true); e != error::OK)
        return loader::unexpected(e);
    m.used = used;   // the real end: alignment padding and the sorted .ARM.exidx table included
    scl_cache_clean_invalidate(arena.data(), used);
    if (ctors) run_ctors(m);
    return m;
}
}  // namespace

loader::result<module> load_split_no_init(std::span<const std::byte> image, area code, area data,
                                          loader::symbol_source resolve) noexcept {
    loader_guard guard;
    module m{};
    uint32_t cu = 0, du = 0;
    if (auto e = place_split(image, code, cu, data, du, true, m); e != error::OK)
        return loader::unexpected(e);
    if (auto e = apply_relocs(m, resolve); e != error::OK) return loader::unexpected(e);
    const bool in_place = m.code_delta == 0;
    if (auto e = register_unwind(&m, 1, code.buf, cu, m.code_run, in_place); e != error::OK)
        return loader::unexpected(e);
    m.used      = cu;   // the code area's real end (padding and the exidx table included)
    m.data_used = du;
    scl_cache_clean_invalidate(code.buf.data(), cu);
    if (du) scl_cache_clean_invalidate(data.buf.data(), du);
    return m;
}

loader::result<module> load(std::span<const std::byte> image, std::span<std::byte> arena,
                            loader::symbol_source resolve) noexcept {
    return load_impl(image, arena, resolve, true);
}

loader::result<module> load_no_init(std::span<const std::byte> image, std::span<std::byte> arena,
                                    loader::symbol_source resolve) noexcept {
    return load_impl(image, arena, resolve, false);
}

std::uint32_t section_ranges(const module& m, std::uint32_t sh_type,
                             section_range* out, std::uint32_t max) noexcept {
    if (!m.valid) return 0;
    const elf_view v = view_of(m);
    std::uint32_t n = 0;
    for (uint16_t i = 0; i < m.shnum; ++i) {
        sh_info sh{};
        if (!read_shdr(v, m.shoff, m.shentsize, i, sh)) break;
        if (sh.type != sh_type || m.sec_base[i] == 0) continue;
        if (n < max && out) out[n] = section_range{m.sec_base[i], sh.size};
        ++n;
    }
    return n;
}

loader::result<module_set> load_set(std::span<const std::span<const std::byte>> images,
                                    std::span<std::byte> arena,
                                    loader::symbol_source resolve) noexcept {
    loader_guard guard;
    if (images.size() > MAX_SET) return loader::unexpected(error::OUT_OF_MEMORY);
    module_set set{};
    uint32_t used = 0;
    for (auto img : images) {                              // phase 1: place all
        if (auto e = place_module(img, arena, used, set.mods[set.n]); e != error::OK)
            return loader::unexpected(e);
        ++set.n;
    }
    set_ctx sc{ set.mods, set.n, resolve };                // phase 2: resolve all
    loader::symbol_source ss{ set_resolve, &sc };
    for (int i = 0; i < set.n; ++i)
        if (auto e = apply_relocs(set.mods[i], ss); e != error::OK) return loader::unexpected(e);
    if (auto e = register_unwind(set.mods, set.n, arena, used, addr_of_buf(arena), true); e != error::OK)
        return loader::unexpected(e);
    scl_cache_clean_invalidate(arena.data(), used);
    for (int i = 0; i < set.n; ++i) run_ctors(set.mods[i]); // phase 3: run all ctors
    return set;
}

loader::error load_split_set_no_init(
    std::span<const std::span<const std::byte>> images, area code, area data,
    loader::symbol_source resolve, module_set& set, bool ext_first) noexcept {
    loader_guard guard;
    set = module_set{};
    if (images.empty() || images.size() > MAX_SET) return error::OUT_OF_MEMORY;
    uint32_t cu = 0, du = 0;
    for (auto img : images) {                              // phase 1: place all
        if (auto e = place_split(img, code, cu, data, du, true, set.mods[set.n]); e != error::OK)
            return e;
        ++set.n;
    }
    set_ctx sc{ set.mods, set.n, resolve, ext_first };     // phase 2: resolve all
    loader::symbol_source ss{ set_resolve, &sc };
    for (int i = 0; i < set.n; ++i)
        if (auto e = apply_relocs(set.mods[i], ss); e != error::OK) return e;
    const uint32_t code_run = set.mods[0].code_run;
    const bool in_place = set.mods[0].code_delta == 0;
    if (auto e = register_unwind(set.mods, set.n, code.buf, cu, code_run, in_place); e != error::OK)
        return e;
    for (int i = 0; i < set.n; ++i) { set.mods[i].used = cu; set.mods[i].data_used = du; }
    scl_cache_clean_invalidate(code.buf.data(), cu);
    if (du) scl_cache_clean_invalidate(data.buf.data(), du);
    return error::OK;
}

std::uint32_t sym(const module& m, std::string_view name) noexcept {
    if (!m.valid || m.symtab_idx == 0) return 0;
    const elf_view v = view_of(m);
    sh_info st{}, sb{};
    if (!read_shdr(v, m.shoff, m.shentsize, m.symtab_idx, st) || st.type != SHT_SYMTAB) return 0;
    if (!read_shdr(v, m.shoff, m.shentsize, static_cast<uint16_t>(st.link), sb)) return 0;
    const uint32_t stride = st.entsize >= SYMSZ ? st.entsize : SYMSZ;
    for (uint32_t o = 0; o + SYMSZ <= st.size; o += stride) {
        std::byte se[SYMSZ];
        const uint64_t so = uint64_t(st.offset) + o;
        if (so + SYMSZ > v.size() || !v.read(static_cast<uint32_t>(so), se, SYMSZ)) break;
        const uint16_t shndx = le16p(se + ST_SHNDX);
        if (shndx == SHN_UNDEF || shndx >= m.shnum || m.sec_base[shndx] == 0) continue;
        // Exports only: a static (STB_LOCAL) symbol of one module never
        // answers another module's import of the same name.
        if ((std::to_integer<uint8_t>(se[ST_INFO]) >> 4) == 0) continue;
        if (!name_equals_src(v, sb.offset, sb.size, le32p(se + ST_NAME), name)) continue;
        // Preserve the symbol's own ARM/Thumb bit; do not force Thumb.
        return m.sec_base[shndx] + le32p(se + ST_VALUE);
    }
    return 0;
}

std::uint32_t sym(const module_set& s, std::string_view name) noexcept {
    for (int i = 0; i < s.n; ++i)
        if (std::uint32_t a = sym(s.mods[i], name)) return a;
    return 0;
}


namespace {
// ---- streamed split loads ---------------------------------------------------
inline bool align_add_s(uint32_t& used, uint32_t align, uint32_t sz, uint32_t limit,
                        bool check_limit, uint32_t& out) noexcept {
    const uint32_t a = align ? align : 4u;
    uint64_t u = (a <= 1u) ? used : ((uint64_t(used) + a - 1u) & ~(uint64_t(a) - 1u));
    if (u > 0xffffffffu || uint64_t(sz) > 0xffffffffu - u) return false;
    if (check_limit && (u + sz > limit)) return false;
    out = static_cast<uint32_t>(u);
    used = static_cast<uint32_t>(u + sz);
    return true;
}

error place_one_stream(loader::byte_source* src, uint32_t code_run, uint32_t data_run,
                       uint32_t data_buf_addr, area data, bool copy_data,
                       uint32_t& cu, uint32_t& du, module* m_out,
                       uint32_t& exidx_count) noexcept {
    if (src == nullptr) return error::NOT_ELF;
    const elf_view v{{}, src};
    if (v.size() < 52) return error::NOT_ELF;
    uint16_t machine = 0, shentsize = 0, shnum = 0;
    uint32_t shoff = 0;
    if (auto e = parse_ehdr_src(v, machine, shoff, shentsize, shnum); e != error::OK) return e;
    module temp{};
    module* m = m_out ? m_out : &temp;
    *m = module{};
    m->source     = src;
    m->machine    = machine;
    m->shoff      = shoff;
    m->shentsize  = shentsize;
    m->shnum      = shnum;
    m->code_run   = code_run;
    m->data_run   = data_run;
    m->code_delta = 0;
    m->data_delta = static_cast<int32_t>(data_buf_addr - data_run);
    bool have_symtab = false;
    for (uint16_t i = 0; i < shnum; ++i) {
        sh_info sh{};
        if (!read_shdr(v, shoff, shentsize, i, sh)) return error::BAD_SECTION;
        if (sh.type == SHT_SYMTAB) { m->symtab_idx = i; have_symtab = true; }
        if (!(sh.flags & SHF_ALLOC)) continue;
        if (sh.type != SHT_NOBITS) {
            const uint64_t end = uint64_t(sh.offset) + sh.size;
            if (end > v.size()) return error::BAD_SECTION;
        }
        const bool to_data = (sh.flags & SHF_WRITE) != 0;
        uint32_t& used = to_data ? du : cu;
        uint32_t base_off = 0;
        if (!align_add_s(used, sh.addralign, sh.size, static_cast<uint32_t>(data.buf.size()),
                         to_data && copy_data, base_off))
            return error::OUT_OF_MEMORY;
        if (m_out) {
            m->sec_base[i] = (to_data ? data_run : code_run) + base_off;
            if (to_data) m->in_data |= (std::uint64_t{1} << i);
            if (to_data && copy_data && sh.size != 0) {
                if (sh.type == SHT_NOBITS) {
                    std::memset(data.buf.data() + base_off, 0, sh.size);
                } else if (!v.read(sh.offset, data.buf.data() + base_off, sh.size)) {
                    return error::BAD_SECTION;
                }
            }
        }
        if (!to_data && sh.type == SHT_ARM_EXIDX) exidx_count += sh.size / 8u;
    }
    if (!have_symtab) {
        if (m_out) m->valid = false;
        return error::BAD_SECTION;
    }
    if (m_out) m->valid = true;
    return error::OK;
}

error measure_layout_impl(std::span<loader::byte_source* const> sources,
                          stream_layout& out) noexcept {
    if (sources.empty() || sources.size() > static_cast<std::size_t>(MAX_SET))
        return error::OUT_OF_MEMORY;
    uint32_t cu = 0, du = 0, ex = 0;
    for (loader::byte_source* s : sources) {
        if (auto e = place_one_stream(s, 0, 0, 0, area{}, false, cu, du, nullptr, ex);
            e != error::OK)
            return e;
    }
    const uint64_t off  = (uint64_t(cu) + 7u) & ~uint64_t(7u);
    const uint64_t code = off + uint64_t(ex) * 8u;
    if (off > 0xffffffffu || code > 0xffffffffu) return error::OUT_OF_MEMORY;
    out.code_bytes    = static_cast<uint32_t>(code);
    out.data_bytes    = du;
    out.exidx_entries = ex;
    out.exidx_offset  = static_cast<uint32_t>(off);
    return error::OK;
}

error place_set_stream(std::span<loader::byte_source* const> sources,
                       const stream_options& opt, area data, module_set& out,
                       stream_layout& layout) noexcept {
    out = module_set{};
    if (sources.empty() || sources.size() > static_cast<std::size_t>(MAX_SET))
        return error::OUT_OF_MEMORY;
    uint32_t cu = 0, du = 0, ex = 0;
    const uint32_t data_buf_addr = data.buf.empty() ? 0u : addr_of_buf(data.buf);
    const uint32_t data_run      = data.run ? data.run : data_buf_addr;
    for (loader::byte_source* s : sources) {
        if (auto e = place_one_stream(s, opt.code_run, data_run, data_buf_addr, data, true,
                                      cu, du, &out.mods[out.n], ex);
            e != error::OK)
            return e;
        ++out.n;
    }
    const uint64_t off  = (uint64_t(cu) + 7u) & ~uint64_t(7u);
    const uint64_t code = off + uint64_t(ex) * 8u;
    if (off > 0xffffffffu || code > 0xffffffffu) return error::OUT_OF_MEMORY;
    layout.code_bytes    = static_cast<uint32_t>(code);
    layout.data_bytes    = du;
    layout.exidx_entries = ex;
    layout.exidx_offset  = static_cast<uint32_t>(off);
    for (int i = 0; i < out.n; ++i) {
        out.mods[i].used      = layout.code_bytes;
        out.mods[i].data_used = layout.data_bytes;
    }
    if (out.n == 1) {
        out.mods[0].exidx_base  = ex ? opt.code_run + layout.exidx_offset : 0u;
        out.mods[0].exidx_count = ex;
    }
    return error::OK;
}

error riscv_find_hi20_src(const elf_view& v, uint32_t rel_off, uint32_t rel_sz,
                          uint32_t tbase, uint32_t auipc, sym_env_src& env,
                          uint32_t& hi_out) noexcept {
    for (uint32_t q = 0; q + RELASZ <= rel_sz; q += RELASZ) {
        rel_entry re{};
        if (!read_rel_entry(v, rel_off + q, true, re)) return error::BAD_SECTION;
        if ((re.info & 0xffu) != loader::riscv::R_PCREL_HI20) continue;
        const uint32_t qp = tbase + re.offset;
        if (qp != auipc) continue;
        const uint32_t qs = env.addr_of(re.info >> 8);
        if (!env.ok) return error::SYMBOL_NOT_FOUND;
        hi_out = qs + re.addend - qp;
        return error::OK;
    }
    scl_log_puts("[scl] riscv: PCREL_LO12 without its PCREL_HI20\n");
    return error::BAD_SECTION;
}

inline std::byte* data_ptr_bytes(const module& m, uint32_t P) noexcept {
    return reinterpret_cast<std::byte*>(
        static_cast<std::uintptr_t>(P + static_cast<uint32_t>(m.data_delta)));
}

error apply_data_relocs_stream(module_set& set, loader::symbol_source resolve_set) noexcept {
    for (int k = 0; k < set.n; ++k) {
        module& m = set.mods[k];
        const elf_view v = view_of(m);
        sym_env_src env;
        if (!env.init(m, resolve_set)) return error::BAD_SECTION;
        for (uint16_t i = 0; i < m.shnum; ++i) {
            sh_info rsh{};
            if (!read_shdr(v, m.shoff, m.shentsize, i, rsh)) return error::BAD_SECTION;
            const bool rela = m.machine == EM_RISCV;
            const bool is_rel = rela ? (rsh.type == SHT_RELA) : (rsh.type == SHT_REL);
            if (!is_rel) continue;
            const uint16_t tgt = static_cast<uint16_t>(rsh.info);
            if (tgt >= m.shnum || m.sec_base[tgt] == 0) continue;
            if (((m.in_data >> tgt) & 1u) == 0) continue;
            const uint32_t tbase = m.sec_base[tgt];
            const uint32_t entsz = rela ? RELASZ : RELSZ;
            for (uint32_t o = 0; o + entsz <= rsh.size; o += entsz) {
                rel_entry re{};
                if (!read_rel_entry(v, rsh.offset + o, rela, re)) return error::BAD_SECTION;
                const uint32_t P = tbase + re.offset;
                if (P < m.data_run || P - m.data_run >= m.data_used) return error::BAD_SECTION;
                std::byte* pp = data_ptr_bytes(m, P);
                if (pp == nullptr) return error::BAD_SECTION;
                if (rela) {
                    const uint8_t type = static_cast<uint8_t>(re.info & 0xffu);
                    if (type == loader::riscv::R_ALIGN || type == loader::riscv::R_RELAX) continue;
                    const uint32_t S = env.addr_of(re.info >> 8);
                    if (!env.ok) return error::SYMBOL_NOT_FOUND;
                    loader::riscv::context ctx{S, re.addend, P, 0};
                    if (type == loader::riscv::R_PCREL_LO12_I || type == loader::riscv::R_PCREL_LO12_S) {
                        const uint32_t auipc = S + re.addend;
                        if (auto e = riscv_find_hi20_src(v, rsh.offset, rsh.size, tbase, auipc, env,
                                                         ctx.hi_value);
                            e != error::OK)
                            return e;
                    }
                    if (auto e = loader::riscv::apply(type, pp, ctx); e != error::OK) return e;
                } else {
                    const uint8_t type = static_cast<uint8_t>(re.info & 0xffu);
                    const uint32_t S = env.addr_of(re.info >> 8);
                    if (!env.ok) return error::SYMBOL_NOT_FOUND;
                    std::uint32_t A = 0;
                    if (!loader::arm::decode_addend(type, pp, A))
                        return error::UNSUPPORTED_RELOC;
                    const loader::arm::isa isa =
                        loader::arm::is_thumb_branch(type) ? loader::arm::isa::thumb
                                                           : loader::arm::isa::arm;
                    const loader::arm::context ctx{S, A, P, isa};
                    if (auto e = loader::arm::apply(type, pp, ctx); e != error::OK) return e;
                }
            }
        }
    }
    return error::OK;
}

inline void exidx_get(std::span<const std::byte> buf, uint32_t i, uint32_t& fn, uint32_t& tab) noexcept {
    uint32_t p[2];
    std::memcpy(p, buf.data() + std::size_t(i) * 8u, 8u);
    fn = p[0]; tab = p[1];
}
inline void exidx_set(std::span<std::byte> buf, uint32_t i, uint32_t fn, uint32_t tab) noexcept {
    uint32_t p[2] = {fn, tab};
    std::memcpy(buf.data() + std::size_t(i) * 8u, p, 8u);
}
void exidx_sort(std::span<std::byte> buf, uint32_t n) noexcept {
    if (n < 2) return;
    // heapsort by fn, iterative and in-place
    auto sift = [&](uint32_t root, uint32_t end) {
        while (root * 2u + 1u < end) {
            uint32_t child = root * 2u + 1u;
            uint32_t cf, ct, rf, rt;
            exidx_get(buf, child, cf, ct);
            if (child + 1u < end) {
                uint32_t gf, gt;
                exidx_get(buf, child + 1u, gf, gt);
                if (gf > cf) { child++; cf = gf; ct = gt; }
            }
            exidx_get(buf, root, rf, rt);
            if (rf >= cf) break;
            exidx_set(buf, root, cf, ct);
            exidx_set(buf, child, rf, rt);
            root = child;
        }
    };
    for (uint32_t start = n / 2u; start > 0u; ) {
        --start;
        sift(start, n);
    }
    for (uint32_t end = n; end > 1u; ) {
        --end;
        uint32_t f0, t0, f1, t1;
        exidx_get(buf, 0, f0, t0);
        exidx_get(buf, end, f1, t1);
        exidx_set(buf, end, f0, t0);
        exidx_set(buf, 0, f1, t1);
        sift(0, end);
    }
}

struct hi_cache_t {
    uint32_t site[16]{};
    uint32_t val[16]{};
    uint32_t n{};
    void push(uint32_t s, uint32_t v) noexcept {
        const uint32_t i = n % 16u;
        site[i] = s; val[i] = v;
        if (n < 16u) ++n;
    }
    bool find(uint32_t s, uint32_t& v) const noexcept {
        for (uint32_t i = 0; i < n; ++i)
            if (site[i] == s) { v = val[i]; return true; }
        return false;
    }
};

error stream_code_set(const stream_options& opt, const stream_layout& layout,
                      module_set& set, loader::symbol_source resolve_set,
                      std::uint32_t& exidx_written) noexcept {
    if (opt.sink.write == nullptr) return error::BAD_SECTION;
    if (opt.scratch.size() < 32u) return error::OUT_OF_MEMORY;
    uint32_t chunk = static_cast<uint32_t>((opt.scratch.size() - 8u) & ~std::size_t(7u));
    if (chunk < 8u) return error::OUT_OF_MEMORY;
    std::byte* const scratch = opt.scratch.data();
    uint32_t emitted = 0;
    exidx_written = 0;

    auto emit_bytes = [&](uint32_t rel, const std::byte* p, uint32_t len) -> error {
        if (emitted != rel || rel + len > layout.code_bytes) return error::BAD_SECTION;
        if (len == 0) return error::OK;
        auto e = opt.sink.write(opt.sink.ctx, opt.code_run + rel,
                                std::span<const std::byte>(p, len));
        if (e != error::OK) return e;
        emitted += len;
        return error::OK;
    };
    auto emit_gap = [&](uint32_t to) -> error {
        if (to < emitted) return error::BAD_SECTION;
        if (to == emitted) return error::OK;
        uint32_t left = to - emitted;
        std::memset(scratch, 0, chunk);
        while (left != 0u) {
            const uint32_t n = left < chunk ? left : chunk;
            if (auto e = emit_bytes(emitted, scratch, n); e != error::OK) return e;
            left -= n;
        }
        return error::OK;
    };

    for (int k = 0; k < set.n; ++k) {
        const module& m = set.mods[k];
        const elf_view v = view_of(m);
        sym_env_src env;
        if (!env.init(m, resolve_set)) return error::BAD_SECTION;
        hi_cache_t hic{};
        for (uint16_t i = 0; i < m.shnum; ++i) {
            sh_info tsh{};
            if (!read_shdr(v, m.shoff, m.shentsize, i, tsh)) return error::BAD_SECTION;
            if (!(tsh.flags & SHF_ALLOC) || (tsh.flags & SHF_WRITE)) continue;
            if (tsh.size == 0) continue;
            const uint32_t base = m.sec_base[i];
            if (base < opt.code_run) return error::BAD_SECTION;
            const uint32_t base_rel = base - opt.code_run;
            if (auto e = emit_gap(base_rel); e != error::OK) return e;

            uint32_t rel_off[MAX_SECTIONS]{};
            uint32_t rel_sz[MAX_SECTIONS]{};
            uint32_t rel_cur[MAX_SECTIONS]{};
            uint32_t nrel = 0;
            for (uint16_t j = 0; j < m.shnum && nrel < MAX_SECTIONS; ++j) {
                sh_info rsh{};
                if (!read_shdr(v, m.shoff, m.shentsize, j, rsh)) return error::BAD_SECTION;
                const bool is_rel = (m.machine == EM_RISCV) ? (rsh.type == SHT_RELA)
                                                            : (rsh.type == SHT_REL);
                if (is_rel && rsh.info == i && rsh.size != 0) {
                    rel_off[nrel] = rsh.offset;
                    rel_sz[nrel]  = rsh.size;
                    rel_cur[nrel] = 0;
                    ++nrel;
                }
            }

            const uint32_t size = tsh.size;
            const bool rela = m.machine == EM_RISCV;
            const uint32_t entsz = rela ? RELASZ : RELSZ;
            std::byte carry[8];
            uint32_t carry_len = 0;
            for (uint32_t s = 0; s < size; s += chunk) {
                const uint32_t chunk_end =
                    (uint64_t(s) + chunk < size) ? (s + chunk) : size;
                const uint32_t copy_end = (uint64_t(chunk_end) + 8u < size)
                                              ? (chunk_end + 8u)
                                              : size;
                const uint32_t copy_len = copy_end - s;
                if (tsh.type == SHT_NOBITS) {
                    std::memset(scratch, 0, copy_len);
                } else if (!v.read(tsh.offset + s, scratch, copy_len)) {
                    return error::BAD_SECTION;
                }
                if (carry_len != 0u) std::memcpy(scratch, carry, carry_len);

                for (uint32_t q = 0; q < nrel; ++q) {
                    uint32_t& cur = rel_cur[q];
                    while (cur + entsz <= rel_sz[q]) {
                        rel_entry re{};
                        if (!read_rel_entry(v, rel_off[q] + cur, rela, re))
                            return error::BAD_SECTION;
                        const uint32_t ro = re.offset;
                        if (ro < s) { cur += entsz; continue; }
                        if (ro >= chunk_end) break;
                        const uint32_t P = base + ro;
                        std::byte* const pp = scratch + (ro - s);
                        if (rela) {
                            const uint8_t type = static_cast<uint8_t>(re.info & 0xffu);
                            if (type == loader::riscv::R_ALIGN || type == loader::riscv::R_RELAX) {
                                cur += entsz;
                                continue;
                            }
                            const uint32_t S = env.addr_of(re.info >> 8);
                            if (!env.ok) return error::SYMBOL_NOT_FOUND;
                            loader::riscv::context ctx{S, re.addend, P, 0};
                            if (type == loader::riscv::R_PCREL_HI20) {
                                hic.push(P, S + re.addend - P);
                            } else if (type == loader::riscv::R_PCREL_LO12_I ||
                                       type == loader::riscv::R_PCREL_LO12_S) {
                                const uint32_t auipc = S + re.addend;
                                if (!hic.find(auipc, ctx.hi_value)) {
                                    if (auto e = riscv_find_hi20_src(v, rel_off[q], rel_sz[q],
                                                                     base, auipc, env,
                                                                     ctx.hi_value);
                                        e != error::OK)
                                        return e;
                                }
                            }
                            if (auto e = loader::riscv::apply(type, pp, ctx); e != error::OK)
                                return e;
                        } else {
                            const uint8_t type = static_cast<uint8_t>(re.info & 0xffu);
                            const uint32_t S = env.addr_of(re.info >> 8);
                            if (!env.ok) return error::SYMBOL_NOT_FOUND;
                            std::uint32_t A = 0;
                            if (!loader::arm::decode_addend(type, pp, A))
                                return error::UNSUPPORTED_RELOC;
                            const loader::arm::isa isa =
                                loader::arm::is_thumb_branch(type) ? loader::arm::isa::thumb
                                                                   : loader::arm::isa::arm;
                            const loader::arm::context ctx{S, A, P, isa};
                            if (auto e = loader::arm::apply(type, pp, ctx); e != error::OK)
                                return e;
                        }
                        cur += entsz;
                    }
                }

                if (tsh.type == SHT_ARM_EXIDX) {
                    for (uint32_t o = s; o + 8u <= chunk_end; o += 8u) {
                        const uint32_t w0 = le32p(scratch + (o - s));
                        const uint32_t w1 = le32p(scratch + (o - s) + 4u);
                        uint32_t fn = prel31_target(base + o, w0);
                        uint32_t tab = w1;
                        if (tab != 1u && !(tab & 0x80000000u))
                            tab = prel31_target(base + o + 4u, tab);
                        if (uint64_t(exidx_written) + 1u > opt.exidx.size() / 8u)
                            return error::OUT_OF_MEMORY;
                        exidx_set(opt.exidx, exidx_written, fn, tab);
                        ++exidx_written;
                    }
                }

                const uint32_t next_carry =
                    (chunk_end < size) ? ((size - chunk_end < 8u) ? (size - chunk_end) : 8u) : 0u;
                if (next_carry != 0u)
                    std::memcpy(carry, scratch + (chunk_end - s), next_carry);
                carry_len = next_carry;

                if (auto e = emit_bytes(base_rel + s, scratch, chunk_end - s); e != error::OK)
                    return e;
            }
        }
    }

    if (auto e = emit_gap(layout.exidx_offset); e != error::OK) return e;
    if (exidx_written != layout.exidx_entries) return error::BAD_SECTION;
    if (exidx_written != 0u) {
        exidx_sort(opt.exidx, exidx_written);
        const uint32_t trun = opt.code_run + layout.exidx_offset;
        for (uint32_t i = 0; i < exidx_written; ++i) {
            uint32_t fn = 0, tab = 0;
            exidx_get(opt.exidx, i, fn, tab);
            const uint32_t at = trun + i * 8u;
            const uint32_t fen = (fn - at) & 0x7fffffffu;
            const uint32_t ten =
                (tab != 1u && !(tab & 0x80000000u)) ? ((tab - (at + 4u)) & 0x7fffffffu) : tab;
            exidx_set(opt.exidx, i, fen, ten);
        }
        uint32_t off = 0;
        const uint32_t total = exidx_written * 8u;
        while (off < total) {
            const uint32_t n = (total - off < chunk) ? (total - off) : chunk;
            if (auto e = emit_bytes(layout.exidx_offset + off, opt.exidx.data() + off, n);
                e != error::OK)
                return e;
            off += n;
        }
    }
    if (emitted != layout.code_bytes) return error::BAD_SECTION;
    return error::OK;
}

}  // namespace

loader::error measure_split_set_no_init(
    std::span<loader::byte_source* const> sources, stream_layout& out) noexcept {
    out = stream_layout{};
    return measure_layout_impl(sources, out);
}

loader::error load_split_set_stream_no_init(
    std::span<loader::byte_source* const> sources, const stream_options& opt,
    area data, loader::symbol_source resolve, module_set& out,
    bool ext_first) noexcept {
    loader_guard guard;
    out = module_set{};
    if (sources.empty() || sources.size() > static_cast<std::size_t>(MAX_SET))
        return error::OUT_OF_MEMORY;
    stream_layout layout{};
    if (auto e = place_set_stream(sources, opt, data, out, layout); e != error::OK) return e;
    if (opt.exidx.size() / 8u < layout.exidx_entries) return error::OUT_OF_MEMORY;
    if (opt.scratch.size() < 32u || opt.sink.write == nullptr) return error::OUT_OF_MEMORY;
    set_ctx sc{out.mods, out.n, resolve, ext_first};
    loader::symbol_source ss{set_resolve, &sc};
    if (auto e = apply_data_relocs_stream(out, ss); e != error::OK) return e;
    uint32_t exd = 0;
    if (auto e = stream_code_set(opt, layout, out, ss, exd); e != error::OK) return e;
    if (exd != layout.exidx_entries) return error::BAD_SECTION;
    if (out.n == 1) {
        out.mods[0].exidx_base  = layout.exidx_entries ? opt.code_run + layout.exidx_offset : 0u;
        out.mods[0].exidx_count = layout.exidx_entries;
    }
    if (layout.data_bytes != 0u && !data.buf.empty())
        scl_cache_clean_invalidate(data.buf.data(), layout.data_bytes);
    return error::OK;
}

}  // namespace reloc
