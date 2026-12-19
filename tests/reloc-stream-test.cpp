// Host test: streamed split loader output must match the RAM split-set loader.
#include "reloc/reloc-loader.hpp"
#include "loader/byte-source.hpp"
#include "loader/sources/memory-byte-source.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sys/mman.h>
#include <string>
#include <vector>

extern "C" {
void scl_loader_lock(void) {}
void scl_loader_unlock(void) {}
void scl_log_puts(const char* s) { std::fputs(s, stderr); }
void scl_log_putc(char c) { std::fputc(c, stderr); }
void scl_cache_clean_invalidate(const void*, size_t) {}
void dl_exidx_register(uint32_t, uint32_t, uint32_t, int) {}
void dl_exidx_unregister(uint32_t) {}
}

struct sink_ctx {
    std::vector<std::byte> bytes;
    uint32_t run = 0;
};

static loader::error sink_write(void* c, uint32_t run, std::span<const std::byte> b) noexcept {
    auto* s = static_cast<sink_ctx*>(c);
    if (s->bytes.size() == 0 && run != s->run) return loader::error::BAD_SECTION;
    s->bytes.insert(s->bytes.end(), b.begin(), b.end());
    return loader::error::OK;
}

static loader::result<uint32_t> any_resolve(void*, std::string_view) noexcept {
    return 0x20000000u;
}

static std::vector<std::byte> slurp(const char* path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { std::fprintf(stderr, "cannot read %s\n", path); std::exit(2); }
    f.seekg(0, std::ios::end);
    auto n = static_cast<size_t>(f.tellg());
    f.seekg(0, std::ios::beg);
    std::vector<std::byte> v(n);
    if (n) f.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(n));
    return v;
}

static bool run_case(const char* name, const std::vector<const char*>& paths,
                     size_t scratch_size) {
    std::vector<std::vector<std::byte>> files;
    std::vector<loader::memory_byte_source> mem_sources;
    std::vector<loader::byte_source*> sources;
    std::vector<std::span<const std::byte>> spans;
    files.reserve(paths.size());
    mem_sources.reserve(paths.size());
    sources.reserve(paths.size());
    spans.reserve(paths.size());
    for (const char* path : paths) {
        files.push_back(slurp(path));
        spans.emplace_back(files.back().data(), files.back().size());
    }
    // old image-span loader: the ET_REL reloc loader is 32-bit, so map the
    // arenas at their run addresses on the host too.
    constexpr uint32_t kCodeRun = 0x10000000u;
    constexpr uint32_t kDataRun = 0x20200000u;
    constexpr size_t kCodeCap = 8u * 1024u * 1024u;
    constexpr size_t kDataCap = 2u * 1024u * 1024u;
    void* const code_map = mmap(reinterpret_cast<void*>(uintptr_t(kCodeRun)), kCodeCap,
                                PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    void* const data_map = mmap(reinterpret_cast<void*>(uintptr_t(kDataRun)), kDataCap,
                                PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (code_map == MAP_FAILED || data_map == MAP_FAILED) {
        std::fprintf(stderr, "mmap fixed arenas failed\n");
        return false;
    }
    std::memset(code_map, 0x00, kCodeCap);
    std::memset(data_map, 0x00, kDataCap);
    std::span<std::byte> code_span(static_cast<std::byte*>(code_map), kCodeCap);
    std::span<std::byte> data_span(static_cast<std::byte*>(data_map), kDataCap);
    reloc::module_set old_set{};
    loader::symbol_source rs{any_resolve, nullptr};
    auto oe = reloc::load_split_set_no_init(
        spans, reloc::area{code_span, 0}, reloc::area{data_span, 0}, rs, old_set, true);
    if (oe != loader::error::OK) {
        std::fprintf(stderr, "%s: old loader error %d\n", name, static_cast<int>(oe));
        return false;
    }

    // stream loader
    for (auto& f : files) {
        mem_sources.emplace_back(std::span<const std::byte>(f.data(), f.size()));
        sources.push_back(&mem_sources.back());
    }
    reloc::stream_layout layout{};
    auto me = reloc::measure_split_set_no_init(
        std::span<loader::byte_source* const>(sources.data(), sources.size()), layout);
    if (me != loader::error::OK) {
        std::fprintf(stderr, "%s: measure error %d\n", name, static_cast<int>(me));
        return false;
    }
    if (layout.code_bytes != old_set.mods[0].used || layout.data_bytes != old_set.mods[0].data_used) {
        std::fprintf(stderr, "%s: measure mismatch code %u/%u data %u/%u\n", name,
                     layout.code_bytes, old_set.mods[0].used, layout.data_bytes,
                     old_set.mods[0].data_used);
        return false;
    }
    std::vector<std::byte> old_code(static_cast<const std::byte*>(code_map),
                                    static_cast<const std::byte*>(code_map) + old_set.mods[0].used);
    std::vector<std::byte> old_data(static_cast<const std::byte*>(data_map),
                                    static_cast<const std::byte*>(data_map) + old_set.mods[0].data_used);
    std::memset(code_map, 0x00, kCodeCap);
    std::memset(data_map, 0x00, kDataCap);
    std::vector<std::byte> scratch(scratch_size);
    std::vector<std::byte> exidx(static_cast<size_t>(layout.exidx_entries) * 8u);
    sink_ctx sc{};
    sc.run = kCodeRun;
    reloc::stream_options opt{};
    opt.code_run = kCodeRun;
    opt.sink = reloc::stream_sink{sink_write, &sc};
    opt.scratch = std::span<std::byte>(scratch.data(), scratch.size());
    opt.exidx = std::span<std::byte>(exidx.data(), exidx.size());
    reloc::module_set new_set{};
    auto le = reloc::load_split_set_stream_no_init(
        std::span<loader::byte_source* const>(sources.data(), sources.size()), opt,
        reloc::area{data_span, 0}, rs, new_set, true);
    if (le != loader::error::OK) {
        std::fprintf(stderr, "%s: stream error %d\n", name, static_cast<int>(le));
        return false;
    }
    bool ok = true;
    if (sc.bytes.size() != layout.code_bytes) {
        std::fprintf(stderr, "%s: code length %zu != %u\n", name, sc.bytes.size(), layout.code_bytes);
        ok = false;
    } else if (std::memcmp(sc.bytes.data(), old_code.data(), layout.code_bytes) != 0) {
        for (uint32_t i = 0; i < layout.code_bytes; ++i)
            if (sc.bytes[i] != old_code[i]) {
                std::fprintf(stderr, "%s: code differs at 0x%x (old %02x new %02x)\n", name, i,
                             unsigned(old_code[i]), unsigned(sc.bytes[i]));
                break;
            }
        ok = false;
    }
    if (layout.data_bytes && std::memcmp(data_map, old_data.data(), layout.data_bytes) != 0) {
        for (uint32_t i = 0; i < layout.data_bytes; ++i)
            if (static_cast<const std::byte*>(data_map)[i] != old_data[i]) {
                std::fprintf(stderr, "%s: data differs at 0x%x\n", name, i);
                break;
            }
        ok = false;
    }
    for (int i = 0; i < old_set.n; ++i) {
        auto& a = old_set.mods[i];
        auto& b = new_set.mods[i];
        if (a.used != b.used || a.data_used != b.data_used || a.code_run != b.code_run ||
            a.data_run != b.data_run || a.machine != b.machine) {
            std::fprintf(stderr, "%s: module %d metadata differs\n", name, i);
            ok = false;
        }
        for (int s = 0; s < reloc::MAX_SECTIONS; ++s)
            if (a.sec_base[s] != b.sec_base[s]) {
                std::fprintf(stderr, "%s: module %d sec_base[%d] differs\n", name, i, s);
                ok = false;
                break;
            }
    }
    if (ok)
        std::printf("[PASS] %s: %s (code %u, data %u, exidx %u, scratch %zu)\n", name, paths[0],
                    layout.code_bytes, layout.data_bytes, layout.exidx_entries, scratch_size);
    return ok;
}

int main(int argc, char** argv) {
    bool ok = true;
    std::string name;
    std::vector<const char*> paths;
    auto flush = [&]() {
        if (name.empty()) return;
        for (size_t sz : {size_t(64), size_t(512), size_t(4120)}) {
            if (!run_case(name.c_str(), paths, sz)) ok = false;
        }
        name.clear(); paths.clear();
    };
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--") == 0) {
            flush();
        } else if (name.empty()) {
            name = argv[i];
        } else {
            paths.push_back(argv[i]);
        }
    }
    flush();
    return ok ? 0 : 1;
}
