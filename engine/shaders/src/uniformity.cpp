// Uniformity pass: a SPIR-V taint analysis to a fixed point for descriptor indices that vary within a draw.
#include <algorithm>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define SPV_ENABLE_UTILITY_CODE
#include <spirv.hpp>

#include "jage/shaders/compiler.hpp"

namespace jage::shaders {
namespace {

// NonSemantic.Shader.DebugInfo.100 instruction numbers
constexpr std::uint32_t kDebugFunction = 20, kDebugLexicalBlock = 21, kDebugScope = 23, kDebugNoScope = 24, kDebugInlinedAt = 25, kDebugSource = 35, kDebugLine = 103, kDebugNoLine = 104;

struct Instruction {
    spv::Op op = spv::OpNop;
    std::uint32_t pos = 0;     // first word after the opcode word
    std::uint32_t count = 0;   // words after the opcode word
    std::uint32_t type = 0, result = 0;
    std::uint32_t operands = 0;  // index of the first operand after type and result
    int block = -1, func = -1;
    std::uint32_t scope = 0, inlined = 0;   // debug scope in effect
    std::string_view file;                  // debug line in effect
    std::uint32_t line = 0;
};

struct Block {
    std::uint32_t label = 0;
    std::size_t first = 0, last = 0;  // instruction range, last is the terminator
    std::vector<std::uint32_t> successors;
    std::uint32_t merge = 0, continue_target = 0;
    bool loop_header = false;
    int func = -1;
};

struct Function {
    std::uint32_t id = 0;
    std::vector<std::uint32_t> params;
    std::vector<int> blocks;
};

struct Loop { int header = -1; std::uint32_t merge = 0, continue_target = 0; std::vector<char> body; std::size_t size = 0; };

std::string_view base_name(std::string_view path) {
    const auto slash = path.find_last_of("/\\");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

class Pass {
public:
    explicit Pass(std::span<const std::uint32_t> w) : w_(w) {}

    bool parse() {
        if (w_.size() < 5 || w_[0] != spv::MagicNumber) return false;
        bound_ = w_[3];
        tainted_.assign(bound_, 0);
        memory_.assign(bound_, 0);
        root_.assign(bound_, 0);
        def_.assign(bound_, -1);
        int func = -1, block = -1;
        std::uint32_t scope = 0, inlined = 0, line = 0;
        std::string_view file;
        for (std::size_t i = 5; i < w_.size();) {
            const std::uint32_t wc = w_[i] >> 16;
            if (wc == 0 || i + wc > w_.size()) return false;
            Instruction in;
            in.op = static_cast<spv::Op>(w_[i] & 0xFFFFu);
            in.pos = static_cast<std::uint32_t>(i + 1);
            in.count = wc - 1;
            bool has_result = false, has_type = false;
            spv::HasResultAndType(in.op, &has_result, &has_type);
            std::uint32_t o = 0;
            if (has_type && o < in.count) in.type = w_[in.pos + o++];
            if (has_result && o < in.count) in.result = w_[in.pos + o++];
            in.operands = o;
            if (in.result >= bound_) return false;
            in.func = func;
            const std::size_t index = code_.size();
            switch (in.op) {
                case spv::OpString: strings_[in.result] = literal(in.pos + 1, in.count - 1); break;
                case spv::OpExtInstImport: if (literal(in.pos + 1, in.count - 1) == "NonSemantic.Shader.DebugInfo.100") debug_set_ = in.result; break;
                case spv::OpConstant: if (in.count >= 3) constants_[in.result] = w_[in.pos + 2]; break;
                case spv::OpTypeInt: if (in.count >= 2) int_width_[in.result] = w_[in.pos + 1]; break;
                case spv::OpTypeImage: if (in.count >= 7) image_types_[in.result] = w_[in.pos + 6] == 2 ? "storage texture" : "texture"; break;
                case spv::OpTypeSampler: image_types_[in.result] = "sampler"; break;
                case spv::OpTypeSampledImage: image_types_[in.result] = "texture"; break;
                case spv::OpTypeAccelerationStructureKHR: image_types_[in.result] = "acceleration structure"; break;
                case spv::OpTypeArray: case spv::OpTypeRuntimeArray: if (in.count >= 2) array_element_[in.result] = w_[in.pos + 1]; break;
                case spv::OpTypePointer: if (in.count >= 3) pointer_[in.result] = {w_[in.pos + 1], w_[in.pos + 2]}; break;
                case spv::OpDecorate:
                    if (in.count >= 2) {
                        const auto d = static_cast<spv::Decoration>(w_[in.pos + 1]);
                        if (d == spv::DecorationNonUniform) non_uniform_.insert(w_[in.pos]);
                        else if (d == spv::DecorationBlock || d == spv::DecorationBufferBlock) blocks_structs_.insert(w_[in.pos]);
                    }
                    break;
                case spv::OpVariable: if (in.count >= 3) variable_storage_[in.result] = w_[in.pos + 2]; break;
                case spv::OpFunction: func = static_cast<int>(functions_.size()); functions_.push_back(Function{in.result, {}, {}}); function_of_[in.result] = func; in.func = func; break;
                case spv::OpFunctionParameter: if (func >= 0) functions_[static_cast<std::size_t>(func)].params.push_back(in.result); break;
                case spv::OpFunctionEnd: func = -1; block = -1; break;
                case spv::OpLabel:
                    block = static_cast<int>(blocks_.size());
                    blocks_.push_back(Block{in.result, index, index, {}, 0, 0, false, func});
                    block_of_label_[in.result] = block;
                    if (func >= 0) functions_[static_cast<std::size_t>(func)].blocks.push_back(block);
                    break;
                case spv::OpLine: if (in.count >= 2) { auto s = strings_.find(w_[in.pos]); file = s != strings_.end() ? base_name(s->second) : std::string_view{}; line = w_[in.pos + 1]; } break;
                case spv::OpNoLine: file = {}; line = 0; break;
                case spv::OpExtInst:
                    if (debug_set_ != 0 && in.count >= 4 && w_[in.pos + 2] == debug_set_) {
                        const std::uint32_t inst = w_[in.pos + 3], a = in.pos + 4, n = in.count - 4;
                        auto arg = [&](std::uint32_t k) { return k < n ? w_[a + k] : 0u; };
                        if (inst == kDebugScope) {
                            // back in a scope: its last line holds again (Slang does not repeat it)
                            scope = arg(0); inlined = arg(1);
                            const auto last = scope_line_.find((static_cast<std::uint64_t>(scope) << 32) | inlined);
                            if (last != scope_line_.end()) { file = last->second.first; line = last->second.second; }
                            else { file = {}; line = 0; }
                        }
                        else if (inst == kDebugNoScope) { scope = 0; inlined = 0; }
                        else if (inst == kDebugLine) { file = source_file(arg(0)); line = constant(arg(1)); scope_line_[(static_cast<std::uint64_t>(scope) << 32) | inlined] = {file, line}; }
                        else if (inst == kDebugNoLine) { file = {}; line = 0; }
                        else if (inst == kDebugSource) debug_source_[in.result] = arg(0);
                        else if (inst == kDebugFunction) scope_source_[in.result] = arg(2);
                        else if (inst == kDebugLexicalBlock) scope_source_[in.result] = arg(0);
                        else if (inst == kDebugInlinedAt) inlined_at_[in.result] = {constant(arg(0)), arg(1), arg(2)};
                        in.op = spv::OpNop;  // debug instructions carry no values
                    }
                    break;
                default: break;
            }
            in.block = block;
            in.scope = scope; in.inlined = inlined; in.file = file; in.line = line;
            if (block >= 0) {
                Block& b = blocks_[static_cast<std::size_t>(block)];
                b.last = index;
                switch (in.op) {
                    case spv::OpSelectionMerge: b.merge = w_[in.pos]; break;
                    case spv::OpLoopMerge: b.merge = w_[in.pos]; b.continue_target = w_[in.pos + 1]; b.loop_header = true; break;
                    case spv::OpBranch: b.successors = {w_[in.pos]}; break;
                    case spv::OpBranchConditional: b.successors = {w_[in.pos + 1], w_[in.pos + 2]}; break;
                    case spv::OpSwitch: {
                        b.successors = {w_[in.pos + 1]};
                        const auto width = int_width_.find(type_of(w_[in.pos]));
                        const std::uint32_t step = (width != int_width_.end() && width->second == 64) ? 3 : 2;
                        for (std::uint32_t k = 2; k + step - 1 < in.count; k += step) b.successors.push_back(w_[in.pos + k + step - 1]);
                        break;
                    }
                    default: break;
                }
            }
            if (in.result != 0) def_[in.result] = static_cast<int>(index);
            code_.push_back(in);
            i += wc;
        }
        for (Block& b : blocks_) {
            std::sort(b.successors.begin(), b.successors.end());
            b.successors.erase(std::unique(b.successors.begin(), b.successors.end()), b.successors.end());
        }
        // pointer roots: variables, pointer parameters, access chains and copies of them
        for (const Instruction& in : code_) {
            if (in.result == 0) continue;
            if (in.op == spv::OpVariable || in.op == spv::OpFunctionParameter) root_[in.result] = in.result;
            else if ((in.op == spv::OpAccessChain || in.op == spv::OpInBoundsAccessChain || in.op == spv::OpPtrAccessChain || in.op == spv::OpInBoundsPtrAccessChain || in.op == spv::OpCopyObject) && in.operands < in.count) {
                const std::uint32_t base = w_[in.pos + in.operands];
                if (base < bound_) root_[in.result] = root_[base];
            }
        }
        build_loops();
        return true;
    }

    std::vector<NonUniformAccess> run() {
        block_control_.assign(blocks_.size(), 0);
        phi_control_.assign(blocks_.size(), 0);
        function_control_.assign(functions_.size(), 0);
        function_return_.assign(functions_.size(), 0);
        loop_divergent_.assign(loops_.size(), 0);
        for (const Instruction& in : code_)
            if (in.op == spv::OpVariable && in.count >= 3 && w_[in.pos + 2] == spv::StorageClassInput) tainted_[in.result] = 1;
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t i = 0; i < code_.size(); ++i) changed |= step(code_[i]);
            changed |= control();
        }
        return sinks();
    }

private:
    std::string literal(std::uint32_t pos, std::uint32_t words) const {
        std::string s;
        for (std::uint32_t k = 0; k < words; ++k) {
            const std::uint32_t v = w_[pos + k];
            for (int b = 0; b < 4; ++b) { const char c = static_cast<char>((v >> (8 * b)) & 0xFFu); if (c == 0) return s; s.push_back(c); }
        }
        return s;
    }
    std::uint32_t constant(std::uint32_t id) const { const auto it = constants_.find(id); return it != constants_.end() ? it->second : 0u; }
    std::string_view source_file(std::uint32_t source) const {
        const auto s = debug_source_.find(source);
        if (s == debug_source_.end()) return {};
        const auto str = strings_.find(s->second);
        return str != strings_.end() ? base_name(str->second) : std::string_view{};
    }
    std::uint32_t type_of(std::uint32_t id) const { return id < bound_ && def_[id] >= 0 ? code_[static_cast<std::size_t>(def_[id])].type : 0u; }
    bool is(std::uint32_t id) const { return id < bound_ && tainted_[id] != 0; }
    bool mark(std::uint32_t id) { if (id == 0 || id >= bound_ || tainted_[id] != 0) return false; tainted_[id] = 1; return true; }
    bool mark_memory(std::uint32_t pointer) {
        if (pointer == 0 || pointer >= bound_) return false;
        const std::uint32_t r = root_[pointer] != 0 ? root_[pointer] : pointer;
        if (memory_[r] != 0) return false;
        memory_[r] = 1;
        return true;
    }
    bool pointer_tainted(std::uint32_t pointer) const {
        if (pointer == 0 || pointer >= bound_) return false;
        return tainted_[pointer] != 0 || (root_[pointer] != 0 && memory_[root_[pointer]] != 0);
    }
    bool controlled(const Instruction& in) const {
        return in.block >= 0 && (block_control_[static_cast<std::size_t>(in.block)] != 0 || (in.func >= 0 && function_control_[static_cast<std::size_t>(in.func)] != 0));
    }

    // Is operand k (after type and result) an id? Literal operands are skipped.
    bool id_operand(const Instruction& in, std::uint32_t k) const {
        switch (in.op) {
            case spv::OpCompositeExtract: return k == 0;
            case spv::OpCompositeInsert: case spv::OpVectorShuffle: return k <= 1;
            case spv::OpExtInst: return k >= 2;
            case spv::OpLoad: return k == 0;
            case spv::OpImageSampleImplicitLod: case spv::OpImageSampleExplicitLod: case spv::OpImageSampleProjImplicitLod: case spv::OpImageSampleProjExplicitLod:
            case spv::OpImageFetch: case spv::OpImageRead:
                return k != 2;
            case spv::OpImageSampleDrefImplicitLod: case spv::OpImageSampleDrefExplicitLod: case spv::OpImageSampleProjDrefImplicitLod: case spv::OpImageSampleProjDrefExplicitLod:
            case spv::OpImageGather: case spv::OpImageDrefGather:
                return k != 3;
            case spv::OpGroupNonUniformIAdd: case spv::OpGroupNonUniformFAdd: case spv::OpGroupNonUniformIMul: case spv::OpGroupNonUniformFMul:
            case spv::OpGroupNonUniformSMin: case spv::OpGroupNonUniformUMin: case spv::OpGroupNonUniformFMin: case spv::OpGroupNonUniformSMax:
            case spv::OpGroupNonUniformUMax: case spv::OpGroupNonUniformFMax: case spv::OpGroupNonUniformBitwiseAnd: case spv::OpGroupNonUniformBitwiseOr:
            case spv::OpGroupNonUniformBitwiseXor: case spv::OpGroupNonUniformLogicalAnd: case spv::OpGroupNonUniformLogicalOr: case spv::OpGroupNonUniformLogicalXor:
                return k != 1;
            default: return true;
        }
    }
    // the subgroup instructions with a GroupOperation operand (reduce, scans, clustered reduce)
    static bool group_operation(spv::Op op) {
        return (op >= spv::OpGroupNonUniformIAdd && op <= spv::OpGroupNonUniformLogicalXor) || op == spv::OpGroupNonUniformBallotBitCount;
    }
    static bool uniformizing(spv::Op op) {
        switch (op) {
            case spv::OpGroupNonUniformBroadcast: case spv::OpGroupNonUniformBroadcastFirst: case spv::OpGroupNonUniformAll:
            case spv::OpGroupNonUniformAny: case spv::OpGroupNonUniformAllEqual: case spv::OpGroupNonUniformBallot:
            case spv::OpSubgroupFirstInvocationKHR:
                return true;
            default: return false;
        }
    }
    static bool atomic(spv::Op op) {
        return (op >= spv::OpAtomicLoad && op <= spv::OpAtomicXor) || op == spv::OpAtomicFlagTestAndSet || op == spv::OpAtomicFMinEXT || op == spv::OpAtomicFMaxEXT || op == spv::OpAtomicFAddEXT;
    }

    bool step(const Instruction& in) {
        if (in.func < 0 || in.op == spv::OpNop) return false;
        bool changed = false;
        switch (in.op) {
            case spv::OpStore: case spv::OpAtomicStore: {
                const std::uint32_t ptr = w_[in.pos];
                const std::uint32_t value = in.op == spv::OpStore ? w_[in.pos + 1] : (in.count >= 4 ? w_[in.pos + 3] : 0u);
                if (is(value) || controlled(in)) changed |= mark_memory(ptr);
                return changed;
            }
            case spv::OpCopyMemory:
                if (pointer_tainted(w_[in.pos + 1]) || controlled(in)) changed |= mark_memory(w_[in.pos]);
                return changed;
            case spv::OpReturnValue:
                if ((is(w_[in.pos]) || controlled(in)) && function_return_[static_cast<std::size_t>(in.func)] == 0) { function_return_[static_cast<std::size_t>(in.func)] = 1; changed = true; }
                return changed;
            case spv::OpFunctionCall: return call(in);
            default: break;
        }
        if (in.type == 0 || in.result == 0 || is(in.result)) return false;
        // per-lane subgroup results are sources even of uniform operands: elected lane, own ballot bit, scans
        if (in.op == spv::OpGroupNonUniformElect || in.op == spv::OpGroupNonUniformInverseBallot) return mark(in.result);
        if (group_operation(in.op) && in.operands + 1 < in.count) return w_[in.pos + in.operands + 1] == spv::GroupOperationReduce ? false : mark(in.result);
        if (uniformizing(in.op)) return false;
        if (atomic(in.op)) return mark(in.result);
        switch (in.op) {
            case spv::OpVariable:
                if (in.count >= 4 && is(w_[in.pos + 3])) changed |= mark_memory(in.result);
                return changed;
            case spv::OpFunctionParameter: return false;  // set by call()
            case spv::OpLoad: return pointer_tainted(w_[in.pos + in.operands]) ? mark(in.result) : false;
            case spv::OpPhi:
                if (in.block >= 0 && phi_control_[static_cast<std::size_t>(in.block)] != 0) return mark(in.result);
                for (std::uint32_t k = in.operands; k + 1 < in.count; k += 2) if (is(w_[in.pos + k])) return mark(in.result);
                return false;
            default: break;
        }
        for (std::uint32_t k = in.operands; k < in.count; ++k) {
            if (!id_operand(in, k - in.operands)) continue;
            const std::uint32_t id = w_[in.pos + k];
            if (is(id) || (memory_operand(in.op) && pointer_tainted(id))) return mark(in.result);
        }
        return false;
    }
    static bool memory_operand(spv::Op op) { return op == spv::OpAccessChain || op == spv::OpInBoundsAccessChain || op == spv::OpPtrAccessChain || op == spv::OpInBoundsPtrAccessChain || op == spv::OpCopyObject; }

    bool call(const Instruction& in) {
        bool changed = false;
        const std::uint32_t callee_id = w_[in.pos + in.operands];
        const auto f = function_of_.find(callee_id);
        const std::uint32_t args = in.count - in.operands - 1;
        if (f == function_of_.end()) {
            for (std::uint32_t k = 0; k < args; ++k) if (is(w_[in.pos + in.operands + 1 + k])) return in.result != 0 ? mark(in.result) : false;
            return false;
        }
        const auto callee = static_cast<std::size_t>(f->second);
        Function& fn = functions_[callee];
        if (controlled(in) && function_control_[callee] == 0) { function_control_[callee] = 1; changed = true; }
        for (std::uint32_t k = 0; k < args && k < fn.params.size(); ++k) {
            const std::uint32_t arg = w_[in.pos + in.operands + 1 + k], param = fn.params[k];
            if (is(arg)) changed |= mark(param);
            if (pointer_tainted(arg) && memory_[param] == 0) { memory_[param] = 1; changed = true; }
            if (memory_[param] != 0) changed |= mark_memory(arg);  // the callee stored tainted data through the pointer
        }
        if (function_return_[callee] != 0 && in.result != 0) changed |= mark(in.result);
        return changed;
    }

    // Divergent control: a branch or switch on a tainted value.
    bool control() {
        bool changed = false;
        for (std::size_t b = 0; b < blocks_.size(); ++b) {
            const Block& blk = blocks_[b];
            const Instruction& term = code_[blk.last];
            std::uint32_t condition = 0;
            if (term.op == spv::OpBranchConditional || term.op == spv::OpSwitch) condition = w_[term.pos];
            if (condition == 0 || !is(condition)) continue;
            const int loop = innermost_loop(static_cast<int>(b));
            if (blk.loop_header) {
                changed |= diverge_loop(loop_of_header(static_cast<int>(b)));
                continue;
            }
            // the construct: from the targets up to the merge, without leaving the enclosing loop
            std::vector<std::uint32_t> stops;
            if (blk.merge != 0) stops.push_back(blk.merge);
            if (loop >= 0) { stops.push_back(loops_[static_cast<std::size_t>(loop)].merge); stops.push_back(loops_[static_cast<std::size_t>(loop)].continue_target); }
            std::vector<char> seen(blocks_.size(), 0);
            std::vector<int> stack;
            for (std::uint32_t s : blk.successors) {
                const auto t = block_of_label_.find(s);
                if (t == block_of_label_.end()) continue;
                if (std::find(stops.begin(), stops.end(), s) != stops.end()) {
                    if (loop >= 0 && s == loops_[static_cast<std::size_t>(loop)].merge) changed |= diverge_loop(loop);  // a lane-dependent break
                    else changed |= set(phi_control_, static_cast<std::size_t>(t->second));
                    continue;
                }
                stack.push_back(t->second);
            }
            while (!stack.empty()) {
                const int c = stack.back();
                stack.pop_back();
                if (seen[static_cast<std::size_t>(c)] != 0) continue;
                seen[static_cast<std::size_t>(c)] = 1;
                changed |= set(block_control_, static_cast<std::size_t>(c));
                for (std::uint32_t s : blocks_[static_cast<std::size_t>(c)].successors) {
                    const auto t = block_of_label_.find(s);
                    if (t == block_of_label_.end()) continue;
                    if (std::find(stops.begin(), stops.end(), s) != stops.end()) {
                        if (loop >= 0 && s == loops_[static_cast<std::size_t>(loop)].merge) changed |= diverge_loop(loop);
                        else changed |= set(phi_control_, static_cast<std::size_t>(t->second));
                        continue;
                    }
                    stack.push_back(t->second);
                }
            }
            if (blk.merge != 0) {
                const auto m = block_of_label_.find(blk.merge);
                if (m != block_of_label_.end()) changed |= set(phi_control_, static_cast<std::size_t>(m->second));
            }
        }
        return changed;
    }
    static bool set(std::vector<char>& v, std::size_t i) { if (v[i] != 0) return false; v[i] = 1; return true; }
    bool diverge_loop(int loop) {
        if (loop < 0 || loop_divergent_[static_cast<std::size_t>(loop)] != 0) return false;
        loop_divergent_[static_cast<std::size_t>(loop)] = 1;
        const Loop& l = loops_[static_cast<std::size_t>(loop)];
        for (std::size_t b = 0; b < blocks_.size(); ++b) if (l.body[b] != 0) block_control_[b] = 1;
        phi_control_[static_cast<std::size_t>(l.header)] = 1;
        const auto m = block_of_label_.find(l.merge);
        if (m != block_of_label_.end()) phi_control_[static_cast<std::size_t>(m->second)] = 1;
        return true;
    }

    void build_loops() {
        for (std::size_t b = 0; b < blocks_.size(); ++b) {
            if (!blocks_[b].loop_header) continue;
            Loop l;
            l.header = static_cast<int>(b);
            l.merge = blocks_[b].merge;
            l.continue_target = blocks_[b].continue_target;
            l.body.assign(blocks_.size(), 0);
            l.body[b] = 1;
            std::vector<int> stack;
            auto push = [&](std::uint32_t label) { const auto t = block_of_label_.find(label); if (t != block_of_label_.end() && label != l.merge) stack.push_back(t->second); };
            for (std::uint32_t s : blocks_[b].successors) push(s);
            while (!stack.empty()) {
                const int c = stack.back();
                stack.pop_back();
                if (l.body[static_cast<std::size_t>(c)] != 0) continue;
                l.body[static_cast<std::size_t>(c)] = 1;
                for (std::uint32_t s : blocks_[static_cast<std::size_t>(c)].successors) push(s);
            }
            l.size = static_cast<std::size_t>(std::count(l.body.begin(), l.body.end(), 1));
            loops_.push_back(std::move(l));
        }
    }
    int loop_of_header(int block) const {
        for (std::size_t i = 0; i < loops_.size(); ++i) if (loops_[i].header == block) return static_cast<int>(i);
        return -1;
    }
    int innermost_loop(int block) const {
        int best = -1;
        for (std::size_t i = 0; i < loops_.size(); ++i) {
            if (loops_[i].body[static_cast<std::size_t>(block)] == 0 || loops_[i].header == block) continue;
            if (best < 0 || loops_[i].size < loops_[static_cast<std::size_t>(best)].size) best = static_cast<int>(i);
        }
        return best;
    }

    // The resource kind of a descriptor array a pointer points into, or empty.
    std::string_view descriptor_array(std::uint32_t base) const {
        const auto var = variable_storage_.find(base);
        if (var == variable_storage_.end()) return {};
        const auto ptr = pointer_.find(type_of(base));
        if (ptr == pointer_.end()) return {};
        const auto arr = array_element_.find(ptr->second.second);
        if (arr == array_element_.end()) return {};
        if (const auto img = image_types_.find(arr->second); img != image_types_.end()) return img->second;
        if (blocks_structs_.contains(arr->second) && (var->second == spv::StorageClassStorageBuffer || var->second == spv::StorageClassUniform)) return "buffer";
        return {};
    }
    std::string_view resource_type(std::uint32_t type) const {
        if (const auto img = image_types_.find(type); img != image_types_.end()) return img->second;
        if (const auto ptr = pointer_.find(type); ptr != pointer_.end()) {
            if (const auto img = image_types_.find(ptr->second.second); img != image_types_.end() && ptr->second.first == spv::StorageClassUniformConstant) return img->second;
        }
        return {};
    }
    std::string location(const Instruction& in, int depth = 0) const {
        std::string s;
        if (!in.file.empty()) s = std::string(in.file) + ":" + std::to_string(in.line);
        std::uint32_t at = in.inlined;
        for (int guard = 0; at != 0 && guard < 64; ++guard) {
            const auto it = inlined_at_.find(at);
            if (it == inlined_at_.end()) break;
            const auto src = scope_source_.find(it->second.scope);
            const std::string_view file = src != scope_source_.end() ? source_file(src->second) : std::string_view{};
            if (!file.empty()) s += (s.empty() ? "" : " <- ") + std::string(file) + ":" + std::to_string(it->second.line);
            at = it->second.parent;
        }
        // a function the optimiser kept: continue at its first call site
        if (depth < 8 && in.func >= 0) {
            const std::uint32_t callee = functions_[static_cast<std::size_t>(in.func)].id;
            for (const Instruction& c : code_) {
                if (c.op != spv::OpFunctionCall || c.operands >= c.count || w_[c.pos + c.operands] != callee) continue;
                const std::string up = location(c, depth + 1);
                if (!up.empty()) s += (s.empty() ? "" : " <- ") + up;
                break;
            }
        }
        return s;
    }

    // Did the value pass through NonUniformResourceIndex? Slang decorates the marked index and what it derives.
    bool marked_slice(std::uint32_t id) const {
        std::vector<std::uint32_t> stack{id};
        std::unordered_set<std::uint32_t> seen;
        while (!stack.empty() && seen.size() < 512) {
            const std::uint32_t v = stack.back();
            stack.pop_back();
            if (!seen.insert(v).second) continue;
            if (non_uniform_.contains(v)) return true;
            if (v >= bound_ || def_[v] < 0) continue;
            const Instruction& d = code_[static_cast<std::size_t>(def_[v])];
            if (d.func < 0 || d.op == spv::OpPhi || d.op == spv::OpFunctionParameter) continue;
            for (std::uint32_t k = d.operands; k < d.count; ++k) if (id_operand(d, k - d.operands)) stack.push_back(w_[d.pos + k]);
        }
        return false;
    }

    std::vector<NonUniformAccess> sinks() const {
        std::vector<NonUniformAccess> out;
        for (const Instruction& in : code_) {
            if (in.func < 0 || in.result == 0) continue;
            std::string_view kind;
            bool marked = false;
            if ((in.op == spv::OpAccessChain || in.op == spv::OpInBoundsAccessChain) && in.operands + 1 < in.count) {
                const std::uint32_t base = w_[in.pos + in.operands], index = w_[in.pos + in.operands + 1];
                kind = descriptor_array(base);
                if (kind.empty() || !is(index)) continue;
                marked = non_uniform_.contains(in.result) || marked_slice(index);
            } else if ((in.op == spv::OpSelect || in.op == spv::OpPhi) && is(in.result)) {
                kind = resource_type(in.type);
                if (kind.empty()) continue;
                marked = marked_slice(in.result);
            } else {
                continue;
            }
            NonUniformAccess a{std::string(kind), marked, location(in)};
            const bool seen = std::any_of(out.begin(), out.end(), [&](const NonUniformAccess& o) { return o.resource == a.resource && o.marked == a.marked && o.location == a.location; });
            if (!seen) out.push_back(std::move(a));
        }
        return out;
    }

    std::span<const std::uint32_t> w_;
    std::uint32_t bound_ = 0, debug_set_ = 0;
    std::vector<Instruction> code_;
    std::vector<Block> blocks_;
    std::vector<Function> functions_;
    std::vector<Loop> loops_;
    std::vector<char> tainted_, memory_, block_control_, phi_control_, function_control_, function_return_, loop_divergent_;
    std::vector<std::uint32_t> root_;
    std::vector<int> def_;
    std::unordered_map<std::uint32_t, int> block_of_label_, function_of_;
    std::unordered_map<std::uint32_t, std::string> strings_;
    std::unordered_map<std::uint32_t, std::uint32_t> constants_, int_width_, array_element_, variable_storage_, debug_source_, scope_source_;
    std::unordered_map<std::uint32_t, std::string_view> image_types_;
    std::unordered_map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> pointer_;  // storage class, pointee
    struct InlinedAt { std::uint32_t line, scope, parent; };
    std::unordered_map<std::uint32_t, InlinedAt> inlined_at_;
    std::unordered_map<std::uint64_t, std::pair<std::string_view, std::uint32_t>> scope_line_;  // the last debug line per scope and inlining
    std::unordered_set<std::uint32_t> non_uniform_, blocks_structs_;
};

}  // namespace

std::vector<NonUniformAccess> find_non_uniform_resource_indexing(std::span<const std::uint32_t> spirv, bool& ok) {
    Pass pass(spirv);
    ok = pass.parse();
    if (!ok) return {};
    return pass.run();
}

}  // namespace jage::shaders
