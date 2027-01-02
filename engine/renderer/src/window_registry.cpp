// source: own, manual 15 "Texture windows"
#include "jage/renderer/window_registry.hpp"

#include <algorithm>

#include "jage/core/diagnostics.hpp"

namespace jage::renderer {

std::uint32_t WindowRegistry::place(std::span<std::uint32_t* const> fields, Holder holder, std::uint32_t window, std::uint32_t* held, std::vector<std::uint32_t>* sources, std::span<const Twin> twins) {
    std::lock_guard lock(mutex_);
    if (sources) {
        sources->clear();
        for (const auto* field : fields) {
            if (*field == 0 || *field == rhi::kInvalidBindless) continue;
            const auto it = primary_of_.find(*field);
            sources->push_back(it != primary_of_.end() ? it->second : *field);
        }
    }
    std::uint32_t taken = kAnyWindow;
    const bool sets = per_set();
    // table devices read a twin's sampler in the shader: its field reads the texture's own index
    if (!sets) for (const Twin& t : twins) *t.field = 0;
    const std::uint32_t w = sets ? place_in_set(fields, holder, &taken, twins) : place_packed(fields, window);
    if (held != nullptr) *held = taken;
    return w;
}

std::uint32_t WindowRegistry::place_in_set(std::span<std::uint32_t* const> fields, Holder holder, std::uint32_t* held, std::span<const Twin> twins) {
    const rhi::Capabilities& caps = device_.capabilities();
    const auto window_texture = [&](std::uint32_t i) { return i != 0 && i != rhi::kInvalidBindless && (i >= caps.bindless_global || drawn_globals_.contains(i)); };
    const auto primary = [&](std::uint32_t i) { const auto it = primary_of_.find(i); return it != primary_of_.end() ? it->second : i; };
    std::vector<std::uint32_t> set;
    for (const std::uint32_t* f : fields)
        if (window_texture(*f)) set.push_back(primary(*f));
    std::sort(set.begin(), set.end());
    set.erase(std::unique(set.begin(), set.end()), set.end());
    // the key: the set, then 0 and the sorted (texture, tag) pairs of the twins
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pairs;
    for (const Twin& t : twins)
        if (window_texture(*t.field)) pairs.emplace_back(primary(*t.field), t.tag);
        else *t.field = 0;
    std::sort(pairs.begin(), pairs.end());
    pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
    std::vector<std::uint32_t> key = set;
    if (!pairs.empty()) key.push_back(0);
    for (const auto& [p, tag] : pairs) { key.push_back(p); key.push_back(tag); }
    // Window 0 stays empty for the sky and full-screen passes.
    if (key.empty()) return 0;
    std::uint32_t window = rhi::kBindlessGlobalWindow;
    if (const auto it = by_set_.find(key); it != by_set_.end()) {
        window = it->second;
    } else {
        // Pool windows and pending releases report fewer free entries.
        const std::uint32_t n = rhi::bindless_windows(caps);
        for (std::uint32_t w = 1; w < n && window == rhi::kBindlessGlobalWindow; ++w)
            if (!by_window_.contains(w) && device_.bindless_free(w) == caps.window_handles) window = w;
        if (window == rhi::kBindlessGlobalWindow) {
            std::string names;
            for (const std::uint32_t t : set) names += (names.empty() ? "" : ", ") + std::to_string(t);
            core::emit(core::Severity::Error, "renderer", "texture windows: no window is free for the texture set {" + names + "}: " + std::to_string(n) + " windows hold " + std::to_string(by_window_.size()) + " distinct sets");
            return 0;
        }
        by_set_.emplace(key, window);
        by_window_[window].set = set;
        by_window_[window].key = key;
    }
    Entry& e = by_window_[window];
    for (std::uint32_t* f : fields) {
        if (!window_texture(*f)) continue;
        const std::uint32_t p = primary(*f);
        const std::uint32_t a = device_.bindless_alias(p, window);
        if (a == rhi::kInvalidBindless) { core::emit(core::Severity::Error, "renderer", "texture windows: the texture " + std::to_string(p) + " finds no entry in window " + std::to_string(window)); continue; }
        if (a != p && primary_of_.emplace(a, p).second) e.aliases.push_back(a);
        *f = a;
    }
    for (const Twin& t : twins) {
        if (*t.field == 0) continue;
        const std::uint32_t p = primary(*t.field);
        auto [at, made] = e.twins.try_emplace({p, t.tag}, rhi::kInvalidBindless);
        if (made) {
            at->second = device_.bindless_alias_again(p, window);
            if (at->second == rhi::kInvalidBindless) core::emit(core::Severity::Error, "renderer", "texture windows: a second index of the texture " + std::to_string(p) + " finds no entry in window " + std::to_string(window));
            else { primary_of_.emplace(at->second, p); e.aliases.push_back(at->second); }
        }
        *t.field = at->second == rhi::kInvalidBindless ? 0u : at->second;
    }
    if (holder != Holder::TextureDraw || !e.pair) {
        e.pair = e.pair || holder == Holder::TextureDraw;
        ++e.holders;
        *held = window;
    }
    return window;
}

// Table devices: the lowest window from `window` on with room for the aliases of the textures it does not hold yet.
std::uint32_t WindowRegistry::place_packed(std::span<std::uint32_t* const> fields, std::uint32_t window) {
    const rhi::Capabilities& caps = device_.capabilities();
    const std::uint32_t windows = rhi::bindless_windows(caps);
    std::vector<std::uint32_t> own;
    for (const std::uint32_t* f : fields) if (*f != 0 && *f >= caps.bindless_global && std::find(own.begin(), own.end(), *f) == own.end()) own.push_back(*f);
    const std::uint32_t first = window == kAnyWindow ? 0u : window;
    if (own.empty()) return first < windows ? first : 0u;
    const std::uint32_t last = window == kAnyWindow ? windows : std::min(windows, window + 1);
    for (std::uint32_t w = first; w < last; ++w) {
        std::uint32_t need = 0;
        for (const std::uint32_t i : own) if (rhi::bindless_window(i, caps) != w) ++need;
        if (device_.bindless_free(w) < need) continue;
        bool ok = true;
        std::vector<std::uint32_t> moved;
        for (std::uint32_t* f : fields) {
            if (*f == 0 || *f < caps.bindless_global) { moved.push_back(*f); continue; }
            const std::uint32_t a = device_.bindless_alias(*f, w);
            if (a == rhi::kInvalidBindless) ok = false;
            moved.push_back(a);
        }
        if (!ok) continue;
        for (std::size_t i = 0; i < fields.size(); ++i) *fields[i] = moved[i];
        return w;
    }
    core::emit(core::Severity::Error, "renderer", "texture windows: no bindless window has room for the textures");
    return 0;
}

void WindowRegistry::drop(std::uint32_t window) {
    std::lock_guard lock(mutex_);
    drop_locked(window);
}

void WindowRegistry::drop_locked(std::uint32_t window) {
    const auto it = by_window_.find(window);
    if (it == by_window_.end() || it->second.holders == 0 || --it->second.holders > 0) return;
    device_.bindless_window_release(window);
    for (const std::uint32_t a : it->second.aliases) primary_of_.erase(a);
    by_set_.erase(it->second.key);
    by_window_.erase(it);
}

void WindowRegistry::add_drawn_global(std::uint32_t index) {
    std::lock_guard lock(mutex_);
    if (index != 0 && index != rhi::kInvalidBindless && index < device_.capabilities().bindless_global) drawn_globals_.insert(index);
}

std::uint32_t WindowRegistry::source(std::uint32_t index) const {
    std::lock_guard lock(mutex_);
    const auto it = primary_of_.find(index);
    return it != primary_of_.end() ? it->second : index;
}

bool WindowRegistry::drawn_global(std::uint32_t index) const {
    std::lock_guard lock(mutex_);
    return drawn_globals_.contains(index);
}

void WindowRegistry::drop_texture(std::uint32_t index) {
    std::lock_guard lock(mutex_);
    drawn_globals_.erase(index);
    const auto pi = primary_of_.find(index);
    const std::uint32_t primary = pi != primary_of_.end() ? pi->second : index;
    std::vector<std::uint32_t> windows;
    for (auto& [w, e] : by_window_) {
        if (!std::binary_search(e.set.begin(), e.set.end(), primary)) continue;
        if (e.pair) { e.pair = false; windows.push_back(w); }
        std::erase_if(e.twins, [&](const auto& entry) { return entry.first.first == primary; });
        std::erase_if(e.aliases, [&](std::uint32_t alias) {
            const auto mapped = primary_of_.find(alias);
            if (mapped == primary_of_.end() || mapped->second != primary) return false;
            primary_of_.erase(mapped);
            return true;
        });
    }
    std::sort(windows.begin(), windows.end());
    for (const std::uint32_t w : windows) drop_locked(w);
}

std::size_t WindowRegistry::held_windows() const {
    std::lock_guard lock(mutex_);
    return by_window_.size();
}

std::uint32_t WindowRegistry::holders(std::uint32_t window) const {
    std::lock_guard lock(mutex_);
    const auto it = by_window_.find(window);
    return it != by_window_.end() ? it->second.holders : 0u;
}

}  // namespace jage::renderer
