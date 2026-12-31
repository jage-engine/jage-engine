#include "framework_platform.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/scripting/managed_call.hpp"
#include "jage/scripting/scripting.hpp"
#include <utility>

namespace jage::framework {
namespace {
using namespace jage::core::json;
using R = PlatformResult;
using K = StorageKind;
enum GatewayOp : std::uint32_t { User, Installed, Subscribed, Overlay, List, Read, Remote, Replace, Resolve, Delete, State, Space, Authenticate, AccountEvent, OwnershipEvent, Dismissed, Handheld, TextInputShow, TextInputPoll, TextInputDismiss, Committed };

std::string text(const Value& input, std::string_view key) {
    const auto* value = input.find(key);
    return value && value->type() == Type::String ? value->as_string() : "";
}

std::int64_t number(const Value& input, std::string_view key, std::int64_t fallback = 0) {
    const auto* value = input.find(key);
    return value && value->type() == Type::Int ? value->as_int() : fallback;
}

bool flag(const Value& input, std::string_view key, bool fallback = false) {
    const auto* value = input.find(key);
    return value && value->type() == Type::Bool ? value->as_bool() : fallback;
}

R invoke(JagePlatformFn fn, GatewayOp op, std::string_view key = {}, const Bytes& bytes = {}, Bytes* out = nullptr) {
    if (!fn) return R::NotSupported;
    std::uint32_t size = 0;
    void* data = nullptr;
    const auto status = jage::scripting::managed_call(fn, op, key.data(), static_cast<std::uint32_t>(key.size()), bytes.data(), static_cast<std::uint32_t>(bytes.size()), &size, &data);
    if (data) {
        const auto* start = static_cast<std::uint8_t*>(data);
        if (out) out->assign(start, start + size);
        jage::scripting::api().memory_free(data);
    } else if (size) return R::IoFailure;
    return static_cast<R>(status);
}

Value query(JagePlatformFn fn, GatewayOp op, std::string_view key = {}) {
    Bytes out;
    Value value;
    ParseError error;
    if (invoke(fn, op, key, {}, &out) == R::Ok) parse(std::string(out.begin(), out.end()), value, error);
    return value;
}

PlatformUser account(JagePlatformFn fn) {
    const auto value = query(fn, User);
    return {text(value, "id"), text(value, "name"), static_cast<std::uint64_t>(number(value, "handle"))};
}

Value user_json(const PlatformUser& user) {
    return Object{{"id", user.id}, {"name", user.name}, {"handle", Value::unsigned_literal(user.handle)}};
}

Value metadata_json(const StorageMetadata& metadata) {
    Object fields;
    for (const auto& [key, value] : metadata.values) fields.emplace_back(key, value);
    Array icon;
    for (auto byte : metadata.icon) icon.emplace_back(static_cast<int>(byte));
    return Object{{"fields", std::move(fields)}, {"icon", std::move(icon)}};
}

CloudGateway gateway_for(JagePlatformFn fn) {
    CloudGateway cloud;
    cloud.account = [fn] { return account(fn).id; };
    cloud.list = [fn](std::vector<std::string>& paths) {
        const auto value = query(fn, List);
        if (value.type() != Type::Array) return R::IoFailure;
        for (const auto& name : value.as_array()) paths.push_back(name.as_string());
        return R::Ok;
    };
    cloud.state = [fn](auto name) {
        const auto value = query(fn, State, name);
        return value.type() == Type::Int ? static_cast<SyncState>(value.as_int()) : SyncState::Offline;
    };
    cloud.read = [fn](auto name, bool remote, Bytes& out) { return invoke(fn, remote ? Remote : Read, name, {}, &out); };
    cloud.replace = [fn](auto name, const Bytes& bytes, const StorageMetadata& metadata, bool resolve) {
        const auto request = write_line(Object{{"name", name}, {"metadata", metadata_json(metadata)}});
        return invoke(fn, resolve ? Resolve : Replace, request, bytes);
    };
    cloud.remove = [fn](auto name) { return invoke(fn, Delete, name); };
    cloud.space = [fn] {
        const auto value = query(fn, Space);
        return StorageSpace{number(value, "free", -1), number(value, "quota", -1), number(value, "used")};
    };
    return cloud;
}
}  // namespace

void PlatformRuntime::deliver_commits() {
    while (!commits.empty()) {
        const auto result = commits.front().second.result();
        if (!result) return;
        const auto id = commits.front().first;
        commits.pop_front();
        invoke(gateway, Committed, std::to_string(id), {static_cast<std::uint8_t>(*result)});
    }
}

void PlatformRuntime::drain() {
    storage.drain();
    deliver_commits();
}

void PlatformRuntime::tick(float dt) {
    deliver_commits();
    services.tick(dt);
    elapsed += static_cast<double>(dt);
    if (elapsed < 1 || storage.pending()) return;
    elapsed = 0;
    if (keys.dirty() && !keys.stale()) (void)keys.save(true);
    else if (storage.dirty()) (void)storage.persist();
}

void PlatformRuntime::detach() {
    storage.drain();
    commits.clear();
    if (!gateway && keys.dirty() && !keys.stale()) (void)keys.save();
    if (storage.dirty()) (void)storage.persist();
    services.cancel_text_input();
    gateway = nullptr;
    services.user_event = {};
    services.entitlements_changed = {};
    services.messages.dismissed = {};
    auto display = std::move(services.messages.display);
    services.messages = {};
    services.messages.display = std::move(display);
    services.text_input({});
    services.entitlements({});
    services.accounts({});
    select(local_storage_kind());
}

void PlatformRuntime::select(K kind, bool background) {
    drain();
    auto cloud = kind == K::ICloud ? icloud_documents() : gateway_for(gateway);
    if (kind == K::Steam) cloud.background_commits = background;
    storage = Storage({}, kind, std::move(cloud));
    keys = KeyValueStore(storage);
}

PlatformResult PlatformRuntime::call(const Value& input, std::span<const std::uint8_t> bytes, JagePlatformFn provider, Bytes& output) {
    const auto op = text(input, "op");
    const auto user = text(input, "user"), name = text(input, "name"), blob = text(input, "blob");
    const auto reply = [&](const Value& value) {
        const auto json = write_line(value);
        output.assign(json.begin(), json.end());
        return R::Ok;
    };
    if (op == "attach") {
        gateway = provider;
        services.user_event = [this](UserEvent event, const PlatformUser& u) {
            invoke(gateway, AccountEvent, write_line(Object{{"event", static_cast<int>(event)}, {"user", user_json(u)}}));
        };
        services.entitlements_changed = [this] { invoke(gateway, OwnershipEvent); };
        services.messages.dismissed = [this] { invoke(gateway, Dismissed); };
        return R::Ok;
    }
    if (op == "flush") {
        drain();
        return keys.dirty() && !keys.stale() ? keys.save() : storage.persist();
    }
    if (op == "provider") {
        const auto kind = static_cast<K>(number(input, "kind"));
        if (kind < K::Desktop || kind > K::PlayGames) return R::InvalidArgument;
#if !defined(__APPLE__)
        if (kind == K::ICloud) return R::NotSupported;
#endif
        select(kind, flag(input, "background"));
        if (kind == K::Steam) {
            SteamGateway steam;
            steam.game = static_cast<std::uint32_t>(number(input, "game"));
            steam.user = [this] { return account(gateway); };
            steam.installed = [this](auto app) { return invoke(gateway, Installed, std::to_string(app)) == R::Ok; };
            steam.subscribed = [this](auto app) { return invoke(gateway, Subscribed, std::to_string(app)) == R::Ok; };
            steam.overlay = [this](auto app) { return invoke(gateway, Overlay, std::to_string(app)) == R::Ok; };
            steam.text_input.handheld = [this] { return invoke(gateway, Handheld) == R::Ok; };
            steam.text_input.show = [this](const TextInputRequest& req) {
                const auto body = write_line(Object{
                    {"description", req.description},
                    {"initial", req.mode == TextInputMode::Password ? std::string{} : req.initial},
                    {"mode", static_cast<int>(req.mode)},
                    {"maxChars", static_cast<int>(req.max_chars)},
                    {"x", req.x}, {"y", req.y}, {"width", req.width}, {"height", req.height}
                });
                return invoke(gateway, TextInputShow, body) == R::Ok;
            };
            steam.text_input.poll = [this](TextInputReply& out) {
                Bytes raw;
                if (invoke(gateway, TextInputPoll, {}, {}, &raw) != R::Ok) return false;
                Value val;
                ParseError err;
                if (!parse(std::string(raw.begin(), raw.end()), val, err)) return false;
                out.submitted = flag(val, "submitted");
                out.text = text(val, "text");
                return true;
            };
            steam.text_input.dismiss = [this] { (void)invoke(gateway, TextInputDismiss); };
            services.steam(std::move(steam));
        } else {
            if (!flag(input, "keepTextInput")) services.text_input({});
            services.entitlements({});
            AccountProvider accounts;
            if (kind == K::PlayGames) {
                accounts.users = [this] {
                    auto current = account(gateway);
                    std::vector<PlatformUser> users;
                    if (!current.id.empty() && current.id != "0") users.push_back(std::move(current));
                    return users;
                };
                accounts.request = [this](bool add, bool) { return add ? R::NotSupported : services.primary() ? R::Ok : invoke(gateway, Authenticate); };
            }
            services.accounts(std::move(accounts));
        }
        return R::Ok;
    }
    if (op == "picker") return services.has_picker() ? R::Ok : R::NotSupported;
    if (op == "canSignOut") return services.can_sign_out() ? R::Ok : R::NotSupported;
    if (op == "signedIn") return services.signed_in(user) ? R::Ok : R::SignedOut;
    if (op == "users") {
        Array users;
        for (const auto& u : services.users()) users.push_back(user_json(u));
        return reply(users);
    }
    if (op == "request") return services.request_user(flag(input, "add"), flag(input, "online"));
    if (op == "signOut") return services.sign_out(user);
    if (op == "refresh") { services.refresh(); return R::Ok; }
    if (op == "handheld") return services.handheld_session() ? R::Ok : R::NotFound;
    if (op == "hasTextInput") return services.text_input_available() ? R::Ok : R::NotSupported;
    if (op == "textInputActive") return services.text_input_active() ? R::Ok : R::NotFound;
    if (op == "textInputProvider") {
        if (!flag(input, "enabled")) { services.text_input({}); return R::Ok; }
        TextInputProvider ti;
        ti.handheld = [this] { return invoke(gateway, Handheld) == R::Ok; };
        ti.show = [this](const TextInputRequest& req) {
            const auto body = write_line(Object{
                {"description", req.description},
                {"initial", req.mode == TextInputMode::Password ? std::string{} : req.initial},
                {"mode", static_cast<int>(req.mode)},
                {"maxChars", static_cast<int>(req.max_chars)},
                {"x", req.x}, {"y", req.y}, {"width", req.width}, {"height", req.height}
            });
            return invoke(gateway, TextInputShow, body) == R::Ok;
        };
        ti.poll = [this](TextInputReply& out) {
            Bytes raw;
            if (invoke(gateway, TextInputPoll, {}, {}, &raw) != R::Ok) return false;
            Value val;
            ParseError err;
            if (!parse(std::string(raw.begin(), raw.end()), val, err)) return false;
            out.submitted = flag(val, "submitted");
            out.text = text(val, "text");
            return true;
        };
        ti.dismiss = [this] { (void)invoke(gateway, TextInputDismiss); };
        services.text_input(std::move(ti));
        return R::Ok;
    }
    if (op == "catalog") {
        std::vector<Entitlement> catalog;
        const auto* items = input.find("items");
        if (!items || items->type() != Type::Array) return R::InvalidArgument;
        for (const auto& item : items->as_array())
            catalog.push_back({text(item, "id"), text(item, "url"), static_cast<std::uint32_t>(number(item, "app")), flag(item, "installed", true)});
        services.set_catalog(std::move(catalog), text(input, "url"));
        return R::Ok;
    }
    if (op == "owned") {
        std::set<std::string> ids;
        const auto* items = input.find("ids");
        if (!items || items->type() != Type::Array) return R::InvalidArgument;
        for (const auto& item : items->as_array()) ids.insert(item.as_string());
        services.set_owned(std::move(ids));
        return R::Ok;
    }
    if (op == "entitlements") {
        Object items;
        for (const auto& item : services.known()) items.emplace_back(item.id, services.owned(item.id));
        return reply(items);
    }
    if (op == "has") return services.owned(name) ? R::Ok : R::NotFound;
    if (op == "store") return services.open_store(name) ? R::Ok : R::NotSupported;
    if (op == "error") {
        services.messages.show({static_cast<ErrorKind>(number(input, "kind")), text(input, "title"), text(input, "message"),
                                text(input, "detail"), static_cast<int>(number(input, "code", -1))}, text(input, "language"));
        return R::Ok;
    }
    if (op == "storage") return reply(Object{{"user", storage.primary()}, {"kind", static_cast<int>(storage.kind())}});
    if (op == "storageUsers") {
        const auto users = storage.users();
        return reply(Object{{"kind", static_cast<int>(storage.kind())}, {"users", Array(users.begin(), users.end())}});
    }
    if (op == "validName") return storage_name(name) ? R::Ok : R::InvalidName;
    if (op == "loadKeys") return keys.load();
    if (op == "saveKeys") return keys.save();
    if (op == "eraseKeys") return keys.erase();
    if (op == "removeKey") return keys.remove(name) ? R::Ok : R::NotFound;
    if (op == "getKey") {
        const auto* value = keys.get(name);
        return value ? reply(*value) : R::NotFound;
    }
    if (op == "setKey") return input.find("value") && keys.set(name, *input.find("value")) ? R::Ok : R::Closed;
    if (op == "keyState") return reply(Object{{"dirty", keys.dirty()}, {"stale", keys.stale()}, {"readOnly", keys.read_only()}});
    if (number(input, "backend", -1) != static_cast<int>(storage.kind()) || !storage.signed_in(user)) return R::SignedOut;
    if (op == "persist") return storage.persist();
    if (op == "capabilities") {
        const auto caps = storage.capabilities(user);
        return reply(Object{{"cloud", caps.cloud}, {"remote", caps.remote_read}, {"persist", caps.persists_after_commit},
                            {"max", caps.max_container_bytes}, {"background", storage.supports_background_commits(user)}});
    }
    if (op == "sync") {
        auto check = storage;
        Array changed, conflicts;
        check.external_change = [&](auto, auto id) { changed.emplace_back(id); };
        check.conflict_detected = [&](auto, auto id) { conflicts.emplace_back(id); };
        SyncState state{};
        const auto status = check.sync(user, state);
        if (status != R::Ok) return status;
        return reply(Object{{"state", static_cast<int>(state)}, {"changes", std::move(changed)}, {"conflicts", std::move(conflicts)}});
    }
    const auto side = static_cast<Version>(number(input, "side"));
    if (op == "read") return storage.read(user, name, blob, output, side);
    if (op == "write") return storage.write(user, name, blob, Bytes(bytes.begin(), bytes.end()), flag(input, "automatic"));
    if (op == "delete") return storage.erase(user, name, blob);
    if (op == "resolve") return storage.resolve(user, name, side);
    if (op == "state") return reply(static_cast<int>(storage.state(user, name)));
    if (op == "space") {
        const auto space = storage.space(user);
        return reply(Object{{"free", space.free}, {"used", space.used}, {"quota", space.quota}});
    }
    if (op == "budget") {
        const auto& limit = storage.budget();
        return reply(Object{{"writes", storage.writes()}, {"bytes", storage.bytes_written()}, {"dirty", storage.dirty()},
                            {"calls", limit.max_writes_per_minute}, {"size", limit.max_bytes_per_minute},
                            {"seconds", static_cast<int>(limit.window_seconds)}, {"automatic", static_cast<double>(limit.automatic_share)}});
    }
    if (op == "list" || op == "conflicts") {
        std::vector<std::string> paths;
        const auto status = op == "list" ? storage.list(user, paths) : storage.conflicts(user, paths);
        if (status != R::Ok) return status;
        return reply(Array(paths.begin(), paths.end()));
    }
    if (op == "info") {
        StorageInfo info;
        const auto status = storage.info(user, name, info, side);
        if (status != R::Ok) return status;
        Object blobs;
        for (const auto& [id, size] : info.blobs) blobs.emplace_back(id, size);
        return reply(Object{{"metadata", metadata_json(info.metadata)}, {"bytes", info.size}, {"time", info.modified_ns}, {"blobs", blobs}});
    }
    if (op == "commit" || op == "commitAsync") {
        const bool async = op == "commitAsync";
        const bool create = flag(input, "create", true), merge = flag(input, "merge"), automatic = flag(input, "automatic");
        StorageTransaction tx;
        if (!async) {
            const auto status = storage.begin(user, name, tx, create, merge);
            if (status != R::Ok) return status;
        }
        const auto* changes = input.find("changes");
        if (!changes || changes->type() != Type::Object) return R::InvalidArgument;
        for (const auto& [id, length] : changes->as_object()) {
            if (length.is_null()) tx.changes[id] = std::nullopt;
            else {
                if (length.type() != Type::Int || length.as_uint() > bytes.size()) return R::InvalidArgument;
                const auto part = bytes.first(static_cast<std::size_t>(length.as_uint()));
                tx.changes[id] = Bytes(part.begin(), part.end());
                bytes = bytes.subspan(part.size());
            }
        }
        if (const auto* fields = input.find("fields")) {
            if (fields->type() != Type::Object) return R::InvalidArgument;
            auto& metadata = tx.metadata.emplace();
            for (const auto& [id, value] : fields->as_object()) metadata.values[id] = value.as_string();
            metadata.icon.assign(bytes.begin(), bytes.end());
        } else if (!bytes.empty()) return R::InvalidArgument;
        if (!async) return tx.commit(automatic);
        commits.emplace_back(number(input, "id"), storage.commit_async(user, name, std::move(tx), create, merge, automatic));
        return R::Ok;
    }
    return R::InvalidArgument;
}
}  // namespace jage::framework
