// The function names of a report's frames, from the symbol tables of Mach-O, ELF and PDB files (manual 04, "Reading a report").
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <type_traits>
#include <utility>
#if __has_include(<cxxabi.h>)
#include <cxxabi.h>
#endif

#include "process_stacks.hpp"
#include "jage/platform/crash_view.hpp"
#include "jage/platform/file.hpp"

namespace jage::platform {
namespace {

using Bytes = std::span<const std::uint8_t>;

constexpr std::size_t kSearchedFiles = 20000;
constexpr int kSearchedDepth = 8;
constexpr std::size_t kNameBytes = 200;

// One frame's address in its module, and the nearest function at or before it.
struct Wanted {
    std::size_t frame = 0;
    std::uint64_t offset = 0, start = 0;
    bool found = false;
    std::string name;

    void offer(std::uint64_t at, std::string_view called) {
        if (at > offset || called.empty() || (found && at <= start)) return;
        found = true;
        start = at;
        name = called;
    }
};

template <class T>
bool get(Bytes b, std::uint64_t at, T& out) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (at > b.size() || b.size() - at < sizeof(T)) return false;
    std::memcpy(&out, b.data() + at, sizeof(T));
    return true;
}
template <class T>
T value(Bytes b, std::uint64_t at) {
    T out{};
    (void)get(b, at, out);
    return out;
}
Bytes part(Bytes b, std::uint64_t at, std::uint64_t size) {
    if (at > b.size() || size > b.size() - at) return {};
    return b.subspan(static_cast<std::size_t>(at), static_cast<std::size_t>(size));
}
// up to its end mark; empty without one
std::string_view text(Bytes b, std::uint64_t at) {
    if (at >= b.size()) return {};
    const auto* s = reinterpret_cast<const char*>(b.data() + at);
    const void* end = std::memchr(s, 0, static_cast<std::size_t>(std::min<std::uint64_t>(b.size() - at, 65536)));
    return end == nullptr ? std::string_view() : std::string_view(s, static_cast<std::size_t>(static_cast<const char*>(end) - s));
}
std::string hex(Bytes b) {
    std::string out;
    for (const std::uint8_t v : b) for (const int shift : {4, 0}) out += "0123456789abcdef"[v >> shift & 15];
    return out;
}

struct MachO {
    std::string id;
    std::uint64_t base = 0;
    Bytes symbols, strings;

    bool open(Bytes b) {
        if (value<std::uint32_t>(b, 0) != 0xFEEDFACF) return false;
        const std::uint32_t commands = value<std::uint32_t>(b, 16);
        std::uint64_t at = 32;
        for (std::uint32_t i = 0; i < commands; ++i) {
            const std::uint32_t kind = value<std::uint32_t>(b, at), size = value<std::uint32_t>(b, at + 4);
            if (size < 8 || size > b.size() || at > b.size() - size) break;
            if (kind == 0x1B && size >= 24) id = hex(b.subspan(static_cast<std::size_t>(at) + 8, 16));
            if (kind == 0x19 && size >= 72 && text(b, at + 8) == "__TEXT") base = value<std::uint64_t>(b, at + 24);
            if (kind == 0x2 && size >= 24) {
                symbols = part(b, value<std::uint32_t>(b, at + 8), std::uint64_t{value<std::uint32_t>(b, at + 12)} * 16);
                strings = part(b, value<std::uint32_t>(b, at + 16), value<std::uint32_t>(b, at + 20));
            }
            at += size;
        }
        return !id.empty();
    }
    void name(std::vector<Wanted>& wanted) const {
        for (std::size_t at = 0; at + 16 <= symbols.size(); at += 16) {
            const std::uint8_t type = value<std::uint8_t>(symbols, at + 4);
            const std::uint64_t address = value<std::uint64_t>(symbols, at + 8);
            // a debugger's own entry, or none of a section
            if ((type & 0xE0) != 0 || (type & 0x0E) != 0x0E || address < base) continue;
            for (Wanted& w : wanted) {
                if (address - base > w.offset || (w.found && address - base <= w.start)) continue;
                std::string_view called = text(strings, value<std::uint32_t>(symbols, at));
                if (called.starts_with('_')) called.remove_prefix(1);
                if (!called.starts_with("ltmp") && !called.starts_with("GCC_except_table")) w.offer(address - base, called);
            }
        }
    }
};

struct Elf {
    std::string id;
    std::uint64_t base = UINT64_MAX;
    std::vector<std::pair<Bytes, Bytes>> tables;  // symbols and their strings

    std::size_t notes_left = 4096;  // of the whole file: every section of a made-up one may name the same large area
    void notes(Bytes b) {
        for (std::uint64_t at = 0; id.empty() && at + 12 <= b.size() && notes_left != 0; --notes_left) {
            const std::uint64_t name = (std::uint64_t{value<std::uint32_t>(b, at)} + 3) / 4 * 4, size = value<std::uint32_t>(b, at + 4);
            if (value<std::uint32_t>(b, at + 8) == 3 && value<std::uint32_t>(b, at + 12) == 0x00554E47) id = hex(part(b, at + 12 + name, std::min<std::uint64_t>(size, 20)));
            at += 12 + name + (size + 3) / 4 * 4;
        }
    }
    bool open(Bytes b) {
        if (value<std::uint32_t>(b, 0) != 0x464C457F || value<std::uint8_t>(b, 4) != 2 || value<std::uint8_t>(b, 5) != 1) return false;
        const std::uint64_t sections = value<std::uint64_t>(b, 40), segments = value<std::uint64_t>(b, 32);
        const auto section = [&](std::uint64_t i) { return part(b, sections + i * 64, 64); };
        const auto content = [&](Bytes s) { return part(b, value<std::uint64_t>(s, 24), value<std::uint64_t>(s, 32)); };
        const std::uint16_t count = value<std::uint16_t>(b, 60);
        // a file of symbols alone keeps its notes as a section, and the size of its segments is none there
        for (std::uint64_t i = 0; i < count; ++i) {
            const Bytes s = section(i);
            const std::uint32_t kind = value<std::uint32_t>(s, 4);
            if (kind == 7) notes(content(s));
            if ((kind == 2 || kind == 11) && tables.size() < 2) tables.emplace_back(content(s), content(section(value<std::uint32_t>(s, 40))));
        }
        for (std::uint64_t i = 0; i < value<std::uint16_t>(b, 56); ++i) {
            const Bytes s = part(b, segments + i * 56, 56);
            const std::uint32_t kind = value<std::uint32_t>(s, 0);
            if (kind == 1) base = std::min(base, value<std::uint64_t>(s, 16) & ~std::uint64_t{4095});
            if (kind == 4) notes(part(b, value<std::uint64_t>(s, 8), value<std::uint64_t>(s, 32)));
        }
        return !id.empty() && base != UINT64_MAX;
    }
    void name(std::vector<Wanted>& wanted) const {
        for (const auto& [symbols, strings] : tables)
            for (std::size_t at = 0; at + 24 <= symbols.size(); at += 24) {
                const std::uint8_t kind = value<std::uint8_t>(symbols, at + 4) & 15;
                const std::uint64_t address = value<std::uint64_t>(symbols, at + 8), size = value<std::uint64_t>(symbols, at + 16);
                if ((kind != 2 && kind != 10) || value<std::uint16_t>(symbols, at + 6) == 0 || address < base) continue;
                for (Wanted& w : wanted)
                    if (address - base <= w.offset && (size == 0 || w.offset - (address - base) < size)) w.offer(address - base, text(strings, value<std::uint32_t>(symbols, at)));
            }
    }
};

struct Pdb {
    std::string id;
    Bytes file;
    std::uint32_t block = 0;
    std::vector<std::uint32_t> directory;                     // as the file has it
    std::vector<std::pair<std::uint32_t, std::size_t>> streams;  // size, and where its blocks start in `directory`

    // `size` bytes that lie in the blocks `blocks` names
    template <class Next>
    std::vector<std::uint8_t> gather(std::uint64_t size, Next&& blocks) const {
        std::vector<std::uint8_t> out;
        if (size > file.size()) return out;
        out.reserve(static_cast<std::size_t>(size));
        for (std::uint64_t i = 0; out.size() < size; ++i) {
            const Bytes b = part(file, std::uint64_t{blocks(i)} * block, std::min<std::uint64_t>(block, size - out.size()));
            if (b.empty()) return {};
            out.insert(out.end(), b.begin(), b.end());
        }
        return out;
    }
    std::vector<std::uint8_t> stream(std::uint32_t i) const {
        if (i >= streams.size()) return {};
        return gather(streams[i].first, [&](std::uint64_t k) { const std::uint64_t at = streams[i].second + k; return at < directory.size() ? directory[static_cast<std::size_t>(at)] : UINT32_MAX; });
    }
    bool open(Bytes b) {
        constexpr std::string_view magic("Microsoft C/C++ MSF 7.00\r\n\x1A" "DS\0\0\0", 32);
        if (b.size() < 56 || std::memcmp(b.data(), magic.data(), magic.size()) != 0) return false;
        file = b;
        block = value<std::uint32_t>(b, 32);
        if (block < 512 || block > 65536 || (block & (block - 1)) != 0) return false;
        const std::uint64_t map = std::uint64_t{value<std::uint32_t>(b, 52)} * block;
        const std::vector<std::uint8_t> bytes = gather(value<std::uint32_t>(b, 44), [&](std::uint64_t i) { std::uint32_t at = UINT32_MAX; (void)get(b, map + i * 4, at); return at; });
        directory.resize(bytes.size() / 4);
        if (directory.empty()) return false;
        std::memcpy(directory.data(), bytes.data(), directory.size() * 4);
        const std::size_t count = directory[0];
        if (count >= directory.size()) return false;
        std::size_t at = 1 + count;
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint32_t size = directory[1 + i] == UINT32_MAX ? 0 : directory[1 + i];
            streams.emplace_back(size, at);
            at += (std::uint64_t{size} + block - 1) / block;
        }
        // the signature is this file's, the age the one of its last link
        const std::vector<std::uint8_t> about = stream(1), dbi = stream(3);
        if (about.size() < 28 || dbi.size() < 64) return false;
        constexpr std::uint8_t order[] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
        std::uint8_t text[20];
        for (std::size_t k = 0; k < 16; ++k) text[k] = about[12 + order[k]];
        for (std::size_t k = 0; k < 4; ++k) text[16 + k] = dbi[11 - k];
        id = hex(text);
        return true;
    }
    // f(kind, the record after its kind) for the records of a stream from `at` on
    template <class F>
    static void records(Bytes b, std::uint64_t at, F&& f) {
        while (at + 4 <= b.size()) {
            const std::uint16_t size = value<std::uint16_t>(b, at);
            if (size < 2) return;
            f(value<std::uint16_t>(b, at + 2), part(b, at + 4, size - 2u));
            at += 2u + size;
        }
    }
    void name(std::vector<Wanted>& wanted) const {
        const std::vector<std::uint8_t> dbi = stream(3);
        const Bytes d(dbi);
        const std::uint64_t modules = value<std::uint32_t>(d, 24), contributions = value<std::uint32_t>(d, 28);
        const Bytes module_list = part(d, 64, modules), pieces = part(d, 64 + modules, contributions);
        std::uint64_t extra = 64 + modules + contributions;
        for (const std::uint64_t at : {32u, 36u, 40u, 52u}) extra += value<std::uint32_t>(d, at);
        const std::vector<std::uint8_t> sections = stream(value<std::uint16_t>(d, extra + 10));
        struct Place {
            std::uint16_t section = 0;
            std::uint32_t offset = 0;
            int module = -1;
        };
        std::vector<Place> places(wanted.size());
        const std::uint64_t stride = value<std::uint32_t>(pieces, 0) == 0xF13151E4 ? 32 : 28;
        for (std::size_t i = 0; i < wanted.size(); ++i) {
            for (std::uint64_t s = 0; s + 40 <= sections.size(); s += 40) {
                const std::uint32_t size = value<std::uint32_t>(sections, s + 8), start = value<std::uint32_t>(sections, s + 12);
                if (wanted[i].offset >= start && wanted[i].offset - start < size) places[i] = {static_cast<std::uint16_t>(s / 40 + 1), static_cast<std::uint32_t>(wanted[i].offset - start), -1};
            }
            for (std::uint64_t at = 4; places[i].section != 0 && at + stride <= pieces.size(); at += stride) {
                const std::uint32_t start = value<std::uint32_t>(pieces, at + 4), size = value<std::uint32_t>(pieces, at + 8);
                if (value<std::uint16_t>(pieces, at) == places[i].section && places[i].offset >= start && places[i].offset - start < size) places[i].module = value<std::uint16_t>(pieces, at + 16);
            }
        }
        // the functions of the object files in question, static ones too, with their size
        int index = 0;
        for (std::uint64_t at = 0; at + 64 < module_list.size(); ++index) {
            const std::uint64_t called = at + 64 + text(module_list, at + 64).size() + 1;
            const std::uint64_t next = (called + text(module_list, called).size() + 1 + 3) / 4 * 4;
            if (std::any_of(places.begin(), places.end(), [&](const Place& p) { return p.module == index; })) {
                std::vector<std::uint8_t> symbols = stream(value<std::uint16_t>(module_list, at + 34));
                symbols.resize(std::min<std::size_t>(symbols.size(), value<std::uint32_t>(module_list, at + 36)));
                records(symbols, 4, [&](std::uint16_t kind, Bytes r) {
                    if (kind != 0x110F && kind != 0x1110 && kind != 0x1146 && kind != 0x1147) return;
                    const std::uint32_t start = value<std::uint32_t>(r, 28), size = value<std::uint32_t>(r, 12);
                    for (std::size_t i = 0; i < wanted.size(); ++i)
                        if (places[i].module == index && value<std::uint16_t>(r, 32) == places[i].section && places[i].offset >= start && places[i].offset - start < size)
                            wanted[i].offer(wanted[i].offset - (places[i].offset - start), text(r, 35));
                });
            }
            at = next;
        }
        if (std::all_of(wanted.begin(), wanted.end(), [](const Wanted& w) { return w.found; })) return;
        // else the nearest public one
        const std::vector<bool> known = [&] { std::vector<bool> k; for (const Wanted& w : wanted) k.push_back(w.found); return k; }();
        const std::vector<std::uint8_t> all = stream(value<std::uint16_t>(d, 20));
        records(all, 0, [&](std::uint16_t kind, Bytes r) {
            if (kind != 0x110E || (value<std::uint32_t>(r, 0) & 2) == 0) return;
            const std::uint32_t start = value<std::uint32_t>(r, 4);
            for (std::size_t i = 0; i < wanted.size(); ++i)
                if (!known[i] && value<std::uint16_t>(r, 8) == places[i].section && places[i].offset >= start) wanted[i].offer(wanted[i].offset - (places[i].offset - start), text(r, 10));
        });
    }
};

// "?emit@core@jage@@YAX..." is jage::core::emit; anything with an operator or a template stays as it is
std::string windows_name(std::string_view mangled) {
    std::string out;
    for (std::string_view rest = mangled.substr(1); !rest.empty();) {
        if (rest.front() == '@') return out;
        const std::size_t end = rest.find('@');
        if (end == std::string_view::npos || rest.front() == '?' || (rest.front() >= '0' && rest.front() <= '9')) break;
        out = std::string(rest.substr(0, end)) + (out.empty() ? "" : "::") + out;
        rest.remove_prefix(end + 1);
    }
    return std::string(mangled);
}

std::string readable(const std::string& name) {
    std::string out = name;
    if (name.starts_with('?')) out = windows_name(name);
#if __has_include(<cxxabi.h>)
    if (name.starts_with("_Z")) {
        int status = 0;
        const std::unique_ptr<char, void (*)(void*)> plain(abi::__cxa_demangle(name.c_str(), nullptr, nullptr, &status), &std::free);
        if (status == 0 && plain != nullptr) out = plain.get();
    }
#endif
    if (out.size() > kNameBytes) out = out.substr(0, kNameBytes) + "...";
    return out;
}

class Search {
public:
    Search(const CrashReport& report, std::vector<std::string>& names) : report_(report), names_(names) {
        for (std::size_t m = 0; m < report.modules.size(); ++m)
            if (!report.modules[m].id.empty()) open_.push_back(static_cast<std::int32_t>(m));
    }
    void folder(const std::string& path, int depth) {
        std::vector<FileInfo> entries;
        if (open_.empty() || !list_directory(path, entries)) return;
        for (const FileInfo& e : entries) {
            if (e.link || open_.empty() || left_ == 0) continue;
            if (!e.directory) file(join(path, e.name));
            else if (depth > 0) folder(join(path, e.name), depth - 1);
        }
    }
    void file(const std::string& path) {
        if (left_ == 0) return;
        --left_;
        MappedFile mapped;
        if (!mapped.open(path) || mapped.bytes().size() < 64) return;
        MachO mac;
        Elf elf;
        Pdb pdb;
        if (mac.open(mapped.bytes())) use(mac);
        else if (elf.open(mapped.bytes())) use(elf);
        else if (pdb.open(mapped.bytes())) use(pdb);
    }

private:
    template <class File>
    void use(const File& f) {
        for (const std::int32_t m : std::vector<std::int32_t>(open_)) {
            if (report_.modules[static_cast<std::size_t>(m)].id != f.id) continue;
            std::vector<Wanted> wanted;
            for (std::size_t i = 0; i < report_.frames.size(); ++i) {
                const CrashFrame& at = report_.frames[i];
                // every frame but the first is where a call returns to, one past the call
                if (at.module == m && names_[i].empty()) wanted.push_back({i, at.offset - (i != 0 && at.offset != 0 ? 1 : 0), 0, false, {}});
            }
            f.name(wanted);
            bool all = true;
            for (const Wanted& w : wanted) {
                all = all && w.found;
                if (!w.found) continue;
                char into[32];
                std::snprintf(into, sizeof into, " + 0x%llx", static_cast<unsigned long long>(report_.frames[w.frame].offset - w.start));
                names_[w.frame] = readable(w.name) + into;
            }
            if (all) std::erase(open_, m);
        }
    }

    const CrashReport& report_;
    std::vector<std::string>& names_;
    std::vector<std::int32_t> open_;  // modules with a frame nothing names yet
    std::size_t left_ = kSearchedFiles;
};

}  // namespace

std::string detail::symbol_file_id(const std::string& path) {
    MappedFile mapped;
    if (!mapped.open(path) || mapped.bytes().size() < 64) return {};
    MachO mac;
    Elf elf;
    return mac.open(mapped.bytes()) ? mac.id : elf.open(mapped.bytes()) ? elf.id : std::string();
}

std::vector<std::string> name_crash_frames(const CrashReport& report, std::span<const std::string> symbols) {
    std::vector<std::string> names(report.frames.size());
    Search search(report, names);
    // the person's own files first: a program may keep fewer names than they have
    for (const std::string& path : symbols) {
        if (is_directory(path)) search.folder(path, kSearchedDepth);
        else search.file(path);
    }
    search.file(executable_path());
    search.folder(executable_directory(), 0);
    return names;
}

}  // namespace jage::platform
