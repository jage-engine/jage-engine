#pragma once
// The intern table by the batch, for a loader's job: a file's texts enter it under one lock (manual 06, "Baked chunks").
#include <cstdint>
#include <span>
#include <string_view>

namespace jage::schema {

struct HashedText {
    std::uint64_t hash = 0;
    std::string_view text;
};

// Interns texts whose hashes the caller has checked, all of them or none: returns the first whose hash is another text's here, else null.
[[nodiscard]] const HashedText* intern_texts(std::span<const HashedText> texts);

// How often the calling thread has taken the table's lock, for a test.
[[nodiscard]] std::uint64_t intern_locks() noexcept;

}  // namespace jage::schema
