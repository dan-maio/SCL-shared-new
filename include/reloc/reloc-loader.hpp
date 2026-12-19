/**
 * @file reloc-loader.hpp
 * @brief scl::reloc — loader for ELF32 **relocatable** (ET_REL) modules.
 *
 * A companion to the ET_DYN loaders (scl::dynamic-nolib / dynamic-newlib /
 * static). Where those consume `-fPIC -shared` objects with a GOT/PLT and
 * dynamic relocations, this consumes `-mlong-calls -fno-pic -r` objects — plain
 * relocatable `.o`s (like a Linux kernel module):
 *
 *   - No GOT, no PLT, no `_DYNAMIC`. Section headers + `.symtab`/`.strtab`.
 *   - `-fno-pic` => the module runs at fixed absolute addresses; every external
 *     reference is an **R_ARM_ABS32** literal (`ldr rN,=target ; blx rN`), so no
 *     `r10`/trampoline and no >BL-range problem (that is what `-mlong-calls`
 *     buys). A handful of same-module calls are **R_ARM_THM_CALL**.
 *
 * The loader: places every SHF_ALLOC section in a caller-supplied RAM arena,
 * resolves `.symtab` (defined => section_base + st_value; UND => the resolver),
 * applies R_ARM_ABS32 / R_ARM_TARGET1 / R_ARM_REL32 / R_ARM_THM_CALL, then runs
 * `.init_array`. Exported symbols are then callable as plain function pointers.
 */
#ifndef RELOC_RELOC_LOADER_HPP
#define RELOC_RELOC_LOADER_HPP

#include "loader/byte-source.hpp"
#include "loader/error.hpp"
#include "loader/reloc-applier.hpp"   // loader::symbol_source
#include <cstdint>
#include <span>
#include <string_view>

namespace reloc {

/// Fixed cap on section-header count (freestanding: no heap for the base table).
inline constexpr int MAX_SECTIONS = 64;
/// Fixed cap on modules linked together by load_set().
inline constexpr int MAX_SET = 16;

/**
 * @brief A loaded ET_REL module. Its SHF_ALLOC sections live in @ref arena;
 *        `sec_base[i]` is the runtime address of section @c i (0 if unallocated).
 *        Keeps the original @ref image (or, for a streamed load, @ref source)
 *        so exported symbols and section ranges can be read on demand.
 */
struct module {
    std::span<std::byte>       arena{};       ///< RAM the sections were placed in.
    std::span<const std::byte> image{};       ///< Original ET_REL file bytes.
    const loader::byte_source* source{};      ///< ET_REL source for streamed loads (image empty).
    std::uint32_t sec_base[MAX_SECTIONS]{};   ///< Runtime base per section index.
    std::uint32_t used{};                     ///< Bytes of @ref arena consumed.
    std::uint16_t shnum{};                    ///< Section-header count.
    std::uint32_t shoff{};                    ///< Section-header table offset.
    std::uint16_t shentsize{};                ///< Section-header entry size.
    std::uint16_t symtab_idx{};               ///< Section index of `.symtab`.
    std::uint16_t machine{};                  ///< e_machine: 40 = ARM, 243 = RISC-V.
    // Split loads (load_split_no_init); for a single-arena load: data = code.
    std::uint32_t code_run{};                 ///< Run address of the code area.
    std::uint32_t data_run{};                 ///< Run address of the data area.
    std::uint32_t data_used{};                ///< Bytes of the data area consumed.
    std::int32_t  code_delta{};               ///< write address - run address (code).
    std::int32_t  data_delta{};               ///< write address - run address (data).
    std::uint64_t in_data{};                  ///< Bit i: section i is in the data area.
    std::uint32_t exidx_base{};               ///< Sorted .ARM.exidx table (run address), or 0.
    std::uint32_t exidx_count{};              ///< Its entries (8 bytes each).
    bool valid{false};

    explicit operator bool() const noexcept { return valid; }
};

/**
 * @brief Load an ET_REL @p image into @p arena, resolving undefined symbols via
 *        @p resolve. Applies relocations and runs `.init_array`.
 * @return The loaded @ref module, or an error (BAD_SECTION / UNSUPPORTED_RELOC /
 *         OUT_OF_MEMORY / NOT_ELF / NOT_ARM32).
 */
loader::result<module> load(std::span<const std::byte> image,
                            std::span<std::byte>       arena,
                            loader::symbol_source      resolve) noexcept;

/**
 * @brief Like load(), but does **not** run `.init_array`.
 *
 * For a caller that must run the constructors itself, in another context:
 * the thread that will own the module (so what the constructors allocate
 * belongs to it), or another core (code of another ISA). Get the arrays
 * with section_ranges() and call their entries in order.
 */
loader::result<module> load_no_init(std::span<const std::byte> image,
                                    std::span<std::byte>       arena,
                                    loader::symbol_source      resolve) noexcept;

/**
 * @brief One area of a split load: @p buf is where the bytes are written,
 *        @p run the address they will run at (0: the address of @p buf).
 *
 * They differ when the code is linked for memory that cannot be written in
 * place (flash): it is loaded into a RAM buffer, then copied there.
 */
struct area {
    std::span<std::byte> buf{};
    std::uint32_t        run{0};
};

/**
 * @brief Like load_no_init(), but the sections go to two areas: those that
 *        are not writable (code, constants, `.ARM.exidx`, `.ARM.extab`) to
 *        @p code, the writable ones (`.data`, `.bss`, `.init_array`,
 *        `.fini_array`) to @p data. The sorted `.ARM.exidx` table is built
 *        at the end of @p code.
 *
 * Every address the loader computes (symbols, relocations, section_ranges(),
 * sym(), the exidx table) is a run address. The table is registered with the
 * unwinder (for the code area's run range) only when @p code is written in
 * place (`run` 0 or equal to `buf`); else the caller registers
 * `exidx_base` / `exidx_count` once the code is at its run address.
 * `used` is the code area's consumption, `data_used` the data area's.
 */
loader::result<module> load_split_no_init(std::span<const std::byte> image,
                                          area code, area data,
                                          loader::symbol_source resolve) noexcept;

/// One loaded section: runtime address and size in bytes.
struct section_range {
    std::uint32_t base{};
    std::uint32_t size{};
};

inline constexpr std::uint32_t SHT_INIT_ARRAY_TYPE = 14;   ///< `.init_array`
inline constexpr std::uint32_t SHT_FINI_ARRAY_TYPE = 15;   ///< `.fini_array`

/**
 * @brief The loaded sections of ELF type @p sh_type (e.g. SHT_INIT_ARRAY_TYPE),
 *        in section-header order. Reads the section headers from @p m.image or
 *        @p m.source, which must still be valid.
 * @return How many there are; at most @p max are written to @p out.
 */
std::uint32_t section_ranges(const module& m, std::uint32_t sh_type,
                             section_range* out, std::uint32_t max) noexcept;

/// @brief Runtime address of an exported (defined, non-UND) symbol, or 0.
std::uint32_t sym(const module& m, std::string_view name) noexcept;

/**
 * @brief A group of ET_REL modules linked together (@ref load_set). Needed when
 *        the modules have mutual/cyclic imports: single-module @ref load cannot
 *        resolve a reference to a symbol in a not-yet-loaded module.
 */
struct module_set {
    module mods[MAX_SET]{};
    int    n{0};
    explicit operator bool() const noexcept { return n > 0; }
};

/**
 * @brief Load a SET of ET_REL modules together, resolving cross-module symbols.
 *
 * Two phases, so mutual/cyclic dependencies work (unlike single @ref load):
 *   1. **place** every module's SHF_ALLOC sections in @p arena (contiguous) —
 *      now every symbol in every module has an address;
 *   2. **resolve** each module's relocations against the whole set first, then
 *      @p resolve (main) for anything no module defines; then run all ctors.
 * @return The @ref module_set, or an error.
 */
loader::result<module_set> load_set(std::span<const std::span<const std::byte>> images,
                                    std::span<std::byte>                        arena,
                                    loader::symbol_source                       resolve) noexcept;

/// @brief Runtime address of an exported symbol searched across all modules, or 0.
std::uint32_t sym(const module_set& s, std::string_view name) noexcept;

/// load_set() in two areas, without constructors: like load_split_no_init()
/// for a group of modules that may import each other (cycles too). Their
/// code is packed into @p code and their writable sections into @p data,
/// in @p images order; imports resolve to the group's own exports first,
/// then to @p resolve. One sorted `.ARM.exidx` table for the whole group is
/// put at the end of the code area (registered at @p code's run address).
/// The caller runs the constructors (section_ranges()). In each module,
/// `used` is the code area's end and `data_used` the data area's. The set
/// is written to @p out (it is large: a caller may keep it off its stack).
/// @p ext_first: an import goes to @p resolve first, then to the group's
/// modules (in @p images order): what the caller gives wins over a module
/// that happens to define the same name.
loader::error load_split_set_no_init(
    std::span<const std::span<const std::byte>> images, area code, area data,
    loader::symbol_source resolve, module_set& out, bool ext_first = false) noexcept;


/**
 * @brief Sink for a streamed load: receives the final code bytes in ascending
 *        run-address order, starting at the `code_run` given in stream_options.
 *        @p run is the address of `bytes[0]`; consecutive calls are contiguous.
 *        The callback must copy the bytes before returning (they live in the
 *        caller's scratch buffer). It may return an error to abort the load.
 */
struct stream_sink {
    loader::error (*write)(void* ctx, std::uint32_t run,
                           std::span<const std::byte> bytes) noexcept = nullptr;
    void* ctx = nullptr;
};

/// Exact layout of a split module set, computed without copying any section.
struct stream_layout {
    std::uint32_t code_bytes{};    ///< Packed code sections + sorted .ARM.exidx table.
    std::uint32_t data_bytes{};    ///< Packed writable sections.
    std::uint32_t exidx_entries{}; ///< .ARM.exidx entries in the sorted table.
    std::uint32_t exidx_offset{};  ///< Table offset from code_run (after code sections).
};

/// Options for load_split_set_stream_no_init().
struct stream_options {
    std::uint32_t        code_run{}; ///< Final run address of the code arena.
    stream_sink          sink{};     ///< Receives relocated code, chunk by chunk.
    std::span<std::byte> scratch{};  ///< Chunk workspace (at least 32 bytes; larger = fewer writes).
    std::span<std::byte> exidx{};    ///< Scratch for sorted .ARM.exidx entries (>= entries * 8 bytes, 4-byte aligned).
};

/**
 * @brief Measure a set of ET_REL sources for a split/streamed load: the exact
 *        code and data bytes and .ARM.exidx entry count, without copying or
 *        relocating any section. The sources are `loader::byte_source`s (for
 *        example memory_byte_source over flash or an on-card file source).
 * @return error::OK, or NOT_ELF / NOT_ARM32 / BAD_SECTION / OUT_OF_MEMORY.
 */
loader::error measure_split_set_no_init(
    std::span<loader::byte_source* const> sources, stream_layout& out) noexcept;

/**
 * @brief Stream a set of ET_REL modules into a final code range and a RAM data
 *        area, without ever holding the whole code image in RAM. The layout is
 *        the same as load_split_set_no_init(): non-writable sections packed in
 *        sources order at @p code_run, the sorted `.ARM.exidx` table at the end;
 *        writable sections packed/relocated in @p data. Code is filled and
 *        relocated one scratch-sized chunk at a time and handed to the sink in
 *        ascending run-address order (so it can be programmed directly into a
 *        flash extent). The caller registers the unwind table (`m.exidx_base` /
 *        `m.exidx_count`) once the code is in place; this function does not.
 *        Imports resolve to the group first, then to @p resolve (or @p resolve
 *        first when @p ext_first). The caller runs constructors (section_ranges).
 */
loader::error load_split_set_stream_no_init(
    std::span<loader::byte_source* const> sources, const stream_options& opt,
    area data, loader::symbol_source resolve, module_set& out,
    bool ext_first = false) noexcept;

}  // namespace reloc

#endif  // RELOC_RELOC_LOADER_HPP
