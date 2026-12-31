#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"

namespace jage::ecs {

// World snapshots, format in manual chapter 06; capture on the main thread between steps.

constexpr std::uint32_t kSnapshotFormat = 1;
constexpr std::uint64_t kSnapshotChecksumSeed = 0x4A4147454E415053ULL;  // "JAGENAPS"
constexpr std::size_t kSnapshotHeaderBytes = 32;
constexpr std::size_t kSnapshotEntryBytes = 32;

[[nodiscard]] constexpr std::uint32_t snapshot_tag(const char (&t)[5]) noexcept {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(t[0])) | static_cast<std::uint32_t>(static_cast<unsigned char>(t[1])) << 8 |
           static_cast<std::uint32_t>(static_cast<unsigned char>(t[2])) << 16 | static_cast<std::uint32_t>(static_cast<unsigned char>(t[3])) << 24;
}
constexpr std::uint32_t kWorldSection = snapshot_tag("WRLD");
constexpr std::uint32_t kWorldSectionVersion = 2;  // 2: enable bits of enableable components; 1 is read too

struct SnapshotSection {
    std::uint32_t tag = 0;
    std::uint32_t version = 1;
    std::vector<std::uint8_t> bytes;
};

// An immutable snapshot; forks map its chunk images, so it is held by a shared_ptr.
class Snapshot {
public:
    // Checks the container header and section table; sections are checked when read.
    [[nodiscard]] static std::shared_ptr<const Snapshot> open(std::vector<std::uint8_t> bytes, std::string& error);
    [[nodiscard]] static std::shared_ptr<const Snapshot> read_file(std::string_view path, std::string& error);
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept JAGE_LIFETIMEBOUND { return bytes_; }
    [[nodiscard]] std::span<const std::uint8_t> section(std::uint32_t tag) const noexcept JAGE_LIFETIMEBOUND;  // empty when absent
    [[nodiscard]] bool has(std::uint32_t tag) const noexcept;
    [[nodiscard]] std::uint32_t section_version(std::uint32_t tag) const noexcept;    // 0 when absent
    [[nodiscard]] bool write_file(std::string_view path, std::string& error) const;   // atomic (temp file plus rename)
    Snapshot(const Snapshot&) = delete;
    Snapshot& operator=(const Snapshot&) = delete;

private:
    struct Entry { std::uint32_t tag, version; std::uint64_t offset, size; };
    struct Key { explicit Key() = default; };
public:
    Snapshot(Key, std::vector<std::uint8_t> bytes, std::vector<Entry> entries) : bytes_(std::move(bytes)), entries_(std::move(entries)) {}
private:
    std::vector<std::uint8_t> bytes_;
    std::vector<Entry> entries_;
};

// The world section of `w`; false with the reason when a CommandScope is open.
[[nodiscard]] bool capture_world(const World& w, std::vector<std::uint8_t>& section, std::string& error);
// A container of the sections in the given order (each tag once).
[[nodiscard]] std::vector<std::uint8_t> build_snapshot(std::span<const SnapshotSection> sections);
// A snapshot with the world section and the registered sections.
[[nodiscard]] bool capture(const World& w, std::vector<std::uint8_t>& out, std::string& error);

// A subsystem's state beside the world (physics, manual 35): its section follows the world's in every capture and comes back after it.
struct SnapshotSectionHooks {
    std::uint32_t tag = 0;
    std::uint32_t version = 1;
    // false with the reason refuses the capture; an empty `out` adds no section
    bool (*capture)(const World& w, std::vector<std::uint8_t>& out, std::string& error) = nullptr;
    // before the world is touched; `section` is empty when the snapshot has none; false refuses the restore
    bool (*check)(std::span<const std::uint8_t> section, std::uint32_t version, std::string& error) = nullptr;
    // after the world section: a section it cannot apply leaves the subsystem cold and says so through a diagnostic
    void (*restore)(World& w, std::span<const std::uint8_t> section, std::uint32_t version) = nullptr;
};
inline constexpr unsigned kMaxSnapshotSections = 8;
// Static initialisation only, one per tag, at most kMaxSnapshotSections (one more is Fatal); kept in tag order.
void register_snapshot_section(const SnapshotSectionHooks& hooks);
// Appends the registered sections of `w` in tag order; capture and sim::capture call it after their own.
[[nodiscard]] bool capture_sections(const World& w, std::vector<SnapshotSection>& sections, std::string& error);

// Replaces the whole state of `w` with the snapshot's world section, then hands each registered section back; unchanged on an error.
[[nodiscard]] bool restore(World& w, const Snapshot& s, std::string& error);
// Like restore, but maps chunk images of archetypes without buffer types, copied on first write.
[[nodiscard]] bool fork(World& w, const std::shared_ptr<const Snapshot>& s, std::string& error);

// Memory a world holds: owned chunk blocks, blocks mapped from a snapshot, and its tables.
struct WorldMemory {
    std::size_t owned_chunk_bytes = 0;
    std::size_t shared_chunk_bytes = 0;
    std::size_t table_bytes = 0;
    std::size_t chunks = 0, shared_chunks = 0;
    std::size_t slab_reserved_bytes = 0, slab_committed_bytes = 0;  // address space and the memory behind it
};
[[nodiscard]] WorldMemory memory_use(const World& w);

// The pending commands of a world as run log entries; the format: manual chapter 06, "Snapshots".
class CommandLogWriter {
public:
    [[nodiscard]] bool append(const World& w, std::vector<std::uint8_t>& out, std::string& error);
    // The tables of every entry appended so far.
    void write_tables(std::vector<std::uint8_t>& out) const;
private:
    std::vector<const schema::Type*> types_;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> index_;  // sorted by type hash
    std::vector<std::uint64_t> strings_;                          // sorted StringId hashes
    std::uint32_t index_of(const schema::Type* t);
    friend struct SnapshotIo;
};

class CommandLogReader {
public:
    CommandLogReader();
    ~CommandLogReader();
    CommandLogReader(const CommandLogReader&) = delete;
    CommandLogReader& operator=(const CommandLogReader&) = delete;
    // Reads and checks the tables (interning their texts); false with the reason.
    [[nodiscard]] bool read_tables(std::span<const std::uint8_t> tables, std::string& error);
    // Checks an entry completely without touching a world.
    [[nodiscard]] bool check(std::span<const std::uint8_t> entry, std::string& error) const;
    [[nodiscard]] bool apply(World& w, std::span<const std::uint8_t> entry, std::string& error) const;
private:
    struct State;
    std::unique_ptr<State> s_;
    friend struct SnapshotIo;
};

void discard_commands(World& w);

// The time domain (engine/sim) implements `jage world snapshot|restore|fork` and installs it here.
using WorldCommandExtension = int (*)(std::string_view sub, std::span<const std::string_view> args);
void set_world_command_extension(WorldCommandExtension fn) noexcept;
[[nodiscard]] WorldCommandExtension world_command_extension() noexcept;

}  // namespace jage::ecs
