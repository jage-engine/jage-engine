// Every Slang API call of a compile lives here behind a catch-all: Slang PR 6143 covers only loadModule* and link.
#include "slang_compile.hpp"
#include "backend.hpp"
#include "roots.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <slang-com-helper.h>
#include <slang-com-ptr.h>
#include <slang-tag-version.h>
#include <slang.h>

#include "jage/core/frame_thread.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/exceptions.hpp"
#include "jage/platform/file.hpp"

#if !JAGE_HAS_EXCEPTIONS
#error "slang_compile.cpp is the Slang exception boundary and compiles with exceptions (jage_exception_boundary)"
#endif

namespace jage::shaders::slang_boundary {
namespace {

// Thread-affine Slang global session pool: Slang caches a thread_local ASTBuilder pointer per thread, so each thread only reuses its own session or creates a fresh one.
struct ThreadSession {
    Slang::ComPtr<slang::IGlobalSession> session;
    bool in_use = false;
    std::uint64_t lru = 0;
};

struct PoolState {
    std::mutex pool_mutex;
    std::map<std::thread::id, ThreadSession> sessions;
    std::uint64_t generation = 0;
    std::uint64_t clock = 0;
    std::vector<Slang::ComPtr<slang::IGlobalSession>> ended;  // sessions of threads that ended, for the next release from ordinary code
    std::mutex create_mutex;  // serializes slang::IGlobalSession creation and destruction
};

PoolState& pool_state() {
    static auto* const s = new PoolState();
    return *s;
}

void release_session(PoolState& s, Slang::ComPtr<slang::IGlobalSession>& sess) noexcept {
    if (sess == nullptr) return;
    const std::lock_guard lk(s.create_mutex);
    sess = nullptr;
}

void release_sessions(PoolState& s, std::vector<Slang::ComPtr<slang::IGlobalSession>>& vec) noexcept {
    if (vec.empty()) return;
    const std::lock_guard lk(s.create_mutex);
    vec.clear();
}

std::mutex g_hooks_mutex;
std::string g_fault;  // throw_on_next_compile_for_test
std::function<void()> g_before;  // run_before_next_compile_for_test
std::atomic<std::uint32_t> g_batch_depth{0};
std::atomic<std::uint32_t> g_active_compiles{0};
std::atomic<std::uint32_t> g_peak_concurrency{0};
std::atomic<std::uint64_t> g_sessions_opened{0};

// The caller holds pool_mutex.
void take_ended(PoolState& s, std::vector<Slang::ComPtr<slang::IGlobalSession>>& out) {
    for (auto& session : s.ended) out.push_back(std::move(session));
    s.ended.clear();
}

// Windows runs this under the loader lock, which Slang takes while create_mutex is held: no Slang call and no create_mutex here.
struct ThreadSessionCleaner {
    ~ThreadSessionCleaner() noexcept {
        PoolState& s = pool_state();
        const std::lock_guard lock(s.pool_mutex);
        const auto it = s.sessions.find(std::this_thread::get_id());
        if (it == s.sessions.end() || it->second.in_use) return;
        if (it->second.session != nullptr) s.ended.push_back(std::move(it->second.session));
        s.sessions.erase(it);
    }
};

// A blob over a string; a path is held with its terminating zero.
class TextBlob final : public ISlangBlob {
public:
    explicit TextBlob(std::string text) : m_text(std::move(text)) {}
    SLANG_IUNKNOWN_ALL
    SLANG_NO_THROW const void* SLANG_MCALL getBufferPointer() SLANG_OVERRIDE { return m_text.data(); }
    SLANG_NO_THROW size_t SLANG_MCALL getBufferSize() SLANG_OVERRIDE { return m_text.size(); }

private:
    ISlangUnknown* getInterface(const SlangUUID& guid) {
        return guid == ISlangUnknown::getTypeGuid() || guid == ISlangBlob::getTypeGuid() ? static_cast<ISlangBlob*>(this) : nullptr;
    }
    std::uint32_t m_refCount = 0;
    std::string m_text;
};

ISlangBlob* make_blob(std::string text) {
    Slang::ComPtr<ISlangBlob> blob(new TextBlob(std::move(text)));
    return blob.detach();
}

ISlangBlob* make_path_blob(const std::string& path) { return make_blob(path + '\0'); }

std::string lowered(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// A precompiled module: Slang deserialises it, the key cannot see what it imports, and one standard module of the pinned release ends the process there.
bool precompiled_module(const std::string& file) { return lowered(file).ends_with(".slang-module"); }

// Slang's file system for a compile: a hashed file comes from its hashed text, any other from disk below the roots and none outside; an existing file's identity is the OS's spelling Slang gives the main file.
class KeyedFileSystem final : public ISlangFileSystemExt {
public:
    KeyedFileSystem(const HashedTexts& hashed, const ShaderRoots& roots) : m_hashed(hashed), m_roots(roots) {}
    SLANG_IUNKNOWN_ALL
    SLANG_NO_THROW void* SLANG_MCALL castAs(const SlangUUID& guid) SLANG_OVERRIDE { return getInterface(guid); }

    SLANG_NO_THROW SlangResult SLANG_MCALL loadFile(const char* path, ISlangBlob** outBlob) SLANG_OVERRIDE {
        *outBlob = nullptr;
        const std::string file = platform::normalize(path);
        if (const auto hashed = m_hashed.find(file); hashed != m_hashed.end()) {
            *outBlob = make_blob(hashed->second);
            return SLANG_OK;
        }
        if (!m_roots.holds(file)) return SLANG_E_NOT_FOUND;
        if (precompiled_module(file)) {
            if (refused.empty() && platform::exists(file)) refused = file;
            return SLANG_E_NOT_FOUND;
        }
        std::string text;
        if (!platform::read_text(file, text)) return SLANG_E_NOT_FOUND;
        if (std::find(from_disk.begin(), from_disk.end(), file) == from_disk.end()) from_disk.push_back(file);
        *outBlob = make_blob(std::move(text));
        return SLANG_OK;
    }
    SLANG_NO_THROW SlangResult SLANG_MCALL getFileUniqueIdentity(const char* path, ISlangBlob** outUniqueIdentity) SLANG_OVERRIDE {
        const std::string file = platform::normalize(path);
        const bool hashed = m_hashed.contains(file);
        if (!hashed && (!m_roots.holds(file) || !platform::exists(file))) return SLANG_E_NOT_FOUND;
        const std::string canonical = platform::canonical_path(file);
        const std::string identity = canonical.empty() ? file : canonical;
        if (hashed && std::find(hashed_identities.begin(), hashed_identities.end(), identity) == hashed_identities.end()) hashed_identities.push_back(identity);
        *outUniqueIdentity = make_path_blob(identity);
        return SLANG_OK;
    }
    SLANG_NO_THROW SlangResult SLANG_MCALL calcCombinedPath(SlangPathType fromPathType, const char* fromPath, const char* path, ISlangBlob** pathOut) SLANG_OVERRIDE {
        const std::string base = fromPathType == SLANG_PATH_TYPE_FILE ? std::string(platform::parent_path(platform::normalize(fromPath))) : std::string(fromPath);
        const std::string combined = platform::is_absolute(path) ? std::string(path) : platform::join(base, path);
        *pathOut = make_path_blob(platform::normalize(combined));
        return SLANG_OK;
    }
    SLANG_NO_THROW SlangResult SLANG_MCALL getPathType(const char* path, SlangPathType* pathTypeOut) SLANG_OVERRIDE {
        const std::string file = platform::normalize(path);
        if (!m_hashed.contains(file) && (!m_roots.holds(file) || !platform::exists(file))) return SLANG_E_NOT_FOUND;
        *pathTypeOut = !m_hashed.contains(file) && platform::is_directory(file) ? SLANG_PATH_TYPE_DIRECTORY : SLANG_PATH_TYPE_FILE;
        return SLANG_OK;
    }
    SLANG_NO_THROW SlangResult SLANG_MCALL getPath(PathKind, const char* path, ISlangBlob** outPath) SLANG_OVERRIDE {
        *outPath = make_path_blob(platform::normalize(path));
        return SLANG_OK;
    }
    SLANG_NO_THROW void SLANG_MCALL clearCache() SLANG_OVERRIDE {}
    SLANG_NO_THROW SlangResult SLANG_MCALL enumeratePathContents(const char*, FileSystemContentsCallBack, void*) SLANG_OVERRIDE { return SLANG_E_NOT_IMPLEMENTED; }
    SLANG_NO_THROW OSPathKind SLANG_MCALL getOSPathKind() SLANG_OVERRIDE { return OSPathKind::None; }

    std::vector<std::string> from_disk;           // the files loaded from disk because no hashed text holds them
    std::vector<std::string> hashed_identities;  // the identities handed out for hashed files
    std::string refused;                          // the first precompiled module file Slang asked for that exists; it was not handed out

private:
    ISlangUnknown* getInterface(const SlangUUID& guid) {
        return guid == ISlangUnknown::getTypeGuid() || guid == ISlangCastable::getTypeGuid() || guid == ISlangFileSystem::getTypeGuid() || guid == ISlangFileSystemExt::getTypeGuid() ? static_cast<ISlangFileSystemExt*>(this) : nullptr;
    }
    std::uint32_t m_refCount = 0;
    const HashedTexts& m_hashed;
    const ShaderRoots& m_roots;
};

// Exclusive lease of the calling thread's Slang global session; it outlives the sessions made from it.
class SessionLease {
public:
    SessionLease() noexcept = default;
    ~SessionLease() noexcept {
        if (session_ == nullptr) return;
        PoolState& s = pool_state();
        Slang::ComPtr<slang::IGlobalSession> drop;
        {
            const std::lock_guard lock(s.pool_mutex);
            const std::size_t cap = g_batch_depth.load(std::memory_order_acquire) > 0 ? backend::kMaxCompileWorkers : 1u;
            const auto it = s.sessions.find(tid_);
            const bool ours = it != s.sessions.end() && it->second.session == nullptr;  // a compile inside this lease may have left its own
            if (s.generation == generation_ && ours && s.sessions.size() <= cap) {
                it->second.session = std::move(session_);
                it->second.in_use = false;
                it->second.lru = ++s.clock;
            } else {
                if (ours) s.sessions.erase(it);
                drop = std::move(session_);
            }
        }
        release_session(s, drop);
    }
    SessionLease(const SessionLease&) = delete;
    SessionLease& operator=(const SessionLease&) = delete;
    bool acquire() {
        thread_local ThreadSessionCleaner cleaner;
        (void)cleaner;
        PoolState& s = pool_state();
        tid_ = std::this_thread::get_id();
        std::vector<Slang::ComPtr<slang::IGlobalSession>> evicted;
        {
            const std::lock_guard lock(s.pool_mutex);
            generation_ = s.generation;
            if (const auto it = s.sessions.find(tid_); it != s.sessions.end() && it->second.session != nullptr && !it->second.in_use) {
                session_ = std::move(it->second.session);
                it->second.in_use = true;
                it->second.lru = ++s.clock;
                return true;
            }
            s.sessions[tid_] = ThreadSession{{}, true, ++s.clock};
            const std::size_t cap = g_batch_depth.load(std::memory_order_acquire) > 0 ? backend::kMaxCompileWorkers : 1u;
            while (s.sessions.size() > cap) {
                auto victim = s.sessions.end();
                for (auto it = s.sessions.begin(); it != s.sessions.end(); ++it) {
                    if (it->first == tid_ || it->second.in_use) continue;
                    if (victim == s.sessions.end() || it->second.lru < victim->second.lru) victim = it;
                }
                if (victim == s.sessions.end()) break;
                if (victim->second.session != nullptr) evicted.push_back(std::move(victim->second.session));
                s.sessions.erase(victim);
            }
            take_ended(s, evicted);
        }
        release_sessions(s, evicted);
        bool ok = false;
        {
            const std::lock_guard lk(s.create_mutex);
            ok = SLANG_SUCCEEDED(slang::createGlobalSession(session_.writeRef())) && session_ != nullptr;
        }
        if (!ok) {
            const std::lock_guard lock(s.pool_mutex);
            s.sessions.erase(tid_);
            core::emit(core::Severity::Fatal, "shaders", "cannot create the Slang global session");
            return false;
        }
        return true;
    }
    void discard() noexcept {
        if (session_ == nullptr) return;
        PoolState& s = pool_state();
        Slang::ComPtr<slang::IGlobalSession> drop = std::move(session_);
        {
            const std::lock_guard lock(s.pool_mutex);
            if (const auto it = s.sessions.find(tid_); it != s.sessions.end() && it->second.session == nullptr) s.sessions.erase(it);
        }
        release_session(s, drop);
    }
    [[nodiscard]] slang::IGlobalSession* get() const noexcept { return session_.get(); }

private:
    Slang::ComPtr<slang::IGlobalSession> session_;
    std::thread::id tid_{};
    std::uint64_t generation_ = 0;
};

struct ActiveGuard {
    ActiveGuard() noexcept {
        const std::uint32_t cur = g_active_compiles.fetch_add(1, std::memory_order_relaxed) + 1;
        std::uint32_t peak = g_peak_concurrency.load(std::memory_order_relaxed);
        while (cur > peak && !g_peak_concurrency.compare_exchange_weak(peak, cur, std::memory_order_relaxed)) {}
    }
    ~ActiveGuard() noexcept { g_active_compiles.fetch_sub(1, std::memory_order_relaxed); }
    ActiveGuard(const ActiveGuard&) = delete;
    ActiveGuard& operator=(const ActiveGuard&) = delete;
};

constexpr SlangCompileTarget kSlangTargets[] = {
#define JAGE_SHADER_TARGET(id, value, code, code_value, name, suffix, slang, ...) slang,
#define JAGE_SHADER_VARIANT JAGE_SHADER_TARGET
#include "jage/core/shader_targets.inc"
#undef JAGE_SHADER_VARIANT
#undef JAGE_SHADER_TARGET
};
static_assert(std::size(kSlangTargets) == targets().size());

std::string diag_text(slang::IBlob* blob) {
    return blob == nullptr ? std::string() : std::string(static_cast<const char*>(blob->getBufferPointer()), blob->getBufferSize());
}

BindingKind kind_of(slang::VariableLayoutReflection* v) {
    slang::TypeLayoutReflection* tl = v->getTypeLayout();
    switch (tl->getKind()) {
        case slang::TypeReflection::Kind::ConstantBuffer: return BindingKind::ConstantBuffer;
        case slang::TypeReflection::Kind::ParameterBlock: return BindingKind::ConstantBuffer;
        case slang::TypeReflection::Kind::SamplerState: return BindingKind::Sampler;
        case slang::TypeReflection::Kind::ShaderStorageBuffer: return BindingKind::StorageBuffer;
        case slang::TypeReflection::Kind::Resource: {
            const SlangResourceShape shape = tl->getType()->getResourceShape();
            const bool rw = tl->getType()->getResourceAccess() != SLANG_RESOURCE_ACCESS_READ;  // RWTexture and the write-only WTexture
            if ((shape & SLANG_RESOURCE_BASE_SHAPE_MASK) == SLANG_STRUCTURED_BUFFER || (shape & SLANG_RESOURCE_BASE_SHAPE_MASK) == SLANG_BYTE_ADDRESS_BUFFER)
                return BindingKind::StorageBuffer;
            return rw ? BindingKind::StorageTexture : BindingKind::Texture;
        }
        default: return BindingKind::Unknown;
    }
}

// The shape and value type of a texture parameter; Unknown for shapes the rhi has no view of.
core::TextureKind texture_kind_of(slang::TypeReflection* t) {
    using S = core::TextureShape;
    using V = core::TextureValue;
    core::TextureKind k;
    const auto shape = static_cast<unsigned>(t->getResourceShape());
    const bool array = (shape & SLANG_TEXTURE_ARRAY_FLAG) != 0, samples = (shape & SLANG_TEXTURE_MULTISAMPLE_FLAG) != 0;
    const unsigned base = shape & SLANG_RESOURCE_BASE_SHAPE_MASK;
    if (base == SLANG_TEXTURE_2D) k.shape = samples ? (array ? S::Texture2DMSArray : S::Texture2DMS) : array ? S::Texture2DArray : S::Texture2D;
    else if (base == SLANG_TEXTURE_3D) k.shape = S::Texture3D;
    else if (base == SLANG_TEXTURE_CUBE) k.shape = array ? S::TextureCubeArray : S::TextureCube;
    else return k;
    slang::TypeReflection* value = t->getResourceResultType();
    if (value != nullptr && value->getKind() == slang::TypeReflection::Kind::Vector) value = value->getElementType();
    if (value == nullptr) return k;
    using T = slang::TypeReflection::ScalarType;
    const T scalar = value->getScalarType();
    if (scalar == T::Float16 || scalar == T::Float32 || scalar == T::Float64) k.value = V::Float;
    else if (scalar == T::Int8 || scalar == T::Int16 || scalar == T::Int32 || scalar == T::Int64) k.value = V::Int;
    else if (scalar == T::UInt8 || scalar == T::UInt16 || scalar == T::UInt32 || scalar == T::UInt64) k.value = V::Uint;
    return k;
}

bool is_engine_global(std::string_view name) noexcept {
    return name == "gPush" || name == "JageSlotMap" || name == "JageRecordMap" || name == "gSlots2D" || name == "gSlotsCube" || name == "gSlotsArray" || name == "gSlots3D" || name == "gRecords" ||
           name == "gTextures" || name == "gTexturesCube" || name == "gTexturesArray" || name == "gTextures3D" || name == "gTexturesMS" || name == "gSamplers" || name == "gBuffers";
}

// Whether the entry point's code uses a global; true when Slang cannot tell.
bool location_used(slang::IMetadata* metadata, slang::VariableLayoutReflection* v) {
    if (metadata == nullptr) return true;
    const unsigned categories = v->getCategoryCount();
    if (categories == 0) {
        bool used = true;
        if (SLANG_FAILED(metadata->isParameterLocationUsed(static_cast<SlangParameterCategory>(v->getCategory()), v->getBindingSpace(), v->getBindingIndex(), used))) return true;
        return used;
    }
    for (unsigned c = 0; c < categories; ++c) {
        const slang::ParameterCategory cat = v->getCategoryByIndex(c);
        bool used = true;
        if (SLANG_FAILED(metadata->isParameterLocationUsed(static_cast<SlangParameterCategory>(cat), v->getBindingSpace(cat), v->getOffset(cat), used))) return true;
        if (used) return true;
    }
    return false;
}
// A GL program's stages share set 0's slots, so every declared constant buffer takes one, read by this entry or not (manual 07, "GLSL ES").
std::map<std::string, std::uint32_t> gl_constant_slots(slang::ProgramLayout* layout) {
    std::set<std::uint32_t> taken;
    std::vector<std::pair<std::uint32_t, std::string>> constants;
    for (unsigned i = 0; i < layout->getParameterCount(); ++i) {
        slang::VariableLayoutReflection* v = layout->getParameterByIndex(i);
        const std::string name = v->getName() != nullptr ? v->getName() : "";
        if (v->getCategory() == slang::ParameterCategory::PushConstantBuffer || is_engine_global(name)) continue;
        const BindingKind kind = kind_of(v);
        const auto set = static_cast<std::uint32_t>(v->getBindingSpace());
        const auto slot = static_cast<std::uint32_t>(v->getBindingIndex());
        if (kind == BindingKind::StorageBuffer && (set == 0 || set == 2)) taken.insert(slot);
        else if (kind == BindingKind::ConstantBuffer && set == 0) constants.emplace_back(slot, name);
    }
    std::stable_sort(constants.begin(), constants.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::map<std::string, std::uint32_t> out;
    std::uint32_t free_slot = 0;
    for (const auto& [declared, name] : constants) {
        while (taken.contains(free_slot)) ++free_slot;
        out.emplace(name, free_slot++);
    }
    return out;
}
// Bindings, vertex inputs and the compute thread-group size of a linked program; false for a read-write texture without a format or a vertex-stage storage write.
bool reflect_program(const CompileRequest& req, slang::IComponentType* linked, CompileResult* reflect, std::string& diagnostics) {
    slang::ProgramLayout* layout = linked->getLayout(0);
    if (layout != nullptr) {
        Slang::ComPtr<slang::IMetadata> metadata;
        Slang::ComPtr<slang::IBlob> meta_diag;
        (void)linked->getEntryPointMetadata(0, 0, metadata.writeRef(), meta_diag.writeRef());
        const std::map<std::string, std::uint32_t> gl_slots = target_info(req.target).spirv_to_glsl_es ? gl_constant_slots(layout) : std::map<std::string, std::uint32_t>{};
        for (unsigned i = 0; i < layout->getParameterCount(); ++i) {
            slang::VariableLayoutReflection* v = layout->getParameterByIndex(i);
            Binding b;
            b.name = v->getName() != nullptr ? v->getName() : "";
            b.kind = kind_of(v);
            b.set = v->getBindingSpace();
            b.slot = v->getBindingIndex();
            if (v->getCategory() == slang::ParameterCategory::PushConstantBuffer) b.kind = BindingKind::PushConstant;
            // a resource-only constant buffer element (the Metal handle-table window) lists its resource category first
            if (b.kind == BindingKind::ConstantBuffer) {
                for (unsigned c = 0; c < v->getCategoryCount(); ++c)
                    if (v->getCategoryByIndex(c) == slang::ParameterCategory::ConstantBuffer) b.slot = static_cast<std::uint32_t>(v->getOffset(slang::ParameterCategory::ConstantBuffer));
            }
            const bool record_buffer = b.kind == BindingKind::StorageBuffer && b.set == 2 && (req.target == Target::GlslEs || req.target == Target::GlslEsIndexed);
            const bool parameter_buffer = (b.kind == BindingKind::ConstantBuffer || b.kind == BindingKind::StorageBuffer) && !is_engine_global(b.name) && !record_buffer;
            if (parameter_buffer && !location_used(metadata.get(), v)) continue;
            if (const auto gl = gl_slots.find(b.name); gl != gl_slots.end() && b.kind == BindingKind::ConstantBuffer) b.slot = gl->second;
            if (slang::TypeReflection* rt = v->getTypeLayout()->getType(); rt != nullptr && v->getTypeLayout()->getKind() == slang::TypeReflection::Kind::Resource) {
                b.writable = rt->getResourceAccess() != SLANG_RESOURCE_ACCESS_READ;
                // a texture the entry's code never reads takes any: a module's other entries share its slot
                if ((b.kind == BindingKind::Texture || b.kind == BindingKind::StorageTexture) && location_used(metadata.get(), v)) b.texture = texture_kind_of(rt);
                // a texture read and written names its format, so no backend needs a read without one (manual 07, "Storage textures")
                if (b.kind == BindingKind::StorageTexture && rt->getResourceAccess() == SLANG_RESOURCE_ACCESS_READ_WRITE && v->getImageFormat() == SLANG_IMAGE_FORMAT_unknown) {
                    diagnostics += "error: " + b.name + " is a read-write texture without a format; declare it with [format(\"r32f\")] or the format it holds, or make it a write-only WTexture\n";
                    return false;
                }
            }
            if (b.kind == BindingKind::StorageTexture && req.stage == Stage::Vertex && location_used(metadata.get(), v)) {
                diagnostics += "error: the vertex stage writes the storage texture " + b.name + "; storage textures are written in compute and fragment stages only (manual 07, \"Storage textures\")\n";
                return false;
            }
            if (target_info(req.target).uav_slot_offset && (b.kind == BindingKind::StorageBuffer || b.kind == BindingKind::StorageTexture) && b.writable) b.slot += kDxilUavSlotOffset;
            slang::TypeLayoutReflection* tl = v->getTypeLayout();
            if (tl->getKind() == slang::TypeReflection::Kind::Array) b.count = static_cast<std::uint32_t>(tl->getElementCount());
            if (b.kind == BindingKind::ConstantBuffer || b.kind == BindingKind::PushConstant) {
                slang::TypeLayoutReflection* el = tl->getElementTypeLayout();
                b.size = static_cast<std::uint32_t>(el != nullptr ? el->getSize() : tl->getSize());
            }
            reflect->bindings.push_back(std::move(b));
        }
        if (slang::EntryPointReflection* ep = layout->getEntryPointByIndex(0)) {
            if (req.stage == Stage::Vertex) {
                for (unsigned i = 0; i < ep->getParameterCount(); ++i) {
                    slang::VariableLayoutReflection* p = ep->getParameterByIndex(i);
                    slang::TypeLayoutReflection* tl = p->getTypeLayout();
                    if (tl->getKind() == slang::TypeReflection::Kind::Struct) {
                        for (unsigned f = 0; f < tl->getFieldCount(); ++f) {
                            slang::VariableLayoutReflection* fl = tl->getFieldByIndex(f);
                            VertexInput in;
                            in.semantic = fl->getSemanticName() != nullptr ? fl->getSemanticName() : (fl->getName() != nullptr ? fl->getName() : "");
                            in.location = fl->getBindingIndex();
                            in.components = static_cast<std::uint32_t>(fl->getTypeLayout()->getKind() == slang::TypeReflection::Kind::Vector ? fl->getTypeLayout()->getElementCount() : 1);
                            reflect->inputs.push_back(std::move(in));
                        }
                    } else if (p->getCategory() == slang::ParameterCategory::VaryingInput) {
                        VertexInput in;
                        in.semantic = p->getSemanticName() != nullptr ? p->getSemanticName() : "";
                        in.location = p->getBindingIndex();
                        in.components = static_cast<std::uint32_t>(tl->getKind() == slang::TypeReflection::Kind::Vector ? tl->getElementCount() : 1);
                        reflect->inputs.push_back(std::move(in));
                    }
                }
            }
            if (req.stage == Stage::Compute) {
                SlangUInt sizes[3] = {1, 1, 1};
                ep->getComputeThreadGroupSize(3, sizes);
                reflect->threadgroup = {static_cast<std::uint32_t>(sizes[0]), static_cast<std::uint32_t>(sizes[1]), static_cast<std::uint32_t>(sizes[2])};
            }
        }
    }
    return true;
}

// The files Slang read that no hashed text holds: those loaded from disk and those of its loaded modules, apart from the main module's own file and the identities handed out for hashed files.
std::vector<std::string> unhashed_files(const KeyedFileSystem& files, slang::ISession* session, slang::IModule* main_module, const HashedTexts& hashed) {
    std::vector<std::string> out;
    auto add = [&out](const std::string& file) {
        if (std::find(out.begin(), out.end(), file) == out.end()) out.push_back(file);
    };
    for (const std::string& file : files.from_disk) add(file);
    const char* own = main_module->getUniqueIdentity();
    for (SlangInt m = 0; m < session->getLoadedModuleCount(); ++m) {
        slang::IModule* loaded = session->getLoadedModule(m);
        for (SlangInt32 f = 0; f < loaded->getDependencyFileCount(); ++f) {
            const char* dependency = loaded->getDependencyFilePath(f);
            if (dependency == nullptr || (own != nullptr && std::string_view(dependency) == own)) continue;
            if (std::find(files.hashed_identities.begin(), files.hashed_identities.end(), std::string(dependency)) != files.hashed_identities.end()) continue;
            const std::string file = platform::normalize(dependency);
            if (!hashed.contains(file)) add(file);
        }
    }
    return out;
}

// One Slang session with the checked module of a source, and what both were made from.
struct OpenSession {
    std::string path, source;
    HashedTexts hashed;
    ShaderRoots roots;
    std::vector<std::string> defines, search, disabled_warnings;
    Target target = Target::Spirv;
    bool optimize = false, debug = false, precise = false;
    std::vector<std::string> macro_store;
    std::string disabled;
    Slang::ComPtr<KeyedFileSystem> files;
    Slang::ComPtr<slang::ISession> session;
    slang::IModule* module = nullptr;  // the session's; none when the source did not load
    std::string load_text;             // what the load said: every stage's diagnostics begin with it
    std::size_t disk_files = 0;
    SlangInt modules = 0;

    // Whether a stage read more than the load did: the files of the next one would no longer be those of its compile alone.
    [[nodiscard]] bool grown() const { return module != nullptr && (files->from_disk.size() != disk_files || session->getLoadedModuleCount() != modules); }
};

// No fused or reordered float operations (manual 07, "Precise floats"): D3D12 has no invariant position, so its vertex stages take them too.
bool takes_precise_floats(const CompileRequest& req, Target target, const std::string& source_text) {
    return precise_float(source_text) || (req.stage == Stage::Vertex && (target == Target::Dxil || target == Target::Hlsl));
}

// Makes the session and loads the module into `o`; false when there is no session. A source that does not load leaves no module and its text.
bool open_module(slang::IGlobalSession* gs, OpenSession& o, std::string& diagnostics) {
    slang::TargetDesc tdesc{};
    tdesc.format = kSlangTargets[static_cast<std::size_t>(o.target)];
    tdesc.profile = gs->findProfile(target_info(o.target).slang_profile.data());
    tdesc.lineDirectiveMode = o.debug ? SLANG_LINE_DIRECTIVE_MODE_DEFAULT : SLANG_LINE_DIRECTIVE_MODE_NONE;  // code without debug lines names no source path
    std::vector<slang::CompilerOptionEntry> options;
    slang::CompilerOptionEntry opt{};
    opt.name = slang::CompilerOptionName::Optimization;
    opt.value.kind = slang::CompilerOptionValueKind::Int;
    // GLSL ES keeps its functions for the driver to optimise: Slang's optimising levels inline every ladder and record read into megabytes of text
    const bool optimized = o.optimize && !target_info(o.target).spirv_to_glsl_es;
    opt.value.intValue0 = optimized ? SLANG_OPTIMIZATION_LEVEL_HIGH : SLANG_OPTIMIZATION_LEVEL_NONE;
    options.push_back(opt);
    if (kSlangTargets[static_cast<std::size_t>(o.target)] == SLANG_SPIRV) {
        // the library's gathers need Vulkan's shaderImageGatherExtended; part of the profile
        slang::CompilerOptionEntry cap{};
        cap.name = slang::CompilerOptionName::Capability;
        cap.value.kind = slang::CompilerOptionValueKind::Int;
        cap.value.intValue0 = static_cast<int>(gs->findCapability("spvImageGatherExtended"));
        options.push_back(cap);
    }
    if (kSlangTargets[static_cast<std::size_t>(o.target)] == SLANG_SPIRV) {
        // storage images name no format, so one shader writes every format the device can (manual 07, "Storage textures")
        slang::CompilerOptionEntry unknown{};
        unknown.name = slang::CompilerOptionName::DefaultImageFormatUnknown;
        unknown.value.kind = slang::CompilerOptionValueKind::Int;
        unknown.value.intValue0 = 1;
        options.push_back(unknown);
    }
    if (target_info(o.target).vulkan_layout) {
        // the descriptor arrays the handles index live in set 2 of the Vulkan layout
        slang::CompilerOptionEntry heap{};
        heap.name = slang::CompilerOptionName::BindlessSpaceIndex;
        heap.value.kind = slang::CompilerOptionValueKind::Int;
        heap.value.intValue0 = static_cast<int>(kVulkanHeapSet);
        options.push_back(heap);
    }
    for (const std::string& w : o.disabled_warnings) o.disabled += (o.disabled.empty() ? "" : ",") + w;
    if (!o.disabled.empty()) {
        slang::CompilerOptionEntry dw{};
        dw.name = slang::CompilerOptionName::DisableWarnings;
        dw.value.kind = slang::CompilerOptionValueKind::String;
        dw.value.stringValue0 = o.disabled.c_str();
        options.push_back(dw);
    }
    if (o.precise) {
        slang::CompilerOptionEntry fp{};
        fp.name = slang::CompilerOptionName::FloatingPointMode;
        fp.value.kind = slang::CompilerOptionValueKind::Int;
        fp.value.intValue0 = SLANG_FLOATING_POINT_MODE_PRECISE;
        options.push_back(fp);
    }
    if (o.debug) {
        slang::CompilerOptionEntry dbg{};
        dbg.name = slang::CompilerOptionName::DebugInformation;
        dbg.value.kind = slang::CompilerOptionValueKind::Int;
        dbg.value.intValue0 = SLANG_DEBUG_INFO_LEVEL_STANDARD;
        options.push_back(dbg);
    }
    std::vector<const char*> paths;
    for (const std::string& s : o.search) paths.push_back(s.c_str());
    std::vector<slang::PreprocessorMacroDesc> macros;
    for (const std::string& d : o.defines) {
        const auto eq = d.find('=');
        o.macro_store.push_back(d.substr(0, eq));
        o.macro_store.push_back(eq == std::string::npos ? "1" : d.substr(eq + 1));
    }
    for (std::size_t i = 0; i + 1 < o.macro_store.size(); i += 2) macros.push_back(slang::PreprocessorMacroDesc{o.macro_store[i].c_str(), o.macro_store[i + 1].c_str()});
    o.files = new KeyedFileSystem(o.hashed, o.roots);
    slang::SessionDesc desc{};
    desc.fileSystem = o.files.get();
    desc.targets = &tdesc;
    desc.targetCount = 1;
    desc.defaultMatrixLayoutMode = SLANG_MATRIX_LAYOUT_COLUMN_MAJOR;  // matrices upload as the engine stores them (column-major Mat4), no transposes at the boundary
    desc.searchPaths = paths.data();
    desc.searchPathCount = static_cast<SlangInt>(paths.size());
    desc.preprocessorMacros = macros.data();
    desc.preprocessorMacroCount = static_cast<SlangInt>(macros.size());
    desc.compilerOptionEntries = options.data();
    desc.compilerOptionEntryCount = static_cast<std::uint32_t>(options.size());
    if (SLANG_FAILED(gs->createSession(desc, o.session.writeRef()))) { diagnostics = "cannot create a Slang session"; return false; }
    g_sessions_opened.fetch_add(1, std::memory_order_relaxed);
    Slang::ComPtr<slang::IBlob> diag;
    // the keyed text under its own path: a module loaded by name comes from the working directory first
    const std::string module_name(platform::file_name(o.path).substr(0, platform::file_name(o.path).size() - platform::extension(o.path).size()));
    Slang::ComPtr<slang::IBlob> text;
    text.attach(slang_createBlob(o.source.data(), o.source.size()));
    if (text == nullptr) { diagnostics = "cannot create a Slang blob for " + o.path; return false; }
    o.module = o.session->loadModuleFromSource(module_name.c_str(), o.path.c_str(), text.get(), diag.writeRef());
    o.load_text = diag_text(diag);
    if (!o.files->refused.empty()) {
        o.load_text += "error: the precompiled module " + o.files->refused + " is not handed to Slang: the derivation key cannot see the modules it imports and the standard module slang/numerics/differentiable of Slang " SLANG_TAG_VERSION " ends the process when Slang loads it (std::terminate in its module deserialiser), so the engine hands no precompiled module to Slang and the compile fails\n";
        o.module = nullptr;
    } else if (o.module == nullptr && o.load_text.empty()) {
        o.load_text = "module failed to load";
    }
    o.disk_files = o.files->from_disk.size();
    o.modules = o.session->getLoadedModuleCount();
    return true;
}

// One stage's code from the open module. The linked program is released when the call returns; reflection reads it before.
bool compile_stage(const OpenSession& o, const CompileRequest& req, std::vector<std::uint8_t>& out, std::string& diagnostics, CompileResult* reflect, std::vector<std::string>* unhashed) {
    diagnostics = o.load_text;
    if (o.module == nullptr) return false;
    Slang::ComPtr<slang::IBlob> diag;
    Slang::ComPtr<slang::IEntryPoint> entry;
    if (req.entry.find('<') != std::string::npos) {
        // a generic entry point with its specialisation arguments ("fsLit<5>"): Slang specialises it by the full name
        static constexpr SlangStage kStages[] = {SLANG_STAGE_VERTEX, SLANG_STAGE_FRAGMENT, SLANG_STAGE_COMPUTE, SLANG_STAGE_AMPLIFICATION, SLANG_STAGE_MESH};
        if (SLANG_FAILED(o.module->findAndCheckEntryPoint(req.entry.c_str(), kStages[static_cast<int>(req.stage)], entry.writeRef(), diag.writeRef())) || entry == nullptr) { diagnostics += diag_text(diag) + "entry point not found: " + req.entry; return false; }
    } else if (SLANG_FAILED(o.module->findEntryPointByName(req.entry.c_str(), entry.writeRef())) || entry == nullptr) {
        diagnostics += "entry point not found: " + req.entry;
        return false;
    }
    slang::IComponentType* parts[] = {o.module, entry.get()};
    Slang::ComPtr<slang::IComponentType> composed;
    diag = nullptr;
    if (SLANG_FAILED(o.session->createCompositeComponentType(parts, 2, composed.writeRef(), diag.writeRef()))) { diagnostics += diag_text(diag); return false; }
    Slang::ComPtr<slang::IComponentType> linked;
    diag = nullptr;
    if (SLANG_FAILED(composed->link(linked.writeRef(), diag.writeRef()))) { diagnostics += diag_text(diag); return false; }
    diagnostics += diag_text(diag);
    Slang::ComPtr<slang::IBlob> code;
    diag = nullptr;
    if (SLANG_FAILED(linked->getEntryPointCode(0, 0, code.writeRef(), diag.writeRef()))) { diagnostics += diag_text(diag); return false; }
    diagnostics += diag_text(diag);
    out.assign(static_cast<const std::uint8_t*>(code->getBufferPointer()), static_cast<const std::uint8_t*>(code->getBufferPointer()) + code->getBufferSize());
    if (unhashed != nullptr) *unhashed = unhashed_files(*o.files.get(), o.session, o.module, o.hashed);
    if (reflect != nullptr && !reflect_program(req, linked, reflect, diagnostics)) return false;
    return true;
}

}  // namespace

class Sessions {
public:
    SessionLease lease;
    std::unique_ptr<OpenSession> code, check;  // released before the lease
};

std::shared_ptr<Sessions> open_sessions() { return std::make_shared<Sessions>(); }

bool compile_entry(const CompileRequest& req, const std::string& source_text, const HashedTexts& hashed, Target target, bool optimize, bool debug, const std::vector<std::string>& defines, const std::vector<std::string>& search, const ShaderRoots& roots,
                   std::vector<std::uint8_t>& out, std::string& diagnostics, CompileResult* reflect, std::vector<std::string>* unhashed, Sessions* sessions, Keep keep) noexcept {
    std::optional<Sessions> own;
    Sessions& held = sessions != nullptr ? *sessions : own.emplace();
    std::unique_ptr<OpenSession> once;
    std::unique_ptr<OpenSession>& open = sessions == nullptr || keep == Keep::Nothing ? once : keep == Keep::Code ? held.code : held.check;
    try {
        const core::LoadWait waited("the compile of a shader stage", req.entry + " of " + std::string(platform::file_name(req.source_path)) + (req.site.empty() ? std::string() : ", asked at " + req.site));
        std::string fault;
        std::function<void()> before;
        {
            const std::lock_guard lock(g_hooks_mutex);
            if (!g_fault.empty()) { fault = std::move(g_fault); g_fault.clear(); }
            if (g_before) { before = std::move(g_before); g_before = nullptr; }
        }
        if (!fault.empty()) throw std::runtime_error(fault);
        if (before) before();
        if (held.lease.get() == nullptr && !held.lease.acquire()) { diagnostics = "cannot create the Slang global session"; return false; }
        const ActiveGuard active;
        const std::string path = platform::normalize(req.source_path);
        const bool precise = takes_precise_floats(req, target, source_text);
        const bool fits = open != nullptr && open->target == target && open->optimize == optimize && open->debug == debug && open->precise == precise && open->path == path && open->defines == defines &&
                          open->search == search && open->disabled_warnings == req.disabled_warnings && open->roots.same_folders(roots) && open->source == source_text && open->hashed == hashed;
        if (!fits) {
            open.reset();  // before the next one takes its memory
            if (kSlangTargets[static_cast<std::size_t>(target)] == SLANG_DXIL) {
                if (std::string why; !target_compiles(target, why)) { diagnostics = why; return false; }
                if (const std::string dxc = dxc_directory(); !dxc.empty()) held.lease.get()->setDownstreamCompilerPath(SLANG_PASS_THROUGH_DXC, dxc.c_str());
            }
            auto made = std::make_unique<OpenSession>();
            made->path = path;
            made->source = source_text;
            made->hashed = hashed;
            made->roots = roots;
            made->defines = defines;
            made->search = search;
            made->disabled_warnings = req.disabled_warnings;
            made->target = target;
            made->optimize = optimize;
            made->debug = debug;
            made->precise = precise;
            if (!open_module(held.lease.get(), *made, diagnostics)) return false;
            open = std::move(made);
        }
        const bool ok = compile_stage(*open, req, out, diagnostics, reflect, unhashed);
        // a stage that failed leaves nothing behind for the next one
        if ((!ok && open->module != nullptr) || open->grown()) open.reset();
        return ok;
    } catch (const std::exception& e) {
        diagnostics += "shader compiler internal error in " + req.entry + ": " + e.what();
    } catch (...) {
        diagnostics += "shader compiler internal error in " + req.entry + ": an exception of an unknown type";
    }
    once.reset();
    held.code.reset();
    held.check.reset();
    held.lease.discard();
    out.clear();
    if (reflect != nullptr) { reflect->bindings.clear(); reflect->inputs.clear(); reflect->threadgroup.clear(); }
    return false;
}

void release() noexcept {
    PoolState& s = pool_state();
    std::vector<Slang::ComPtr<slang::IGlobalSession>> dropped;
    {
        const std::lock_guard lock(s.pool_mutex);
        ++s.generation;
        for (auto it = s.sessions.begin(); it != s.sessions.end();) {
            if (it->second.in_use) { ++it; continue; }
            if (it->second.session != nullptr) dropped.push_back(std::move(it->second.session));
            it = s.sessions.erase(it);
        }
        take_ended(s, dropped);
    }
    release_sessions(s, dropped);
}

void release_thread() noexcept {
    PoolState& s = pool_state();
    std::vector<Slang::ComPtr<slang::IGlobalSession>> dropped;
    {
        const std::lock_guard lock(s.pool_mutex);
        if (const auto it = s.sessions.find(std::this_thread::get_id()); it != s.sessions.end() && !it->second.in_use) {
            if (it->second.session != nullptr) dropped.push_back(std::move(it->second.session));
            s.sessions.erase(it);
        }
        take_ended(s, dropped);
    }
    release_sessions(s, dropped);
}

void enter_batch() noexcept { g_batch_depth.fetch_add(1, std::memory_order_acq_rel); }

void leave_batch() noexcept {
    if (g_batch_depth.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    PoolState& s = pool_state();
    const std::thread::id self = std::this_thread::get_id();
    std::vector<Slang::ComPtr<slang::IGlobalSession>> dropped;
    {
        const std::lock_guard lock(s.pool_mutex);
        if (g_batch_depth.load(std::memory_order_acquire) == 0 && s.sessions.size() > 1) {
            auto keep = s.sessions.find(self);
            if (keep == s.sessions.end()) {
                for (auto it = s.sessions.begin(); it != s.sessions.end(); ++it) {
                    if (keep == s.sessions.end() || it->second.lru > keep->second.lru) keep = it;
                }
            }
            for (auto it = s.sessions.begin(); it != s.sessions.end();) {
                if (it == keep || it->second.in_use) { ++it; continue; }
                if (it->second.session != nullptr) dropped.push_back(std::move(it->second.session));
                it = s.sessions.erase(it);
            }
        }
        take_ended(s, dropped);
    }
    release_sessions(s, dropped);
}

void throw_on_next_compile_for_test(std::string message) noexcept {
    const std::lock_guard lock(g_hooks_mutex);
    g_fault = std::move(message);
}

void run_before_next_compile_for_test(std::function<void()> action) {
    const std::lock_guard lock(g_hooks_mutex);
    g_before = std::move(action);
}

std::unique_lock<std::mutex> hold_sessions_for_test() { return std::unique_lock(pool_state().create_mutex); }

void reset_peak_concurrency_for_test() noexcept { g_peak_concurrency.store(0, std::memory_order_relaxed); }

std::uint32_t peak_concurrency_for_test() noexcept { return g_peak_concurrency.load(std::memory_order_relaxed); }

std::uint64_t sessions_opened_for_test() noexcept { return g_sessions_opened.load(std::memory_order_relaxed); }

}  // namespace jage::shaders::slang_boundary
