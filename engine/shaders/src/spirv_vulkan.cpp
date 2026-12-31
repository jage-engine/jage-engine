// The Vulkan binding layout of the Spirv target: 1.3 selects, the push block as push constants, the set check and the validator (manual 07).
#include "spirv_vulkan.hpp"

#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#define SPV_ENABLE_UTILITY_CODE
#include <spirv.hpp>

#include "jage/platform/library.hpp"

namespace jage::shaders {
namespace {

constexpr std::uint32_t kHeaderWords = 5;
template <class E> constexpr std::uint32_t u(E e) { return static_cast<std::uint32_t>(e); }

struct Instruction {
    std::size_t at = 0;  // word offset
    std::uint32_t count = 0;
    spv::Op op = spv::OpNop;
};

struct Module {
    std::vector<std::uint32_t> words;
    std::vector<Instruction> ins;
    [[nodiscard]] std::uint32_t word(const Instruction& i, std::size_t n) const { return words[i.at + n]; }
};

bool parse(Module& m) {
    m.ins.clear();
    if (m.words.size() < kHeaderWords || m.words[0] != u(spv::MagicNumber)) return false;
    for (std::size_t at = kHeaderWords; at < m.words.size();) {
        const std::uint32_t count = m.words[at] >> u(spv::WordCountShift);
        if (count == 0 || at + count > m.words.size()) return false;
        m.ins.push_back(Instruction{at, count, static_cast<spv::Op>(m.words[at] & u(spv::OpCodeMask))});
        at += count;
    }
    return true;
}

std::uint32_t opcode_word(spv::Op op, std::size_t count) { return static_cast<std::uint32_t>(count) << u(spv::WordCountShift) | u(op); }

// The module again with words inserted before or after instructions and instructions dropped; `bound` is the new id bound.
struct Edit {
    std::map<std::size_t, std::vector<std::uint32_t>> before, after;
    std::set<std::size_t> dropped;
};
bool rebuild(Module& m, const Edit& e, std::uint32_t bound) {
    std::vector<std::uint32_t> out(m.words.begin(), m.words.begin() + kHeaderWords);
    out[3] = bound;
    for (std::size_t n = 0; n < m.ins.size(); ++n) {
        if (const auto b = e.before.find(n); b != e.before.end()) out.insert(out.end(), b->second.begin(), b->second.end());
        if (!e.dropped.contains(n)) out.insert(out.end(), m.words.begin() + static_cast<std::ptrdiff_t>(m.ins[n].at), m.words.begin() + static_cast<std::ptrdiff_t>(m.ins[n].at + m.ins[n].count));
        if (const auto a = e.after.find(n); a != e.after.end()) out.insert(out.end(), a->second.begin(), a->second.end());
    }
    m.words = std::move(out);
    return parse(m);
}

// SPIR-V 1.3 selects a vector by a vector of conditions; Slang writes a scalar condition there, which only 1.4 allows: splat it.
bool legalize_selects(Module& m, std::string& diagnostics) {
    std::map<std::uint32_t, std::uint32_t> type_of;
    std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> vectors;  // vector type -> component type, count
    std::map<std::uint32_t, std::uint32_t> bool_vectors;                       // count -> type id
    std::uint32_t bool_type = 0;
    std::size_t bool_at = 0;
    for (std::size_t n = 0; n < m.ins.size(); ++n) {
        const Instruction& i = m.ins[n];
        bool has_result = false, has_type = false;
        spv::HasResultAndType(i.op, &has_result, &has_type);
        if (has_result && has_type && i.count >= 3) type_of[m.word(i, 2)] = m.word(i, 1);
        if (i.op == spv::OpTypeBool) { bool_type = m.word(i, 1); bool_at = n; }
        if (i.op == spv::OpTypeVector && i.count == 4) vectors[m.word(i, 1)] = {m.word(i, 2), m.word(i, 3)};
    }
    for (const auto& [type, v] : vectors) if (v.first == bool_type) bool_vectors[v.second] = type;
    Edit e;
    std::uint32_t bound = m.words[3];
    std::vector<std::pair<std::size_t, std::uint32_t>> conditions;  // word offset of the condition, its new id
    for (std::size_t n = 0; n < m.ins.size(); ++n) {
        const Instruction& i = m.ins[n];
        if (i.op != spv::OpSelect || i.count != 6) continue;
        const std::uint32_t condition = m.word(i, 3);
        const auto v = vectors.find(m.word(i, 1));
        const auto ct = type_of.find(condition);
        if (v == vectors.end() || ct == type_of.end() || ct->second != bool_type) continue;
        const std::uint32_t components = v->second.second;
        if (!bool_vectors.contains(components)) {
            bool_vectors[components] = bound;
            std::vector<std::uint32_t>& after = e.after[bool_at];
            after.insert(after.end(), {opcode_word(spv::OpTypeVector, 4), bound++, bool_type, components});
        }
        std::vector<std::uint32_t> splat{opcode_word(spv::OpCompositeConstruct, 3 + components), bool_vectors[components], bound};
        for (std::uint32_t c = 0; c < components; ++c) splat.push_back(condition);
        e.before[n].insert(e.before[n].end(), splat.begin(), splat.end());
        conditions.emplace_back(i.at + 3, bound++);
    }
    if (conditions.empty()) return true;
    if (bool_type == 0) { diagnostics = "error: a select without a bool type in the module\n"; return false; }
    for (const auto& [at, id] : conditions) m.words[at] = id;
    if (!rebuild(m, e, bound)) { diagnostics = "error: the Vulkan layout pass could not rebuild the SPIR-V\n"; return false; }
    return true;
}

// The push block's Uniform block becomes the stage's push constant block; every pointer into it changes storage class with it.
bool push_constants(Module& m, std::uint32_t push_var, std::string& diagnostics) {
    std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> pointers;  // pointer type -> storage class, pointee
    for (const Instruction& i : m.ins) if (i.op == spv::OpTypePointer && i.count == 4) pointers[m.word(i, 1)] = {m.word(i, 2), m.word(i, 3)};
    std::set<std::uint32_t> derived{push_var};
    std::vector<std::size_t> makers;
    for (bool grew = true; grew;) {
        grew = false;
        for (std::size_t n = 0; n < m.ins.size(); ++n) {
            const Instruction& i = m.ins[n];
            const bool chain = i.op == spv::OpAccessChain || i.op == spv::OpInBoundsAccessChain || i.op == spv::OpPtrAccessChain || i.op == spv::OpInBoundsPtrAccessChain || i.op == spv::OpCopyObject;
            if (chain && i.count >= 4 && derived.contains(m.word(i, 3)) && derived.insert(m.word(i, 2)).second) { makers.push_back(n); grew = true; }
        }
    }
    // a use the storage class change cannot follow: function types and merges would need retyping
    for (const Instruction& i : m.ins) {
        std::vector<std::size_t> operands;
        switch (i.op) {
            case spv::OpStore: case spv::OpCopyMemory: case spv::OpCopyMemorySized: case spv::OpReturnValue: operands = {1}; break;
            case spv::OpConvertPtrToU: case spv::OpBitcast: operands = {3}; break;
            case spv::OpPtrEqual: case spv::OpPtrNotEqual: case spv::OpPtrDiff: case spv::OpSelect: operands = {3, 4, 5}; break;
            case spv::OpFunctionCall: for (std::size_t w = 4; w < i.count; ++w) operands.push_back(w); break;
            case spv::OpPhi: for (std::size_t w = 3; w < i.count; w += 2) operands.push_back(w); break;
            default: break;
        }
        for (const std::size_t w : operands)
            if (w < i.count && derived.contains(m.word(i, w))) { diagnostics = "error: the push block gPush is used through a pointer the Vulkan layout cannot turn into a push constant (opcode " + std::to_string(u(i.op)) + "); read its fields directly\n"; return false; }
    }
    Edit e;
    std::uint32_t bound = m.words[3];
    std::map<std::uint32_t, std::uint32_t> twin;  // Uniform pointer type -> its PushConstant twin
    auto twin_of = [&](std::uint32_t uniform_pointer) {
        if (const auto t = twin.find(uniform_pointer); t != twin.end()) return t->second;
        const std::uint32_t pointee = pointers[uniform_pointer].second;
        std::uint32_t id = 0;
        for (const auto& [p, sp] : pointers) if (sp.first == u(spv::StorageClassPushConstant) && sp.second == pointee) id = p;
        if (id == 0) {
            id = bound++;
            for (std::size_t n = 0; n < m.ins.size(); ++n)
                if (m.ins[n].op == spv::OpTypePointer && m.word(m.ins[n], 1) == uniform_pointer) e.after[n].insert(e.after[n].end(), {opcode_word(spv::OpTypePointer, 4), id, static_cast<std::uint32_t>(spv::StorageClassPushConstant), pointee});
        }
        twin[uniform_pointer] = id;
        return id;
    };
    for (std::size_t n = 0; n < m.ins.size(); ++n) {
        const Instruction& i = m.ins[n];
        if (i.op == spv::OpVariable && i.count >= 4 && m.word(i, 2) == push_var) {
            m.words[i.at + 1] = twin_of(m.word(i, 1));
            m.words[i.at + 3] = u(spv::StorageClassPushConstant);
        }
        if (i.op == spv::OpDecorate && i.count >= 3 && m.word(i, 1) == push_var && (m.word(i, 2) == u(spv::DecorationDescriptorSet) || m.word(i, 2) == u(spv::DecorationBinding))) e.dropped.insert(n);
    }
    for (const std::size_t n : makers) {
        const std::uint32_t type = m.word(m.ins[n], 1);
        const auto p = pointers.find(type);
        if (p == pointers.end() || p->second.first != u(spv::StorageClassUniform)) { diagnostics = "error: a pointer into gPush has a type the Vulkan layout pass does not know\n"; return false; }
        m.words[m.ins[n].at + 1] = twin_of(type);
    }
    if (!rebuild(m, e, bound)) { diagnostics = "error: the Vulkan layout pass could not rebuild the SPIR-V\n"; return false; }
    return true;
}

// The validator lives in Slang's slang-glslang library; loaded once and kept for the process.
using ValidateFn = bool (*)(const std::uint32_t*, int);
std::mutex g_validator_mutex;
platform::Library g_validator_library;
ValidateFn g_validate = nullptr;
std::string g_validator_error;

ValidateFn validator_locked(std::string& error) {
    if (g_validate == nullptr && g_validator_error.empty()) {
        std::string why;
        if (!g_validator_library.open(JAGE_SLANG_VALIDATOR_LIBRARY, why)) g_validator_error = why;
        else if ((g_validate = reinterpret_cast<ValidateFn>(g_validator_library.symbol("glslang_validateSPIRV"))) == nullptr) g_validator_error = std::string(JAGE_SLANG_VALIDATOR_LIBRARY) + " has no glslang_validateSPIRV";
    }
    error = g_validator_error;
    return g_validate;
}

}  // namespace

bool validate_spirv(std::span<const std::uint8_t> spirv, std::string& diagnostics) {
    if (spirv.size() < kHeaderWords * 4 || spirv.size() % 4 != 0) { diagnostics = "SPIR-V validation: the code is not a SPIR-V module"; return false; }
    std::vector<std::uint32_t> words(spirv.size() / 4);
    std::memcpy(words.data(), spirv.data(), spirv.size());
    std::lock_guard lock(g_validator_mutex);
    std::string error;
    const ValidateFn validate = validator_locked(error);
    if (validate == nullptr) { diagnostics = "SPIR-V validation: the validator of Slang " JAGE_SLANG_VERSION_TEXT " is not available: " + error; return false; }
    if (!validate(words.data(), static_cast<int>(words.size()))) {
        diagnostics = "SPIR-V validation failed (SPIRV-Tools of Slang " JAGE_SLANG_VERSION_TEXT ", Vulkan environment); the validator printed its finding to the standard error stream";
        return false;
    }
    diagnostics.clear();
    return true;
}

bool vulkan_layout(std::vector<std::uint8_t>& code, std::vector<Binding>& bindings, bool platform_fetch, std::string& diagnostics) {
    Module m;
    m.words.resize(code.size() / 4);
    if (!m.words.empty()) std::memcpy(m.words.data(), code.data(), m.words.size() * 4);
    if (code.size() % 4 != 0 || !parse(m)) { diagnostics = "error: the Vulkan layout pass cannot read the SPIR-V\n"; return false; }
    if (m.words[1] != kVulkanSpirvVersion) { diagnostics = "error: the SPIR-V is version " + std::to_string(m.words[1] >> 16) + "." + std::to_string((m.words[1] >> 8) & 0xFFu) + ", the Vulkan target is 1.3\n"; return false; }
    if (!legalize_selects(m, diagnostics)) return false;
    Binding* push = nullptr;
    for (Binding& b : bindings) if (b.name == "gPush" && b.kind == BindingKind::ConstantBuffer) push = &b;
    std::map<std::uint32_t, std::uint32_t> set_of, binding_of;
    std::set<std::uint32_t> blocks;
    std::map<std::uint32_t, std::uint32_t> pointee_of;
    for (const Instruction& i : m.ins) {
        if (i.op == spv::OpTypePointer && i.count == 4) pointee_of[m.word(i, 1)] = m.word(i, 3);
        if (i.op != spv::OpDecorate || i.count < 3) continue;
        const std::uint32_t target = m.word(i, 1), decoration = m.word(i, 2);
        if (decoration == u(spv::DecorationDescriptorSet) && i.count >= 4) set_of[target] = m.word(i, 3);
        else if (decoration == u(spv::DecorationBinding) && i.count >= 4) binding_of[target] = m.word(i, 3);
        else if (decoration == u(spv::DecorationBlock)) blocks.insert(target);
    }
    std::uint32_t push_var = 0, push_blocks = 0;
    for (const Instruction& i : m.ins) {
        if (i.op != spv::OpVariable || i.count < 4) continue;
        const std::uint32_t id = m.word(i, 2), storage = m.word(i, 3);
        if (storage == u(spv::StorageClassPushConstant)) ++push_blocks;
        if (push != nullptr && storage == u(spv::StorageClassUniform) && set_of.contains(id) && binding_of.contains(id) && set_of[id] == push->set && binding_of[id] == push->slot && blocks.contains(pointee_of[m.word(i, 1)])) push_var = id;
    }
    if (push != nullptr) {
        if (push->size > kVulkanMaxPushConstantBytes) { diagnostics = "error: the push block gPush has " + std::to_string(push->size) + " bytes, Vulkan guarantees " + std::to_string(kVulkanMaxPushConstantBytes) + "\n"; return false; }
        if (push_var != 0 && push_blocks != 0) { diagnostics = "error: gPush and another push constant block in one stage; Vulkan allows one\n"; return false; }
    }
    if (push_var != 0) {
        if (!push_constants(m, push_var, diagnostics)) return false;
        set_of.erase(push_var);
    }
    if (push != nullptr) { push->kind = BindingKind::PushConstant; push->set = 0; push->slot = 0; }
    // sets 0 to 2 only; the tables at their own bindings of set 1, nothing else there
    for (const auto& [id, set] : set_of) {
        if (platform_fetch) break;
        if (set > kVulkanHeapSet) { diagnostics = "error: a resource in descriptor set " + std::to_string(set) + "; the Vulkan layout has sets 0 to 2 (a ParameterBlock opens a set of its own: use a ConstantBuffer)\n"; return false; }
        if (set == kVulkanHeapSet && binding_of[id] > static_cast<std::uint32_t>(VulkanHeap::Other)) { diagnostics = "error: a resource at binding " + std::to_string(binding_of[id]) + " of the heap set 2\n"; return false; }
    }
    for (const Binding& b : bindings) {
        std::uint32_t table = 0;
        const bool is_table = vulkan_table_binding(b.name, table);
        if (b.kind == BindingKind::PushConstant) continue;
        if (is_table != (b.set == kVulkanTableSet) || (is_table && b.slot != table) || (!platform_fetch && b.set >= kVulkanHeapSet)) {
            diagnostics = "error: " + b.name + " is in set " + std::to_string(b.set) + " binding " + std::to_string(b.slot) + "; the Vulkan layout keeps the shader's parameters in set 0, the handle tables at their bindings of set 1 and the heap in set 2\n";
            return false;
        }
    }
    code.resize(m.words.size() * 4);
    std::memcpy(code.data(), m.words.data(), code.size());
    return true;
}

void invariant_position(std::vector<std::uint8_t>& code) {
    Module m;
    m.words.resize(code.size() / 4);
    if (!m.words.empty()) std::memcpy(m.words.data(), code.data(), m.words.size() * 4);
    if (code.size() % 4 != 0 || !parse(m)) return;
    std::set<std::uint64_t> invariant;
    for (const Instruction& i : m.ins) {
        if (i.op == spv::OpDecorate && i.count == 3 && m.word(i, 2) == u(spv::DecorationInvariant)) invariant.insert(std::uint64_t{m.word(i, 1)} << 32 | 0xFFFFFFFFu);
        if (i.op == spv::OpMemberDecorate && i.count == 4 && m.word(i, 3) == u(spv::DecorationInvariant)) invariant.insert(std::uint64_t{m.word(i, 1)} << 32 | m.word(i, 2));
    }
    Edit e;
    for (std::size_t n = 0; n < m.ins.size(); ++n) {
        const Instruction& i = m.ins[n];
        if (i.op == spv::OpDecorate && i.count == 4 && m.word(i, 2) == u(spv::DecorationBuiltIn) && m.word(i, 3) == u(spv::BuiltInPosition) && !invariant.contains(std::uint64_t{m.word(i, 1)} << 32 | 0xFFFFFFFFu))
            e.after[n] = {opcode_word(spv::OpDecorate, 3), m.word(i, 1), u(spv::DecorationInvariant)};
        if (i.op == spv::OpMemberDecorate && i.count == 5 && m.word(i, 3) == u(spv::DecorationBuiltIn) && m.word(i, 4) == u(spv::BuiltInPosition) && !invariant.contains(std::uint64_t{m.word(i, 1)} << 32 | m.word(i, 2)))
            e.after[n] = {opcode_word(spv::OpMemberDecorate, 4), m.word(i, 1), m.word(i, 2), u(spv::DecorationInvariant)};
    }
    if (e.after.empty() || !rebuild(m, e, m.words[3])) return;
    code.resize(m.words.size() * 4);
    std::memcpy(code.data(), m.words.data(), code.size());
}

SpirvComputeStats spirv_compute_stats(std::span<const std::uint32_t> words) noexcept {
    SpirvComputeStats stats;
    if (words.size() < kHeaderWords || words[0] != u(spv::MagicNumber)) return stats;
    struct TypeInfo {
        spv::Op op = spv::OpNop;
        std::uint32_t a = 0, b = 0;  // scalar bits, vector (elem, count), matrix (col, cols), array (elem, len_id), pointer (storage, pointee), image (sampled, 0)
        std::vector<std::uint32_t> members;
    };
    std::map<std::uint32_t, TypeInfo> types;
    std::map<std::uint32_t, std::uint64_t> constants;
    std::map<std::uint32_t, std::uint32_t> array_stride;
    std::map<std::uint32_t, std::uint32_t> descriptor_set;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> member_offset;
    std::set<std::uint32_t> buffer_blocks;
    struct VarInfo { std::uint32_t ptr_type = 0, storage = 0; };
    std::map<std::uint32_t, VarInfo> module_vars;
    std::vector<std::uint32_t> entry_funcs;
    std::set<std::uint32_t> entry_iface;
    std::map<std::uint32_t, std::vector<std::uint32_t>> fn_calls;
    std::map<std::uint32_t, std::set<std::uint32_t>> fn_uses;
    std::uint32_t cur_fn = 0;
    for (std::size_t at = kHeaderWords; at < words.size();) {
        const std::uint32_t count = words[at] >> u(spv::WordCountShift);
        if (count == 0 || at + count > words.size()) return stats;
        const auto op = static_cast<spv::Op>(words[at] & u(spv::OpCodeMask));
        auto w = [&](std::size_t n) { return words[at + n]; };
        if (op == spv::OpEntryPoint && count >= 4) {
            entry_funcs.push_back(w(2));
            // Skip null-terminated UTF-8 name starting at word 3 to reach interface variable IDs.
            std::size_t idx = 3;
            while (idx < count) {
                const std::uint32_t word = w(idx++);
                if ((word & 0xFFu) == 0 || ((word >> 8) & 0xFFu) == 0 || ((word >> 16) & 0xFFu) == 0 || ((word >> 24) & 0xFFu) == 0) break;
            }
            while (idx < count) entry_iface.insert(w(idx++));
        } else if (op == spv::OpFunction && count >= 3) {
            cur_fn = w(2);
        } else if (op == spv::OpFunctionEnd) {
            cur_fn = 0;
        } else if (cur_fn != 0) {
            if (op == spv::OpFunctionCall && count >= 4) fn_calls[cur_fn].push_back(w(3));
            bool has_result = false, has_type = false;
            spv::HasResultAndType(op, &has_result, &has_type);
            const std::size_t first_op = 1u + (has_type ? 1u : 0u) + (has_result ? 1u : 0u);
            for (std::size_t k = first_op; k < count; ++k) fn_uses[cur_fn].insert(w(k));
        } else if (op == spv::OpTypeBool && count >= 2) types[w(1)] = {op, 32, 0, {}};
        else if (op == spv::OpTypeInt && count >= 4) types[w(1)] = {op, w(2), w(3), {}};
        else if (op == spv::OpTypeFloat && count >= 3) types[w(1)] = {op, w(2), 0, {}};
        else if (op == spv::OpTypeImage && count >= 8) types[w(1)] = {op, w(7), 0, {}};
        else if ((op == spv::OpTypeVector || op == spv::OpTypeMatrix || op == spv::OpTypeArray || op == spv::OpTypePointer) && count >= 4)
            types[w(1)] = {op, w(2), w(3), {}};
        else if (op == spv::OpTypeStruct && count >= 2) {
            TypeInfo info{op, 0, 0, {}};
            for (std::size_t m = 2; m < count; ++m) info.members.push_back(w(m));
            types[w(1)] = std::move(info);
        } else if ((op == spv::OpConstant || op == spv::OpSpecConstant) && count >= 4) {
            std::uint64_t val = w(3);
            if (count >= 5) val |= static_cast<std::uint64_t>(w(4)) << 32;
            constants[w(2)] = val;
        } else if (op == spv::OpDecorate && count >= 3) {
            if (w(2) == u(spv::DecorationArrayStride) && count >= 4) array_stride[w(1)] = w(3);
            else if (w(2) == u(spv::DecorationDescriptorSet) && count >= 4) descriptor_set[w(1)] = w(3);
            else if (w(2) == u(spv::DecorationBufferBlock)) buffer_blocks.insert(w(1));
        } else if (op == spv::OpMemberDecorate && count >= 5 && w(3) == u(spv::DecorationOffset)) {
            member_offset[{w(1), w(2)}] = w(4);
        } else if (op == spv::OpVariable && count >= 4) {
            module_vars[w(2)] = VarInfo{w(1), w(3)};
        }
        at += count;
    }
    // Walk reachable functions from OpEntryPoint so dead module globals are excluded.
    std::set<std::uint32_t> live_vars;
    if (!entry_funcs.empty()) {
        std::set<std::uint32_t> visited;
        std::vector<std::uint32_t> stack = entry_funcs;
        while (!stack.empty()) {
            const std::uint32_t fn = stack.back();
            stack.pop_back();
            if (!visited.insert(fn).second) continue;
            if (const auto uit = fn_uses.find(fn); uit != fn_uses.end())
                for (const std::uint32_t id : uit->second) if (module_vars.contains(id)) live_vars.insert(id);
            if (const auto cit = fn_calls.find(fn); cit != fn_calls.end())
                for (const std::uint32_t callee : cit->second) stack.push_back(callee);
        }
    } else {
        for (const auto& [id, v] : module_vars) { (void)v; live_vars.insert(id); }
    }
    constexpr std::uint64_t kCap = 0xFFFFFFFFull;
    auto sat_add = [](std::uint64_t a, std::uint64_t b) -> std::uint64_t { return a >= kCap || b >= kCap - a ? kCap : a + b; };
    auto sat_mul = [](std::uint64_t a, std::uint64_t b) -> std::uint64_t { return a == 0 || b == 0 ? 0 : (a > kCap / b ? kCap : a * b); };
    auto align_up = [&](std::uint64_t v, std::uint64_t a) -> std::uint64_t {
        if (a <= 1) return v;
        const std::uint64_t rem = v % a;
        return rem == 0 ? v : sat_add(v, a - rem);
    };
    struct Layout { std::uint64_t size = 0, align = 1; };
    auto type_layout = [&](auto&& self, std::uint32_t id, int depth) -> Layout {
        if (depth > 32) return {};
        const auto it = types.find(id);
        if (it == types.end()) return {};
        const TypeInfo& t = it->second;
        if (t.op == spv::OpTypeBool || t.op == spv::OpTypeInt || t.op == spv::OpTypeFloat) {
            const std::uint64_t s = (static_cast<std::uint64_t>(t.a) + 7u) / 8u;
            return {s, std::max<std::uint64_t>(1, s)};
        }
        if (t.op == spv::OpTypeVector) {
            const Layout c = self(self, t.a, depth + 1);
            const std::uint64_t align_n = t.b == 3 ? 4u : t.b;
            return {sat_mul(c.size, t.b), sat_mul(c.align, align_n)};
        }
        if (t.op == spv::OpTypeMatrix) {
            const Layout col = self(self, t.a, depth + 1);
            const std::uint64_t stride = align_up(col.size, col.align);
            return {sat_mul(stride, t.b), col.align};
        }
        if (t.op == spv::OpTypeArray) {
            const auto c = constants.find(t.b);
            if (c == constants.end()) return {};
            const Layout elem = self(self, t.a, depth + 1);
            const auto s = array_stride.find(id);
            const std::uint64_t stride = s != array_stride.end() ? s->second : align_up(elem.size, elem.align);
            return {sat_mul(stride, c->second), elem.align};
        }
        if (t.op == spv::OpTypeStruct) {
            std::uint64_t end = 0, max_align = 1;
            for (std::uint32_t idx = 0; idx < t.members.size(); ++idx) {
                const Layout m = self(self, t.members[idx], depth + 1);
                max_align = std::max(max_align, m.align);
                if (const auto mo = member_offset.find({id, idx}); mo != member_offset.end()) {
                    end = std::max(end, sat_add(static_cast<std::uint64_t>(mo->second), m.size));
                } else {
                    end = sat_add(align_up(end, m.align), m.size);
                }
            }
            return {align_up(end, max_align), max_align};
        }
        return {};
    };
    auto unwrap_array = [&](std::uint32_t type_id, std::uint64_t& mult) -> std::uint32_t {
        mult = 1;
        for (int depth = 0; depth < 16; ++depth) {
            const auto it = types.find(type_id);
            if (it == types.end() || it->second.op != spv::OpTypeArray) break;
            const auto c = constants.find(it->second.b);
            mult = sat_mul(mult, c != constants.end() ? c->second : 1u);
            type_id = it->second.a;
        }
        return type_id;
    };
    std::uint64_t total_shared = 0, total_sb = 0, total_img = 0;
    for (const std::uint32_t var_id : live_vars) {
        const auto vit = module_vars.find(var_id);
        if (vit == module_vars.end()) continue;
        const VarInfo& v = vit->second;
        const auto pit = types.find(v.ptr_type);
        if (pit == types.end() || pit->second.op != spv::OpTypePointer) continue;
        const std::uint32_t pointee = pit->second.b;
        if (v.storage == u(spv::StorageClassWorkgroup)) {
            total_shared = sat_add(total_shared, type_layout(type_layout, pointee, 0).size);
            continue;
        }
        // Exclude Set 1 bindless handle tables and Set 2 descriptor heap from per-stage compute counts.
        if (const auto sit = descriptor_set.find(var_id); sit != descriptor_set.end() && (sit->second == kVulkanTableSet || sit->second == kVulkanHeapSet)) continue;
        std::uint64_t mult = 1;
        const std::uint32_t elem_type = unwrap_array(pointee, mult);
        if (v.storage == u(spv::StorageClassStorageBuffer) || (v.storage == u(spv::StorageClassUniform) && buffer_blocks.contains(elem_type))) {
            total_sb = sat_add(total_sb, mult);
        } else if (v.storage == u(spv::StorageClassUniformConstant)) {
            const auto tit = types.find(elem_type);
            if (tit != types.end() && tit->second.op == spv::OpTypeImage && tit->second.a == 2u) total_img = sat_add(total_img, mult);
        }
    }
    stats.shared_bytes = static_cast<std::uint32_t>(total_shared);
    stats.storage_buffers = static_cast<std::uint32_t>(total_sb);
    stats.storage_images = static_cast<std::uint32_t>(total_img);
    return stats;
}

}  // namespace jage::shaders
