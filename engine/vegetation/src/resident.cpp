#include <algorithm>
#include <bit>

#include "jage/vegetation/vegetation.hpp"

namespace jage::vegetation {

void Resident::configure(std::uint32_t quads, std::uint32_t count_x, std::uint32_t count_z, std::uint32_t covers) {
    quads_ = quads;
    count_x_ = count_x;
    count_z_ = count_z;
    covers_ = covers;
    stored_.clear();
    windows_.clear();
    windows_.resize(1);
    current_ = 0;
    ++generation_;
}

void Resident::select_window(std::size_t index) {
    if (index >= windows_.size()) windows_.resize(index + 1);
    current_ = index;
}

void Resident::release_window(std::size_t index) {
    if (index >= windows_.size()) return;
    for (Slot& s : windows_[index]) if (s.used) { release(s); ++generation_; }
}

const Slot* Resident::find(std::int32_t x, std::int32_t z) const noexcept {
    for (const Window& window : windows_)
        for (const Slot& s : window) if (s.used && s.x == x && s.z == z) return &s;
    return nullptr;
}

bool Resident::admit(std::int32_t x, std::int32_t z, std::span<const std::uint8_t> stream, std::string& error) {
    if (x < 0 || z < 0 || static_cast<std::uint32_t>(x) >= count_x_ || static_cast<std::uint32_t>(z) >= count_z_) { error = "chunk (" + std::to_string(x) + ", " + std::to_string(z) + ") is outside the grid"; return false; }
    std::vector<std::uint32_t> check;
    if (!inflate_cells(stream, quads_, covers_, check, error)) return false;
    stored_[key(x, z)].assign(stream.begin(), stream.end());
    for (Window& window : windows_)
        for (Slot& s : window) if (s.used && s.x == x && s.z == z) assign(s, x, z, check);
    return true;
}

void Resident::evict(std::int32_t x, std::int32_t z) {
    for (Window& window : windows_)
        for (Slot& s : window) if (s.used && s.x == x && s.z == z) { s = Slot{}; ++generation_; }
    stored_.erase(key(x, z));
}

bool Resident::streamed(std::int32_t x, std::int32_t z) const noexcept { return stored_.contains(key(x, z)); }

int Resident::slot_of(std::int32_t x, std::int32_t z) const noexcept {
    const Window& slots = windows_[current_];
    for (std::size_t i = 0; i < kSlots; ++i)
        if (slots[i].used && slots[i].x == x && slots[i].z == z) return static_cast<int>(i);
    return -1;
}

void Resident::release(Slot& s) {
    if (s.used && s.edited) {
        s.used = false;
        if (find(s.x, s.z)) { s = Slot{}; return; }
        const std::uint32_t q = quads_;
        std::vector<std::uint32_t> flat(static_cast<std::size_t>(q) * q);
        for (std::uint32_t z = 0; z < q; ++z)
            for (std::uint32_t x = 0; x < q; ++x) flat[static_cast<std::size_t>(z) * q + x] = s.cells[paged_index(q, x, z)];
        stored_[key(s.x, s.z)] = deflate_cells(flat);
    }
    s = Slot{};
}

bool Resident::fill(Slot& s, std::int32_t x, std::int32_t z, std::string& error) {
    if (const Slot* other = find(x, z)) {
        s = *other;
        mark_all(s);
        return true;
    }
    const auto it = stored_.find(key(x, z));
    std::vector<std::uint32_t> flat;
    if (it == stored_.end() || !inflate_cells(it->second, quads_, covers_, flat, error)) { if (it == stored_.end()) error.clear(); s = Slot{}; return it == stored_.end(); }
    assign(s, x, z, flat);
    return true;
}

void Resident::assign(Slot& s, std::int32_t x, std::int32_t z, std::span<const std::uint32_t> flat) {
    const std::uint32_t q = quads_, b = blocks_per_axis(q);
    s.used = true;
    s.edited = false;
    s.x = x;
    s.z = z;
    s.cells.assign(static_cast<std::size_t>(b) * b * kBlockCells, 0);
    for (std::uint32_t cz = 0; cz < q; ++cz)
        for (std::uint32_t cx = 0; cx < q; ++cx) s.cells[paged_index(q, cx, cz)] = flat[static_cast<std::size_t>(cz) * q + cx];
    mark_all(s);
}

void Resident::mark_all(Slot& s) {
    s.dirty.assign((pages() + 63) / 64, ~std::uint64_t{0});
    if (const auto tail = pages() % 64; tail != 0) s.dirty.back() = (std::uint64_t{1} << tail) - 1;
    s.generation = ++generation_;
}

bool Resident::centre(std::int32_t cx, std::int32_t cz, std::string& error) {
    std::array<std::pair<std::int32_t, std::int32_t>, kSlots> want{};
    std::size_t n = 0;
    for (std::int32_t dz = -1; dz <= 1; ++dz)
        for (std::int32_t dx = -1; dx <= 1; ++dx) {
            const std::int32_t x = cx + dx, z = cz + dz;
            if (streamed(x, z)) want[n++] = {x, z};
        }
    const auto wanted = [&](const Slot& s) { return std::any_of(want.begin(), want.begin() + static_cast<std::ptrdiff_t>(n), [&](const auto& w) { return w.first == s.x && w.second == s.z; }); };
    Window& slots = windows_[current_];
    for (Slot& s : slots) if (s.used && !wanted(s)) { release(s); ++generation_; }
    bool ok = true;
    for (std::size_t i = 0; i < n; ++i) {
        if (slot_of(want[i].first, want[i].second) >= 0) continue;
        const auto free = std::find_if(slots.begin(), slots.end(), [](const Slot& s) { return !s.used; });
        std::string why;
        if (!fill(*free, want[i].first, want[i].second, why)) { ok = false; error = why; }
    }
    return ok;
}

bool Resident::set_cells(std::int32_t x, std::int32_t z, CellRect r, std::span<const std::uint32_t> cells, std::string& error) {
    const std::string chunk = "chunk (" + std::to_string(x) + ", " + std::to_string(z) + ")";
    if (!streamed(x, z)) { error = chunk + " is not streamed"; return false; }
    if (r.w == 0 || r.h == 0 || r.x + r.w > quads_ || r.z + r.h > quads_) { error = "the rect leaves the chunk's " + std::to_string(quads_) + " quads per axis"; return false; }
    if (cells.size() != static_cast<std::size_t>(r.w) * r.h) { error = std::to_string(cells.size()) + " cells for a rect of " + std::to_string(static_cast<std::uint64_t>(r.w) * r.h); return false; }
    for (std::size_t i = 0; i < cells.size(); ++i) {
        const Cell c = cell_of(cells[i]);
        const std::string at = "cell " + std::to_string(i) + " of the rect (x " + std::to_string(r.x + i % r.w) + ", z " + std::to_string(r.z + i / r.w) + ")";
        if ((c.bits & ~kStillBit) != 0) { error = at + " sets a bit past bit 0 (still)"; return false; }
        if (covers_ != 0 && c.type > covers_) { error = at + " names cover " + std::to_string(c.type) + ", the table has " + std::to_string(covers_); return false; }
    }
    const auto write = [&](Slot& s) {
        for (std::uint32_t dz = 0; dz < r.h; ++dz)
            for (std::uint32_t dx = 0; dx < r.w; ++dx) {
                const std::uint32_t at = paged_index(quads_, r.x + dx, r.z + dz);
                s.cells[at] = cells[static_cast<std::size_t>(dz) * r.w + dx];
                const std::uint32_t page = at / kBlockCells;
                s.dirty[page / 64] |= std::uint64_t{1} << (page % 64);
            }
        s.edited = true;
    };
    bool found = false;
    for (Window& window : windows_)
        for (Slot& s : window) if (s.used && s.x == x && s.z == z) { write(s); found = true; }
    if (!found) {
        Slot scratch;
        if (!fill(scratch, x, z, error)) return false;
        write(scratch);
        release(scratch);
    }
    ++generation_;
    return true;
}

bool Resident::get_cells(std::int32_t x, std::int32_t z, CellRect r, std::vector<std::uint32_t>& out, std::string& error) const {
    const std::string chunk = "chunk (" + std::to_string(x) + ", " + std::to_string(z) + ")";
    if (!streamed(x, z)) { error = chunk + " is not streamed"; return false; }
    if (r.w == 0 || r.h == 0 || r.x + r.w > quads_ || r.z + r.h > quads_) { error = "the rect leaves the chunk's " + std::to_string(quads_) + " quads per axis"; return false; }
    out.resize(static_cast<std::size_t>(r.w) * r.h);
    if (const Slot* s = find(x, z)) {
        for (std::uint32_t dz = 0; dz < r.h; ++dz)
            for (std::uint32_t dx = 0; dx < r.w; ++dx) out[static_cast<std::size_t>(dz) * r.w + dx] = s->cells[paged_index(quads_, r.x + dx, r.z + dz)];
        return true;
    }
    std::vector<std::uint32_t> flat;
    if (!inflate_cells(stored_.at(key(x, z)), quads_, covers_, flat, error)) return false;
    for (std::uint32_t dz = 0; dz < r.h; ++dz)
        for (std::uint32_t dx = 0; dx < r.w; ++dx) out[static_cast<std::size_t>(dz) * r.w + dx] = flat[static_cast<std::size_t>(r.z + dz) * quads_ + r.x + dx];
    return true;
}

void Resident::take_dirty(std::uint32_t i, std::vector<std::uint32_t>& pages) {
    pages.clear();
    Slot& s = windows_[current_][i];
    for (std::size_t w = 0; w < s.dirty.size(); ++w) {
        std::uint64_t bits = s.dirty[w];
        while (bits != 0) {
            pages.push_back(static_cast<std::uint32_t>(w * 64 + static_cast<std::size_t>(std::countr_zero(bits))));
            bits &= bits - 1;
        }
        s.dirty[w] = 0;
    }
}

}  // namespace jage::vegetation
