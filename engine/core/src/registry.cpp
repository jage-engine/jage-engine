// The static registry form (manual 02, "Static registries"): the list of registries, the table build, the search, the messages.
#include "jage/core/registry.hpp"
#include "jage/core/version.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <new>
#include <string>

#include "bench_internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/docs.hpp"
#include "jage/core/markdown.hpp"
#include "jage/core/probes.hpp"

namespace jage::core {
namespace registry_detail {

struct Access {
    static std::atomic<Node*>& head(RegistryBase& r) noexcept { return r.head_; }
    static std::atomic<const void*>& table(RegistryBase& r) noexcept { return r.table_; }
    static std::size_t& count(RegistryBase& r) noexcept { return r.count_; }
    static std::atomic<std::size_t>& refused(RegistryBase& r) noexcept { return r.refused_; }
    static std::atomic<bool>& listed(RegistryBase& r) noexcept { return r.listed_; }
    static RegistryBase*& next(RegistryBase& r) noexcept { return r.next_registry_; }
    static std::size_t size(const RegistryBase& r) noexcept { return r.size_; }
    static std::string_view key(const RegistryBase& r, const void* v) noexcept { return r.key_(r, v); }
    static std::string_view group(const RegistryBase& r, const void* v) noexcept { return r.group_ != nullptr ? r.group_(r, v) : std::string_view(); }
    static std::string_view refusal(const RegistryBase& r, const void* v) noexcept { return r.refusal_ != nullptr ? r.refusal_(r, v) : std::string_view(); }
};

namespace {

Node g_closed;  // the list head of a registry whose table is made: a registration after it is late
std::atomic<RegistryBase*> g_registries{nullptr};
std::mutex& build_mutex() noexcept {
    static std::mutex m;
    return m;
}

std::string site(const std::source_location& w) { return std::string(w.file_name()) + ":" + std::to_string(w.line()); }

std::string shown(const RegistryBase& r, const void* v) {
    const std::string_view group = Access::group(r, v);
    return group.empty() ? std::string(Access::key(r, v)) : std::string(group) + "/" + std::string(Access::key(r, v));
}

void list_registry(RegistryBase& r) noexcept {
    if (Access::listed(r).exchange(true)) return;
    RegistryBase* head = g_registries.load(std::memory_order_relaxed);
    do Access::next(r) = head;
    while (!g_registries.compare_exchange_weak(head, &r, std::memory_order_release, std::memory_order_relaxed));
}

}  // namespace

void RegistryBase::push(Node& node) noexcept {
    list_registry(*this);
    Node* head = head_.load(std::memory_order_relaxed);
    do {
        if (head == &g_closed) {
            refused_.fetch_add(1, std::memory_order_relaxed);
            emit(Severity::Error, subsystem_, "registry " + std::string(name_) + ": \"" + shown(*this, node.value) + "\" is registered after the registry was read (" + site(node.where) + ")");
            return;
        }
        node.next = head;
    } while (!head_.compare_exchange_weak(head, &node, std::memory_order_release, std::memory_order_relaxed));
}

const void* RegistryBase::table(std::size_t& count) noexcept {
    if (const void* t = table_.load(std::memory_order_acquire); t != nullptr) {
        count = count_;
        return t;
    }
    std::vector<std::string> messages;
    std::string fatal;
    {
        const std::lock_guard<std::mutex> lock(build_mutex());
        if (const void* t = table_.load(std::memory_order_acquire); t != nullptr) {
            count = count_;
            return t;
        }
        Node* list = head_.exchange(&g_closed, std::memory_order_acquire);
        std::size_t n = 0;
        for (const Node* x = list; x != nullptr; x = x->next) ++n;
        // the scratch keeps each node's group and key beside it, so the sort calls no key function
        struct Scratch {
            const Node* node;
            std::string_view group, key;
        };
        Scratch* nodes = n != 0 ? new (std::nothrow) Scratch[n] : nullptr;
        if (n != 0 && nodes == nullptr) {
            fatal = "registry " + std::string(name_) + ": the scratch of " + std::to_string(n) + " entries cannot be allocated; the registry reads as empty";
        } else {
            std::size_t i = 0;
            for (const Node* x = list; x != nullptr; x = x->next) nodes[i++] = Scratch{x, Access::group(*this, x->value), Access::key(*this, x->value)};
            std::sort(nodes, nodes + n, [](const Scratch& a, const Scratch& b) {
                if (a.group != b.group) return a.group < b.group;
                if (a.key != b.key) return a.key < b.key;
                const std::string_view fa = a.node->where.file_name(), fb = b.node->where.file_name();
                if (fa != fb) return fa < fb;
                return a.node->where.line() != b.node->where.line() ? a.node->where.line() < b.node->where.line() : a.node->where.column() < b.node->where.column();
            });
            std::size_t kept = 0;
            const Scratch* last = nullptr;
            for (std::size_t k = 0; k < n; ++k) {
                const Scratch& x = nodes[k];
                if (x.key.empty()) {
                    messages.push_back("registry " + std::string(name_) + ": a registration without a name (" + site(x.node->where) + ")");
                    continue;
                }
                if (const std::string_view why = Access::refusal(*this, x.node->value); !why.empty()) {
                    messages.push_back("registry " + std::string(name_) + ": \"" + shown(*this, x.node->value) + "\" " + std::string(why) + " (" + site(x.node->where) + ")");
                    continue;
                }
                if (last != nullptr && last->group == x.group && last->key == x.key) {
                    messages.push_back("registry " + std::string(name_) + ": \"" + shown(*this, x.node->value) + "\" is registered twice (" + site(last->node->where) + " and " +
                                       site(x.node->where) + "); the first is kept");
                    continue;
                }
                nodes[kept++] = x;
                last = &nodes[kept - 1];
            }
            void* storage = kept != 0 ? ::operator new(kept * size_, std::nothrow) : static_cast<void*>(&g_closed);
            if (storage == nullptr) {
                fatal = "registry " + std::string(name_) + ": the table of " + std::to_string(kept) + " entries cannot be allocated; the registry reads as empty";
                messages.clear();
            } else {
                refused_.fetch_add(messages.size(), std::memory_order_relaxed);
                for (std::size_t k = 0; k < kept; ++k) std::memcpy(static_cast<char*>(storage) + k * size_, nodes[k].node->value, size_);
                count_ = kept;
                table_.store(storage, std::memory_order_release);
                count = kept;
            }
            delete[] nodes;
        }
        if (!fatal.empty()) {
            // a registry whose table cannot be made reads as empty and counts every registration as refused
            refused_.fetch_add(n, std::memory_order_relaxed);
            count_ = 0;
            table_.store(&g_closed, std::memory_order_release);
            count = 0;
        }
    }
    if (!fatal.empty()) emit(Severity::Fatal, subsystem_, fatal);
    for (const std::string& m : messages) emit(Severity::Error, subsystem_, m);
    return table_.load(std::memory_order_acquire);
}

const void* RegistryBase::find(std::string_view group, std::string_view key) noexcept {
    std::size_t n = 0;
    const char* t = static_cast<const char*>(table(n));
    if (key.empty()) return nullptr;
    std::size_t lo = 0, hi = n;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        const void* v = t + mid * size_;
        const std::string_view g = Access::group(*this, v);
        const bool less = g != group ? g < group : Access::key(*this, v) < key;
        if (less) lo = mid + 1;
        else hi = mid;
    }
    if (lo == n) return nullptr;
    const void* v = t + lo * size_;
    return Access::group(*this, v) == group && Access::key(*this, v) == key ? v : nullptr;
}

std::size_t RegistryBase::refused() noexcept {
    std::size_t n = 0;
    (void)table(n);
    return refused_.load(std::memory_order_relaxed);
}

}  // namespace registry_detail

bench_detail::RegistrySample::RegistrySample() noexcept
    : Registry("benchmark entries", "core", [](const std::string_view& name) noexcept { return name; }) {
    registry_detail::Access::listed(*this).store(true, std::memory_order_relaxed);
}

bench_detail::RegistrySample::~RegistrySample() {
    ::operator delete(const_cast<std::string_view*>(all().data()));
}

std::vector<RegistryInfo> registries() {
    std::vector<RegistryInfo> out;
    for (registry_detail::RegistryBase* r = registry_detail::g_registries.load(std::memory_order_acquire); r != nullptr; r = registry_detail::Access::next(*r)) {
        std::size_t n = 0;
        (void)r->table(n);
        out.push_back(RegistryInfo{r->name(), r->subsystem(), n, r->refused()});
    }
    std::sort(out.begin(), out.end(), [](const RegistryInfo& a, const RegistryInfo& b) { return a.name != b.name ? a.name < b.name : a.subsystem < b.subsystem; });
    return out;
}

std::size_t registry_problems() noexcept {
    std::size_t total = 0;
    for (const RegistryInfo& r : registries()) {
        if (r.refused == 0) continue;
        total += r.refused;
        emit(Severity::Error, r.subsystem, "registry " + std::string(r.name) + ": " + std::to_string(r.refused) + " registrations refused");
    }
    if (const std::string twice = module_conflict(); !twice.empty()) {
        emit(Severity::Error, "core", twice);
        ++total;
    }
    return total;
}

namespace {

void docs_registries(std::string& out) {
    out += "# Static registries\n\nGenerated by `jage docs` from the linked registries (manual 02, Static registries).\n\n"
           "| Registry | Subsystem |\n|---|---|\n";
    for (const RegistryInfo& r : registries()) out += "| " + markdown_table_cell(r.name) + " | " + markdown_table_cell(r.subsystem) + " |\n";
}

}  // namespace
}  // namespace jage::core

JAGE_DOCS_SECTION("registries.md", &jage::core::docs_registries);
JAGE_TEST_SCENE_PROBE("registries", "core", [] { return jage::core::registry_problems() == 0; });
