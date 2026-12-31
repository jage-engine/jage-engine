#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/schema/schema.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The wire codec of replication (manual 27, "Encoding"): bit streams and the field programs built from the schema registry.
namespace jage::replication {

[[nodiscard]] constexpr std::uint64_t zigzag(std::int64_t v) noexcept { return (static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63); }
[[nodiscard]] constexpr std::int64_t unzigzag(std::uint64_t v) noexcept { return static_cast<std::int64_t>(v >> 1) ^ -static_cast<std::int64_t>(v & 1); }

class BitWriter {
public:
    void write(std::uint64_t value, std::uint32_t bits) {
        if (bits == 0) return;
        if (bits < 64) value &= (std::uint64_t{1} << bits) - 1;
        const std::size_t word = bits_ / 64, used = bits_ % 64;
        if (word >= words_.size()) words_.push_back(0);
        words_[word] |= value << used;
        if (used + bits > 64) words_.push_back(value >> (64 - used));
        bits_ += bits;
    }
    void bit(bool b) { write(b ? 1u : 0u, 1); }
    void varint(std::uint64_t v);                              // 7 bits and a continuation bit per group
    void svarint(std::int64_t v) { varint(zigzag(v)); }
    void packed(std::uint64_t v, std::uint32_t width);          // a 2-bit size class, then 6, 12, 20 or `width` bits
    void packed_varint(std::uint64_t v);                        // a 2-bit size class, then 6, 12, 20 bits or varint
    void append(const BitWriter& other);
    void append(std::span<const std::uint64_t> words, std::size_t bits);
    void bytes(std::span<const std::uint8_t> data);
    void clear() noexcept { words_.clear(); bits_ = 0; }
    [[nodiscard]] std::size_t bits() const noexcept { return bits_; }
    [[nodiscard]] std::size_t byte_size() const noexcept { return (bits_ + 7) / 8; }
    [[nodiscard]] std::span<const std::uint64_t> words() const noexcept JAGE_LIFETIMEBOUND { return words_; }
    void copy_to(std::vector<std::uint8_t>& out) const;        // appends byte_size() bytes
private:
    std::vector<std::uint64_t> words_;
    std::size_t bits_ = 0;
};

class BitReader {
public:
    explicit BitReader(std::span<const std::uint8_t> bytes) noexcept : data_(bytes) {}
    [[nodiscard]] std::uint64_t read(std::uint32_t bits) noexcept;
    [[nodiscard]] bool bit() noexcept { return read(1) != 0; }
    [[nodiscard]] std::uint64_t varint() noexcept;
    [[nodiscard]] std::int64_t svarint() noexcept { return unzigzag(varint()); }
    [[nodiscard]] std::uint64_t packed(std::uint32_t width) noexcept;
    [[nodiscard]] std::uint64_t packed_varint() noexcept;
    [[nodiscard]] bool bytes(std::span<std::uint8_t> out) noexcept;
    [[nodiscard]] bool ok() const noexcept { return ok_; }      // false once a read ran past the end or a varint was malformed
    void fail() noexcept { ok_ = false; }
    [[nodiscard]] std::size_t remaining() const noexcept { return data_.size() * 8 - (pos_ < data_.size() * 8 ? pos_ : data_.size() * 8); }
private:
    std::span<const std::uint8_t> data_;
    std::size_t pos_ = 0;
    bool ok_ = true;
};

// Entity references cross the wire as ghost ids: a server maps its entities to ghosts, a client ghosts to its entities.
class EntityMap {
public:
    virtual ~EntityMap() = default;
    [[nodiscard]] virtual std::uint64_t to_wire(std::uint64_t entity) const = 0;
    [[nodiscard]] virtual std::uint64_t from_wire(std::uint64_t ghost) const = 0;
};

// Who an encode is for: everything (events, inputs, the server's own images), the ghost's owner, or another connection.
enum class Audience : std::uint8_t { All, Owner, Other };

// A snapshot's StringId text is at most this many bytes; a longer one goes as its hash alone.
inline constexpr std::size_t kMaxSnapshotText = 64;
// What the StringId texts of snapshots did in this process (manual 27, "Snapshots"); each refusal is warned once.
struct SnapshotTextCounts {
    std::uint64_t learnt = 0;      // texts kept under their hash
    std::uint64_t other_hash = 0;  // refused: the text is not the hash's
    std::uint64_t not_utf8 = 0;    // refused: no valid UTF-8
    std::uint64_t mismatch = 0;    // refused: this process holds another text under the hash
    std::uint64_t full = 0;        // refused: schema::kMaxLearntTexts texts learnt already
    std::uint64_t too_long = 0;    // sent as the hash alone: longer than kMaxSnapshotText
};
[[nodiscard]] SnapshotTextCounts snapshot_text_counts() noexcept;

enum class FieldCode : std::uint8_t { Bool, Unsigned, Signed, F32, F64, Quantized, Stepped, Entity, Raw, Struct, Buffer };

enum class Prediction : std::uint8_t { None, Mixed, All };

struct Program;

// One step of a program: `count` elements of `stride` bytes at `offset`, each of `lanes` scalar lanes.
struct FieldOp {
    FieldCode code = FieldCode::Raw;
    Prediction prediction = Prediction::None;  // including the fields of a nested struct or buffer
    std::uint8_t width = 0;          // integer and raw bits per lane
    std::uint8_t lanes = 1;
    bool f64 = false;                // quantized lanes are doubles
    bool interpolate = false;
    bool position = false;           // three interpolated lanes: the teleport threshold applies
    bool rotation = false;           // a quaternion: interpolated the short way and normalised
    bool text = false;               // a StringId: a snapshot carries its text after the hash
    bool asset = false;              // an AssetRef: per-process script-local handles normalise to 0 on the wire
    schema::ReplicateTo send_to = schema::ReplicateTo::All;
    std::uint32_t offset = 0, count = 1, stride = 0;
    std::uint32_t bits = 0;          // quantized bits per lane
    double min = 0, scale = 0, step = 0;  // Quantized: min + q * step over [min, max]; Stepped: q * step
    double period = 0;               // the schema field's period: lanes compare modulo it
    const Program* nested = nullptr; // Struct and Buffer elements
    const schema::Field* field = nullptr;  // the schema field: its range, Buffer access
    std::uint32_t element_size = 0;
};

// The generated encoder of one type: the ops of its replicated fields (or of every field) in declaration order.
struct Program {
    const schema::Type* type = nullptr;
    std::vector<FieldOp> ops;
    Prediction prediction = Prediction::None;
    std::uint32_t buffers = 0;       // top-level Buffer ops; their contents follow the fixed bytes in an image
    bool loop_time = false;          // exact 64.64 LoopTime: wire compares bit-exact, prediction compares within epsilon
    std::vector<std::uint8_t> defaults;  // the image of the type's default value
};

// The program of a type's replicated fields; null when it has none or is unknown. Rebuilt when the type's layout changes.
[[nodiscard]] const Program* replicated_program(std::uint64_t type);
// Replicated Transform sub-program emitting scale only (for ghosts that replicate WorldPosition).
[[nodiscard]] const Program* replicated_transform_scale_only_program();
// The program of every field: events, inputs. Null for an event or input whose default value does not copy as bytes.
[[nodiscard]] const Program* full_program(std::uint64_t type);
// Whether a byte copy of the type's default instance is a value that shares no memory with it (manual 27, "Default values").
[[nodiscard]] bool defaults_copy_as_bytes(const schema::Type& t) noexcept;
// The same answer for a registered type, kept per generation of the type (true for an unknown one).
[[nodiscard]] bool defaults_copy_as_bytes(std::uint64_t type) noexcept;
// The program of an input's command: every field but the not-sent ones (schema `.not_sent()`); the image layout stays the full one.
[[nodiscard]] const Program* command_program(std::uint64_t type);
// Number of retired codec programs currently kept alive across all caches (bounded to at most one per cache slot per changed type).
[[nodiscard]] std::size_t retired_program_count() noexcept;
// Number of schema types visited during the most recent effective-revision lookup (0 on a cache hit).
[[nodiscard]] std::size_t last_effective_revision_visits() noexcept;
// Number of coarse-float field pointers currently tracked for once-per-generation reporting (cleared at schema safe points).
[[nodiscard]] std::size_t coarse_float_report_count() noexcept;

// A float lane `capture` found NaN or infinite: the image's type and the lane's ordinal among the image's float lanes.
struct NonFiniteLane {
    std::uint64_t type = 0;
    std::uint32_t lane = 0;
};

// An image is the component's bytes followed by the count and the elements of each top-level Buffer field; quantised lanes hold the
// value the wire carries. A NaN or infinite float lane holds its default within its range instead and is appended to `non_finite`.
void capture(const Program& p, const void* component, std::vector<std::uint8_t>& out, const EntityMap* map = nullptr, std::vector<NonFiniteLane>* non_finite = nullptr);
[[nodiscard]] std::size_t image_size(const Program& p, const std::uint8_t* image) noexcept;
// Writes the program's fields of an image into a live value; entity cells go through `map` (wire to entity).
void restore(const Program& p, const std::uint8_t* image, void* component, const EntityMap* map = nullptr, Audience audience = Audience::All);
[[nodiscard]] bool equal(const Program& p, const std::uint8_t* a, const std::uint8_t* b) noexcept;
// Floats within epsilon modulo a field's period, quantised ones also on grid points as close as their float allows; q or -q; else exact.
[[nodiscard]] bool close(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, Audience audience = Audience::All) noexcept;
// The first field of two images, in the program's declared order, that `close` finds apart (manual 27, "Correction attribution").
struct FieldDifference {
    const FieldOp* op = nullptr;       // the leaf field's op; null when no field is apart
    std::uint32_t slot = 0;            // its index among the program's leaf fields (leaf_count, leaf_name)
    std::uint32_t element = 0;         // the array or buffer element
    const std::uint8_t* a = nullptr;   // that element in each image; with `count` the buffer's element counts
    const std::uint8_t* b = nullptr;
    double gap = 0;                    // numbers: the largest lane distance (a quaternion's to the nearer sign); a buffer's count difference
    bool numeric = false;
    bool count = false;                // a buffer's element count differs
    bool near_step = false;            // a quantised field at most 1.5 steps apart with a value off its grid: a difference, not attributed
    double steps = 0;                  // gap in the field's steps, 0 without a step
};
[[nodiscard]] bool first_difference(const Program& p, const std::uint8_t* a, const std::uint8_t* b, double epsilon, Audience audience, FieldDifference& out) noexcept;
// Leaf fields: a struct's nested fields, a buffer's element count then its element's fields, every other field one.
[[nodiscard]] std::uint32_t leaf_count(const Program& p) noexcept;
// A leaf's path in the component ("position", "inner.speed", "items[]" for the count, "items[].hp"); empty past the end.
[[nodiscard]] std::string leaf_name(const Program& p, std::uint32_t slot);
// A leaf's quantisation step, 0 when it has none.
[[nodiscard]] double leaf_step(const Program& p, std::uint32_t slot) noexcept;
// The value of a difference's element in its first (a) or second (b) image as text.
void append_value(std::string& out, const FieldDifference& d, bool second);
// A client-authored image (input, event) the server may apply: every float lane finite, every lane of a ranged field inside its range.
[[nodiscard]] bool within_schema(const Program& p, const std::uint8_t* image) noexcept;
// Brings an image within its schema: a non-finite lane takes the default's value, a lane outside its field's range the nearer bound.
void clamp_to_schema(const Program& p, std::uint8_t* image) noexcept;
// A change bit per field and the changed values against `base` (null: the defaults); entity cells through `map` (entity to wire).
// A field the audience does not receive costs nothing and keeps the base value on the other end.
void encode(const Program& p, const std::uint8_t* base, const std::uint8_t* now, BitWriter& w, const EntityMap* map = nullptr, Audience audience = Audience::All);
// Reads what encode wrote against the same base into `out` (an image in wire form); false on a malformed stream and on a float
// lane that decodes to NaN or an infinity, which no honest sender writes.
[[nodiscard]] bool decode(const Program& p, const std::uint8_t* base, BitReader& r, std::vector<std::uint8_t>& out, Audience audience = Audience::All, bool parse_only = false);
enum class Decoded : std::uint8_t { Ok, Malformed, NonFinite };
// decode, naming why it refused: a non-finite float lane, or anything else.
[[nodiscard]] Decoded decode_checked(const Program& p, const std::uint8_t* base, BitReader& r, std::vector<std::uint8_t>& out, Audience audience = Audience::All, bool parse_only = false);
[[nodiscard]] constexpr bool receives(schema::ReplicateTo to, Audience a) noexcept {
    return to == schema::ReplicateTo::All || a == Audience::All || (to == schema::ReplicateTo::Owner) == (a == Audience::Owner);
}
// The most elements a received buffer field may carry: a larger count is a malformed message, never an allocation.
constexpr std::uint32_t kMaxReceivedElements = 4096;

// The entity cells of an image in wire form (ghost ids), nested structs and buffer elements included.
void entity_cells(const Program& p, const std::uint8_t* image, std::vector<std::uint64_t>& out, std::uint32_t except_offset = UINT32_MAX);
// Interpolated fields between a and b at t, the others from a; a field that moved more than `teleport` takes b.
void interpolate(const Program& p, const std::uint8_t* a, const std::uint8_t* b, float t, float teleport, std::vector<std::uint8_t>& out);
// Past b at the pace from a to b (t above 1): three-lane interpolated fields and rotations (a normalised linear step), every other field from b.
void extrapolate(const Program& p, const std::uint8_t* a, const std::uint8_t* b, float t, std::vector<std::uint8_t>& out);

}  // namespace jage::replication

JAGE_FP_STRICT_END
