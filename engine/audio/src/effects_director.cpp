// Effect chains on the director's side: bus and slot chains built and handed to the mixer, live parameters, snapshots of effect
// parameters, impulse responses loaded on the clip worker (manual 30, "Effect chains", "Convolution reverb").
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>

#include "director.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/assets/impulse_response.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::audio {
namespace {

int effect_index(const std::vector<EffectDesc>& effects, std::string_view id) {
    for (std::size_t i = 0; i < effects.size(); ++i) if (effects[i].id == id) return static_cast<int>(i);
    return -1;
}

void store(EffectDesc& e, std::uint32_t param, float value) {
    if (param == kEffectMix) e.mix = std::clamp(value, 0.0f, 1.0f);
    else if (param == kEffectBypass) e.bypass = value >= 0.5f;
    else if (param < kMaxEffectParams) {
        const auto info = dsp::effect_params(e.type);
        if (param < info.size()) e.values[param] = std::clamp(value, info[param].min, info[param].max);
    }
}

// The source of a response: the manifest's file for an asset id (its settings with it), else a path under assets/.
bool ir_source(std::string_view project, std::uint64_t asset, std::string_view path, std::string& file, assets::ImpulseResponseSettings& settings, std::string& error) {
    // a path of its own (a tool's, the bench's) has no project; a project's documents name files under its assets/ alone
    if (asset == 0 && project.empty()) { file = std::string(path); return true; }
    if (project.empty()) { error = "no project to load impulse responses from"; return false; }
    std::string rel(path);
    if (asset != 0) {
        std::string manifest_path;
        assets::Manifest manifest;
        if (!project_manifest_file(project, manifest_path, error) || !manifest.load(manifest_path)) { error = "the project's manifest does not load"; return false; }
        const assets::ManifestEntry* me = manifest.find(assets::AssetId{asset});
        if (me == nullptr) { char id[24]; std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(asset)); error = std::string("no asset ") + id; return false; }
        rel = me->path;
        if (!assets::impulse_response_settings(&me->settings, settings, error)) return false;
    }
    if (rel.empty()) { error = "a convolution names no impulse response"; return false; }
    return project_asset_file(project, rel, file, error);
}

}  // namespace

namespace {

using ResponseTable = std::map<std::string, std::string, std::less<>>;

// A built game's table, kept once it was read; one that is there and does not read says why and is read again by the next load.
std::shared_ptr<const ResponseTable> response_table(std::string_view root, bool& unread) {
    static std::mutex mutex;
    static auto* tables = new std::map<std::string, std::shared_ptr<const ResponseTable>, std::less<>>();
    const std::lock_guard lock(mutex);
    if (const auto it = tables->find(root); it != tables->end()) return it->second;
    const std::string file = platform::join(root, kImpulseResponseTablePath);
    if (!platform::exists(file)) return nullptr;
    std::string text, why;
    core::json::Value doc;
    core::json::ParseError pe;
    const core::json::Value* responses = nullptr;
    if (!platform::read_text(file, text)) why = platform::read_failure(file);
    else if (!core::json::parse(text, doc, pe)) why = "line " + std::to_string(pe.line) + ": " + pe.message;
    else if (responses = doc.type() == core::json::Type::Object ? doc.find("responses") : nullptr; responses == nullptr || responses->type() != core::json::Type::Object) why = "it has no responses";
    if (!why.empty()) {
        core::emit(core::Severity::Warning, "audio", "impulse response table " + file + " does not read: " + why);
        unread = true;
        return nullptr;
    }
    auto table = std::make_shared<ResponseTable>();
    for (const auto& [source, blob] : responses->as_object()) if (blob.type() == core::json::Type::String) table->emplace(source, blob.as_string());
    tables->emplace(std::string(root), table);
    return table;
}

std::string shipped_blob(std::string_view root, std::string_view file, bool& unread) {
    const std::shared_ptr<const ResponseTable> table = response_table(root, unread);
    if (table == nullptr) return {};
    // a project behind a link names its files by the resolved folder
    std::string rel(file);
    for (const std::string& folder : {std::string(root), platform::resolved_path(root)})
        if (!folder.empty() && file.starts_with(folder + "/")) { rel = file.substr(folder.size() + 1); break; }
    const auto found = table->find(rel);
    return found != table->end() ? platform::join(root, found->second) : std::string();
}

constexpr std::array<std::int64_t, 3> kResponseRepeatNs = {250'000'000, 1'000'000'000, 4'000'000'000};  // after a failed read

}  // namespace

std::string impulse_response_blob(std::string_view root, std::string_view file) {
    bool unread = false;
    return shipped_blob(root, file, unread);
}

std::shared_ptr<const ImpulseResponse> load_impulse_response(std::string_view project, std::uint64_t asset, std::string_view path, std::uint32_t rate) {
    auto out = std::make_shared<ImpulseResponse>();
    const std::int64_t t0 = platform::monotonic_ns();
    std::string file, error;
    assets::ImpulseResponseSettings settings;
    std::vector<float> samples;
    assets::ImpulseResponseInfo info;
    std::vector<std::uint8_t> blob;
    if (!ir_source(project, asset, path, file, settings, error)) { out->error = error; return out; }
    // a built game ships the derived blob in the source's place; a project derives from its source, whatever an earlier build wrote
    const bool source = platform::exists(file);
    const std::string derived = source ? std::string() : shipped_blob(project, file, out->unread);
    if (!derived.empty()) {
        if (!platform::read_file(derived, blob)) {
            const std::string why = platform::read_failure(derived);
            out->error = "impulse response " + file + ": its blob " + derived + " does not read: " + why;
            out->unread = true;
            return out;
        }
        if (!assets::read_impulse_response(blob, info, samples, error)) { out->error = "impulse response " + file + ": " + error; return out; }
    } else {
        std::vector<std::uint8_t> bytes;
        assets::AudioClip clip;
        if (!platform::read_file(file, bytes)) {
            const std::string why = platform::read_failure(file);
            out->error = "impulse response " + file + " does not read: " + why;
            out->unread = out->unread || source;
            return out;
        }
        if (!assets::decode_audio(bytes, clip, error)) { out->error = "impulse response " + file + ": " + error; return out; }
        if (!assets::derive_impulse_response(clip.samples, clip.channels, clip.sample_rate, settings, blob, info, error) || !assets::read_impulse_response(blob, info, samples, error)) {
            out->error = "impulse response " + file + ": " + error;
            return out;
        }
    }
    // the blob is 48 kHz: resampled once for a mixer at another rate
    if (rate != info.rate && rate > 0) {
        std::vector<float> resampled;
        if (!assets::resample_bandlimited(samples, info.channels, info.rate, rate, resampled)) { out->error = "impulse response " + file + " does not resample"; return out; }
        samples = std::move(resampled);
    }
    const std::uint32_t frames = info.channels > 0 ? static_cast<std::uint32_t>(samples.size() / info.channels) : 0;
    const std::uint32_t lead = rate != info.rate && info.rate > 0 ? static_cast<std::uint32_t>(static_cast<std::uint64_t>(info.lead_frames) * rate / info.rate) : info.lead_frames;
    out->spectra = dsp::make_ir_spectra(samples.data(), frames, info.channels, lead, static_cast<float>(rate));
    if (out->spectra == nullptr) { out->error = "impulse response " + file + ": no spectra for " + std::to_string(info.channels) + " channels"; return out; }
    out->fallback = dsp::ReverbParams{info.fallback_decay, info.fallback_wet, info.fallback_damping, info.fallback_pre_delay, info.fallback_size};
    out->channels = info.channels;
    out->frames = frames;
    out->lead_frames = lead;
    out->latency_frames = dsp::kHeadBlock - std::min(lead, dsp::kHeadBlock);
    out->gain = info.gain;
    out->band_decay = info.band_decay;
    out->bytes = out->spectra->bytes();
    out->load_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    return out;
}

std::shared_ptr<const ImpulseResponse> Engine::Impl::impulse_response(const EffectDesc& e) {
    for (const IrEntry& x : irs)
        if (x.asset == e.ir && x.path == e.ir_path) return x.ir != nullptr && x.ir->spectra != nullptr ? x.ir : nullptr;
    // first asked for: loaded on the clip worker, the FDN fallback runs until it is ready
    IrEntry entry;
    entry.asset = e.ir;
    entry.path = e.ir_path;
    entry.rate = rate;
    post_response_load(entry);
    irs.push_back(std::move(entry));
    return nullptr;
}

void Engine::Impl::post_response_load(IrEntry& entry) {
    entry.pending = std::make_shared<IrLoad>();
    post_clip_job([load = entry.pending, project = project, asset = entry.asset, path = entry.path, r = entry.rate] {
        std::shared_ptr<const ImpulseResponse> made = load_impulse_response(project, asset, path, r);
        const std::lock_guard lock(load->mutex);
        load->result = std::move(made);
        load->done = true;
    });
}

EffectChain* Engine::Impl::build_chain(const EffectChainDesc& chain_desc, bool slot) {
    std::vector<std::shared_ptr<const ImpulseResponse>> responses(chain_desc.effects.size());
    for (std::size_t i = 0; i < chain_desc.effects.size(); ++i)
        if (chain_desc.effects[i].type == dsp::EffectType::Convolution) responses[i] = impulse_response(chain_desc.effects[i]);
    auto chain = std::make_unique<EffectChain>();
    std::string error;
    if (!chain->build(chain_desc, static_cast<float>(rate), channels, slot, responses, convolution, error)) {
        core::emit(core::Severity::Error, "audio", "effect chain " + chain_desc.id + ": " + error + "; it is bypassed");
        return nullptr;
    }
    return chain.release();
}

bool same_structure(const std::vector<EffectDesc>& a, const std::vector<EffectDesc>& b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](const EffectDesc& x, const EffectDesc& y) { return x.id == y.id && x.type == y.type && x.ir == y.ir && x.ir_path == y.ir_path; });
}

std::unique_ptr<EffectChain> Engine::Impl::make_voice_chain(const std::vector<EffectDesc>& effects, std::uint32_t width) {
    if (effects.empty()) return nullptr;
    auto made = std::make_unique<EffectChain>();
    std::string error;
    if (made->build(EffectChainDesc{{}, effects}, static_cast<float>(rate), width, false, {}, true, error)) return made;
    core::emit(core::Severity::Error, "audio", "the effects of a sound: " + error + "; it plays without");
    return nullptr;
}

bool Engine::Impl::push_voice_chain(int slot, const std::vector<EffectDesc>& effects) {
    const SlotRec* const parts = &slots[static_cast<std::size_t>(slot)];
    std::array<std::unique_ptr<EffectChain>, kMaxBedParts> made;
    std::array<Command, kMaxBedParts> c;
    for (std::uint32_t k = 0; k < parts->parts; ++k) {
        if (k == 0 || made[0] != nullptr) made[k] = make_voice_chain(effects, parts[k].clip->info.channels);
        c[k].type = CommandType::Chain;
        c[k].slot = static_cast<std::uint16_t>(static_cast<std::uint32_t>(slot) + k);
        c[k].generation = parts->generation;
        c[k].chain = ChainCommand{2, 0, made[k].get(), -1};
    }
    if (!push_all(c.data(), parts->parts)) return false;
    for (std::unique_ptr<EffectChain>& m : made) (void)m.release();
    return true;
}

void Engine::Impl::voice_effects(Voice& v, const std::vector<EffectDesc>& effects) {
    const bool same = same_structure(v.effects, effects);
    if (same && v.slot >= 0 && !v.effects_unsent) {
        const SlotRec& s = slots[static_cast<std::size_t>(v.slot)];
        const std::uint64_t at = frame_dt > 0 ? frame_at(std::min(frame_dt, kFxRampSeconds)) : 0;
        changed_values(v.effects, effects, [&](std::uint32_t effect, std::uint32_t param, float value) {
            std::array<Command, kMaxBedParts> c;
            for (std::uint32_t k = 0; k < s.parts; ++k) {
                c[k].type = CommandType::EffectParam;
                c[k].slot = static_cast<std::uint16_t>(static_cast<std::uint32_t>(v.slot) + k);
                c[k].generation = s.generation;
                c[k].at = at;
                c[k].effect = EffectParamCommand{2, 0, static_cast<std::uint8_t>(effect), param, value};
            }
            v.effects_unsent = !push_all(c.data(), s.parts) || v.effects_unsent;
        });
    }
    v.effects = effects;
    if (!same && v.slot >= 0) v.effects_unsent = !push_voice_chain(v.slot, v.effects);
}

bool Engine::Impl::give_response(const IrEntry& loaded, const EffectChain& chain, std::uint8_t target, std::uint8_t index) {
    const std::vector<EffectDesc>& effects = chain.desc().effects;
    for (std::size_t k = 0; k < effects.size(); ++k) {
        if (effects[k].type != dsp::EffectType::Convolution || effects[k].ir != loaded.asset || effects[k].ir_path != loaded.path) continue;
        auto carrier = std::make_unique<EffectChain>();
        carrier->carry(*loaded.ir, static_cast<float>(rate));
        Command c;
        c.type = CommandType::Chain;
        c.chain = ChainCommand{target, index, carrier.get(), static_cast<std::int32_t>(k)};
        if (!push(c)) return false;
        (void)carrier.release();
    }
    return true;
}

void Engine::Impl::give_response(const IrEntry& loaded) {
    if (!convolution || loaded.ir == nullptr || loaded.ir->spectra == nullptr) return;
    // a full ring: the chain is built again with the response
    for (std::size_t i = 0; i < buses.size(); ++i)
        if (buses[i].chain != nullptr && !buses[i].chain_dirty && !give_response(loaded, *buses[i].chain, 0, static_cast<std::uint8_t>(i))) buses[i].chain_dirty = true;
    for (std::size_t s = 0; s < slot_chains.size(); ++s)
        if (slot_chains[s].live != nullptr && !give_response(loaded, *slot_chains[s].live, 1, static_cast<std::uint8_t>(s))) slot_chains[s].serial = 0;
}

void Engine::Impl::tick_chains() {
    JAGE_PROFILE_ZONE("audio.chains", "audio");
    if (mixer == nullptr) return;
    EffectChain* old = nullptr;
    while (mixer->retired.pop(old)) delete old;
    // responses that finished loading since the last frame
    for (IrEntry& x : irs) {
        if (x.pending == nullptr) {
            if (x.repeat_ns != 0 && now_ns() >= x.repeat_ns) { x.repeat_ns = 0; post_response_load(x); }
            continue;
        }
        {
            const std::lock_guard lock(x.pending->mutex);
            if (!x.pending->done) continue;
            x.ir = x.pending->result;
        }
        x.pending.reset();
        const bool again = x.ir != nullptr && x.ir->unread && x.ir->spectra == nullptr && x.repeats < kResponseRepeatNs.size();
        if (again) x.repeat_ns = now_ns() + kResponseRepeatNs[x.repeats++];
        if (x.ir != nullptr && !x.ir->error.empty()) core::emit(core::Severity::Warning, "audio", x.ir->error + "; its convolution runs the FDN" + (again ? ", the read is repeated" : ""));
        give_response(x);
    }
    for (std::size_t i = 0; i < buses.size(); ++i) {
        BusRec& b = buses[i];
        if (!b.chain_dirty) continue;
        EffectChain* made = nullptr;
        if (!b.desc.effects.empty()) {
            // it starts where the snapshots hold its parameters now
            EffectChainDesc now{b.desc.id, b.desc.effects};
            for (const BusRec::FxParam& f : b.fx) if (f.effect < now.effects.size()) store(now.effects[f.effect], f.param, f.value);
            made = build_chain(now, false);
        }
        Command c;
        c.type = CommandType::Chain;
        c.chain = ChainCommand{0, static_cast<std::uint8_t>(i), made, -1};
        if (!push(c)) { delete made; continue; }  // a full ring: built again next frame
        b.chain = made;
        b.chain_dirty = false;
    }
    // each slot runs its owner's chain, or the FDN
    for (std::size_t s = 0; s < reverb_slots.size() && s < slot_chains.size(); ++s) {
        const ReverbSlot& r = reverb_slots[s];
        std::uint32_t want = 0;
        if (r.owner == SlotOwner::Zone && !r.releasing)
            for (const ZoneState& z : zone_states) if (z.entity == r.entity) want = z.chain;
        if (want > chain_descs.size()) want = 0;
        SlotChain& sc = slot_chains[s];
        const std::uint64_t serial = want != 0 ? chain_serials[want - 1] : 0;
        if (r.releasing && sc.chain != 0) continue;  // its tail rings out on the chain it has
        if (sc.chain == want && sc.serial == serial) continue;
        EffectChain* made = want != 0 ? build_chain(chain_descs[want - 1], true) : nullptr;
        Command c;
        c.type = CommandType::Chain;
        c.chain = ChainCommand{1, static_cast<std::uint8_t>(s), made, -1};
        if (!push(c)) { delete made; continue; }
        sc.chain = want;
        sc.serial = serial;
        sc.live = made;
    }
}

// ---------- the snapshots' effect parameters ----------

void Engine::Impl::gather_fx() {
    fx_dirty = false;
    for (BusRec& b : buses) {
        std::vector<BusRec::FxParam> kept;
        for (const Snapshot& s : snapshots)
            for (const SnapshotBus& sb : s.buses) {
                if (sb.bus != b.desc.id) continue;
                for (const SnapshotEffect& se : sb.effects) {
                    const int e = effect_index(b.desc.effects, se.effect);
                    std::uint32_t param = 0;
                    if (e < 0 || !effect_param_named(b.desc.effects[static_cast<std::size_t>(e)].type, se.param, param)) continue;
                    if (std::any_of(kept.begin(), kept.end(), [&](const BusRec::FxParam& f) { return f.effect == static_cast<std::uint32_t>(e) && f.param == param; })) continue;
                    BusRec::FxParam f;
                    f.effect = static_cast<std::uint32_t>(e);
                    f.param = param;
                    f.base = effect_value(b.desc.effects[static_cast<std::size_t>(e)], param);
                    // a parameter it held already keeps its transition's state
                    for (const BusRec::FxParam& old : b.fx) {
                        if (old.effect != f.effect || old.param != f.param) continue;
                        const float base = f.base;
                        f = old;
                        f.base = base;
                    }
                    if (f.fresh) f.value = f.base;
                    kept.push_back(f);
                }
            }
        b.fx = std::move(kept);
    }
}

namespace {
const SnapshotEffect* snapshot_effect(const Snapshot& s, const std::string& bus, const std::string& effect, const std::string& param) {
    for (const SnapshotBus& sb : s.buses) {
        if (sb.bus != bus) continue;
        for (const SnapshotEffect& se : sb.effects) if (se.effect == effect && se.param == param) return &se;
    }
    return nullptr;
}
}  // namespace

void Engine::Impl::fx_transition(const std::vector<const Snapshot*>& chosen, const std::vector<float>& weights, float total) {
    if (fx_dirty) gather_fx();
    for (BusRec& b : buses)
        for (BusRec::FxParam& f : b.fx) {
            const EffectDesc& e = b.desc.effects[f.effect];
            const std::string param = effect_param_name(e.type, f.param);
            f.from = f.manual;
            BusRec::FxBlend to{0, 0};
            const bool switches = effect_param_switches(e.type, f.param);
            float heaviest = -1;
            for (std::size_t i = 0; i < chosen.size(); ++i) {
                const float w = total > 0 ? std::max(0.0f, weights[i]) / total : 1.0f / static_cast<float>(chosen.size());
                const SnapshotEffect* se = snapshot_effect(*chosen[i], b.desc.id, e.id, param);
                if (switches) {
                    if (w > heaviest) to = se != nullptr ? BusRec::FxBlend{se->value, 0} : BusRec::FxBlend{0, 1};
                    heaviest = std::max(heaviest, w);
                } else if (se != nullptr) to.value += w * se->value;
                else to.own += w;
            }
            f.to = to;
        }
}

// The transition's value over the parameter's own, then the weighted layers, as tick_layers pulls bus volumes. A switch follows the
// heaviest layer once the layers together weigh a half.
float Engine::Impl::fx_value(const BusRec& b, const BusRec::FxParam& f) const {
    const float manual = f.manual.value + f.manual.own * f.base;
    const EffectDesc& e = b.desc.effects[f.effect];
    const std::string param = effect_param_name(e.type, f.param);
    float total = 0, sum = 0, heaviest = 0, chosen = 0;
    for (std::size_t i = 0; i < snapshots.size() && i < layer_weights.size(); ++i) {
        if (!(layer_weights[i] > 0)) continue;
        const SnapshotEffect* se = snapshot_effect(snapshots[i], b.desc.id, e.id, param);
        if (se == nullptr) continue;
        total += layer_weights[i];
        sum += layer_weights[i] * se->value;
        if (layer_weights[i] > heaviest) { heaviest = layer_weights[i]; chosen = se->value; }
    }
    if (effect_param_switches(e.type, f.param)) return total < 0.5f ? manual : chosen;
    if (total <= 0) return manual;
    return (1 - std::min(1.0f, total)) * manual + sum * (total > 1 ? 1.0f / total : 1.0f);
}

void Engine::Impl::tick_fx() {
    if (fx_dirty) gather_fx();
    const float t = std::clamp(transition, 0.0f, 1.0f);
    for (BusRec& b : buses)
        for (BusRec::FxParam& f : b.fx) {
            // a switch turns at half the time
            const bool switches = effect_param_switches(b.desc.effects[f.effect].type, f.param);
            if (t >= 1 || (switches && t >= 0.5f)) f.manual = f.to;
            else f.manual = switches ? f.from : BusRec::FxBlend{f.from.value + (f.to.value - f.from.value) * t, f.from.own + (f.to.own - f.from.own) * t};
            f.value = fx_value(b, f);
        }
}

void Engine::Impl::push_fx() {
    for (std::size_t i = 0; i < buses.size(); ++i) {
        BusRec& b = buses[i];
        for (BusRec::FxParam& f : b.fx) {
            if (!f.fresh && f.value == f.sent) continue;
            Command c;
            c.type = CommandType::EffectParam;
            c.at = !f.fresh && frame_dt > 0 && !snapshot_jump ? frame_at(std::min(frame_dt, kFxRampSeconds)) : 0;
            c.effect = EffectParamCommand{0, static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(f.effect), f.param, f.value};
            if (!push(c)) continue;
            f.sent = f.value;
            f.fresh = false;
        }
    }
}

// ---------- the API ----------

Engine::ChainId Engine::define_chain(const EffectChainDesc& chain) {
    Impl& m = *impl_;
    ChainId id = find_chain(chain.id);
    EffectChainDesc kept = chain;
    if (kept.effects.size() > kMaxChainEffects) kept.effects.resize(kMaxChainEffects);
    if (id == 0) {
        m.chain_descs.push_back(std::move(kept));
        m.chain_serials.push_back(1);
        return static_cast<ChainId>(m.chain_descs.size());
    }
    m.chain_descs[id - 1] = std::move(kept);
    ++m.chain_serials[id - 1];
    return id;
}

Engine::ChainId Engine::find_chain(std::string_view id) const noexcept {
    const Impl& m = *impl_;
    if (id.empty()) return 0;
    for (std::size_t i = 0; i < m.chain_descs.size(); ++i) if (m.chain_descs[i].id == id) return static_cast<ChainId>(i + 1);
    return 0;
}

const EffectChainDesc* Engine::chain(ChainId id) const noexcept {
    const Impl& m = *impl_;
    return id >= 1 && id <= m.chain_descs.size() ? &m.chain_descs[id - 1] : nullptr;
}

bool Engine::set_effect(BusId bus, std::string_view effect, std::string_view param, float value, double seconds) {
    Impl& m = *impl_;
    if (bus >= m.buses.size() || !std::isfinite(value)) return false;
    Impl::BusRec& b = m.buses[bus];
    const int e = effect_index(b.desc.effects, effect);
    std::uint32_t p = 0;
    if (e < 0 || !effect_param_named(b.desc.effects[static_cast<std::size_t>(e)].type, param, p)) return false;
    store(b.desc.effects[static_cast<std::size_t>(e)], p, value);
    const float stored = effect_value(b.desc.effects[static_cast<std::size_t>(e)], p);
    // under a snapshot's transition or a layer the parameter moves by the share its own value has there
    Impl::BusRec::FxParam* held = nullptr;
    for (Impl::BusRec::FxParam& f : b.fx) if (f.effect == static_cast<std::uint32_t>(e) && f.param == p) held = &f;
    float live = stored;
    if (held != nullptr) { held->base = stored; live = held->value = m.fx_value(b, *held); }
    if (m.mixer == nullptr) return true;
    Command c;
    c.type = CommandType::EffectParam;
    c.at = seconds > 0 ? m.frame_at(seconds) : 0;
    c.effect = EffectParamCommand{0, static_cast<std::uint8_t>(bus), static_cast<std::uint8_t>(e), p, live};
    if (!m.push(c)) return false;
    if (held != nullptr) { held->sent = live; held->fresh = false; }
    return true;
}

float Engine::effect(BusId bus, std::string_view effect, std::string_view param) const noexcept {
    const Impl& m = *impl_;
    if (bus >= m.buses.size()) return std::numeric_limits<float>::quiet_NaN();
    const Impl::BusRec& b = m.buses[bus];
    const int e = effect_index(b.desc.effects, effect);
    std::uint32_t p = 0;
    if (e < 0 || !effect_param_named(b.desc.effects[static_cast<std::size_t>(e)].type, param, p)) return std::numeric_limits<float>::quiet_NaN();
    const float own = effect_value(b.desc.effects[static_cast<std::size_t>(e)], p);
    for (Impl::BusRec::FxParam f : b.fx) {
        if (f.effect != static_cast<std::uint32_t>(e) || f.param != p) continue;
        f.base = own;
        return m.fx_value(b, f);
    }
    return own;
}

void Engine::set_convolution(bool on) {
    Impl& m = *impl_;
    if (m.convolution == on) return;
    m.convolution = on;
    for (Impl::BusRec& b : m.buses) if (!b.desc.effects.empty()) b.chain_dirty = true;
    for (Impl::SlotChain& sc : m.slot_chains) sc.serial = 0;
}

bool Engine::convolution() const noexcept { return impl_->convolution; }

void Engine::set_reverb_slots(std::uint32_t slots) { impl_->slot_limit = std::clamp<std::uint32_t>(slots, 1, kMaxReverbSlots); }
std::uint64_t Engine::chain_swaps() const noexcept { return impl_->mixer != nullptr ? impl_->mixer->chain_swaps.load(std::memory_order_relaxed) : 0; }

void Engine::set_return_bus(std::string_view bus) {
    Impl& m = *impl_;
    const BusId b = find_bus(bus);
    m.return_bus = b == 0xFFFFFFFFu ? kMasterBus : b;
    for (Impl::ReverbSlot& r : m.reverb_slots) r.sent_any = false;
}

std::string Engine::return_bus() const {
    const Impl& m = *impl_;
    return m.return_bus < m.buses.size() ? m.buses[m.return_bus].desc.id : std::string("master");
}

}  // namespace jage::audio
