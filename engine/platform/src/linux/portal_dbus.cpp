// The desktop portal's file chooser (org.freedesktop.portal.FileChooser, its public documentation) in a conversation on a thread of its own.
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <utility>

#include "dbus_api.hpp"
#include "file_chooser.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/doctor.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform::linux_desktop {
namespace {

constexpr const char* kPortal = "org.freedesktop.portal.Desktop";
constexpr const char* kObject = "/org/freedesktop/portal/desktop";
constexpr const char* kFileChooser = "org.freedesktop.portal.FileChooser";
constexpr const char* kRequest = "org.freedesktop.portal.Request";
constexpr std::int64_t kAnswerNs = 8'000'000'000;  // for a method's reply, the portal's own start in it; the person takes any time
constexpr int kReadMs = 50;
constexpr std::uint32_t kFolders = 3;  // the interface version whose OpenFile chooses folders

// The library ends the process over text that is not UTF-8.
std::string bus_text(std::string_view text) {
    std::string clean = core::finding_text(text, 4096);
    if (core::valid_utf8(clean)) return clean;
    for (char& c : clean) if (static_cast<unsigned char>(c) >= 0x80) c = '?';
    return clean;
}

// What the asking thread and the conversation share; the conversation may end after the asker went.
struct Talk {
    std::mutex mutex;
    Chooser::State state = Chooser::State::Open;
    std::vector<std::string> paths;
    std::string why;
    std::atomic<bool> dropped{false};
};

class Conversation {
public:
    Conversation(const dbus::Api& bus, const std::atomic<bool>* dropped) : bus_(bus), dropped_(dropped) {}
    ~Conversation() {
        for (auto& [serial, m] : replies_) bus_.dbus_message_unref(m);
        dbus::close(bus_, connection_);
    }
    Conversation(const Conversation&) = delete;
    Conversation& operator=(const Conversation&) = delete;

    [[nodiscard]] bool open(const std::string& address, std::string& why) {
        connection_ = dbus::connect(bus_, address, why);
        return connection_ != nullptr;
    }

    [[nodiscard]] std::uint32_t version(std::int64_t wait_ns, std::string& why) {
        dbus::Message* call = bus_.dbus_message_new_method_call(kPortal, kObject, "org.freedesktop.DBus.Properties", "Get");
        dbus::Iter args{};
        bus_.dbus_message_iter_init_append(call, &args);
        text(args, dbus::kString, kFileChooser);
        text(args, dbus::kString, "version");
        dbus::Message* reply = answer(call, wait_ns, why);
        if (reply == nullptr) return 0;
        std::uint32_t found = 0;
        dbus::Iter at{}, value{};
        if (bus_.dbus_message_iter_init(reply, &at) != 0 && bus_.dbus_message_iter_get_arg_type(&at) == dbus::kVariant) {
            bus_.dbus_message_iter_recurse(&at, &value);
            if (bus_.dbus_message_iter_get_arg_type(&value) == dbus::kUint32) bus_.dbus_message_iter_get_basic(&value, &found);
        }
        bus_.dbus_message_unref(reply);
        if (found == 0) why = "it names no version of its file chooser";
        return found;
    }

    [[nodiscard]] Chooser::State ask(const FileQuestion& q, std::vector<std::string>& out, std::string& why) {
        bus_.dbus_bus_add_match(connection_, "type='signal',interface='org.freedesktop.portal.Request',member='Response'", nullptr);
        bus_.dbus_bus_add_match(connection_, "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.freedesktop.portal.Desktop'", nullptr);
        const std::uint32_t found = version(kAnswerNs, why);
        if (found == 0) return Chooser::State::Failed;
        if (q.kind == FileDialogKind::Folder && found < kFolders) { why = "its version " + std::to_string(found) + " chooses no folders"; return Chooser::State::Failed; }

        const std::int64_t asked = monotonic_ns();
        dbus::Message* reply = answer(question(q), kAnswerNs, why);
        if (reply == nullptr) return Chooser::State::Failed;
        dbus::Iter at{};
        const char* handle = nullptr;
        if (bus_.dbus_message_iter_init(reply, &at) != 0 && bus_.dbus_message_iter_get_arg_type(&at) == dbus::kObjectPath) bus_.dbus_message_iter_get_basic(&at, &handle);
        const std::string request = handle != nullptr ? handle : "";
        bus_.dbus_message_unref(reply);
        if (request.empty()) { why = "it answered without a request"; return Chooser::State::Failed; }

        while (true) {
            if (const auto r = responses_.find(request); r != responses_.end()) {
                const auto& [code, uris] = r->second;
                for (const std::string& uri : uris) if (std::string path; path_of_file_uri(uri, path)) out.push_back(std::move(path));
                if (code == 0 && !out.empty()) return Chooser::State::Answered;
                out.clear();
                if (code != 2 || monotonic_ns() - asked >= kSeenNs) return Chooser::State::Cancelled;
                why = "it ended the question before a window could be seen";
                return Chooser::State::Failed;
            }
            if (gone_) { why = "it ended while its chooser was open"; return Chooser::State::Failed; }
            if (dropped_->load()) {
                dbus::Message* close = bus_.dbus_message_new_method_call(kPortal, request.c_str(), kRequest, "Close");
                (void)bus_.dbus_connection_send(connection_, close, nullptr);
                bus_.dbus_message_unref(close);
                bus_.dbus_connection_flush(connection_);
                return Chooser::State::Cancelled;
            }
            read();
        }
    }

private:
    void text(dbus::Iter& to, int type, const std::string& value) const {
        const char* c = value.c_str();
        (void)bus_.dbus_message_iter_append_basic(&to, type, &c);
    }
    // One entry of the options, a{sv}: `write` appends the variant's value.
    template <typename Write>
    void option(dbus::Iter& options, const char* name, const char* signature, Write write) const {
        dbus::Iter entry{}, value{};
        (void)bus_.dbus_message_iter_open_container(&options, dbus::kDictEntry, nullptr, &entry);
        text(entry, dbus::kString, name);
        (void)bus_.dbus_message_iter_open_container(&entry, dbus::kVariant, signature, &value);
        write(value);
        (void)bus_.dbus_message_iter_close_container(&entry, &value);
        (void)bus_.dbus_message_iter_close_container(&options, &entry);
    }
    void flag(dbus::Iter& options, const char* name, bool on) const {
        option(options, name, "b", [&](dbus::Iter& v) { const dbus::Bool b = on ? 1 : 0; (void)bus_.dbus_message_iter_append_basic(&v, dbus::kBoolean, &b); });
    }

    [[nodiscard]] dbus::Message* question(const FileQuestion& q) const {
        dbus::Message* call = bus_.dbus_message_new_method_call(kPortal, kObject, kFileChooser, q.kind == FileDialogKind::Save ? "SaveFile" : "OpenFile");
        dbus::Iter args{}, options{};
        bus_.dbus_message_iter_init_append(call, &args);
        char parent[32] = "";
        if (q.parent != 0) std::snprintf(parent, sizeof parent, "x11:%lx", q.parent);
        text(args, dbus::kString, parent);
        text(args, dbus::kString, bus_text(q.title));
        (void)bus_.dbus_message_iter_open_container(&args, dbus::kArray, "{sv}", &options);
        std::uint8_t random[8] = {};
        (void)secure_random(random);
        std::uint64_t number = 0;
        std::memcpy(&number, random, sizeof number);
        char token[32];
        std::snprintf(token, sizeof token, "jage%016llx", static_cast<unsigned long long>(number));
        option(options, "handle_token", "s", [&](dbus::Iter& v) { text(v, dbus::kString, token); });
        if (q.multiple) flag(options, "multiple", true);
        if (q.kind == FileDialogKind::Folder) flag(options, "directory", true);
        if (q.kind == FileDialogKind::Save && !q.name.empty()) option(options, "current_name", "s", [&](dbus::Iter& v) { text(v, dbus::kString, bus_text(q.name)); });
        option(options, "current_folder", "ay", [&](dbus::Iter& v) {
            dbus::Iter bytes{};
            const char* folder = q.folder.c_str();
            (void)bus_.dbus_message_iter_open_container(&v, dbus::kArray, "y", &bytes);
            (void)bus_.dbus_message_iter_append_fixed_array(&bytes, dbus::kByte, &folder, static_cast<int>(q.folder.size() + 1));  // its closing zero too
            (void)bus_.dbus_message_iter_close_container(&v, &bytes);
        });
        if (!q.filters.empty()) option(options, "filters", "a(sa(us))", [&](dbus::Iter& v) { filters(v, q); });
        (void)bus_.dbus_message_iter_close_container(&args, &options);
        return call;
    }
    void filters(dbus::Iter& value, const FileQuestion& q) const {
        dbus::Iter all{};
        (void)bus_.dbus_message_iter_open_container(&value, dbus::kArray, "(sa(us))", &all);
        for (const FileQuestion::Filter& f : q.filters) {
            dbus::Iter one{}, patterns{};
            (void)bus_.dbus_message_iter_open_container(&all, dbus::kStruct, nullptr, &one);
            text(one, dbus::kString, bus_text(f.label));
            (void)bus_.dbus_message_iter_open_container(&one, dbus::kArray, "(us)", &patterns);
            for (const std::string& e : f.extensions) {
                dbus::Iter pattern{};
                const std::uint32_t glob = 0;
                (void)bus_.dbus_message_iter_open_container(&patterns, dbus::kStruct, nullptr, &pattern);
                (void)bus_.dbus_message_iter_append_basic(&pattern, dbus::kUint32, &glob);
                text(pattern, dbus::kString, bus_text(any_case_pattern(e)));
                (void)bus_.dbus_message_iter_close_container(&patterns, &pattern);
            }
            (void)bus_.dbus_message_iter_close_container(&one, &patterns);
            (void)bus_.dbus_message_iter_close_container(&all, &one);
        }
        (void)bus_.dbus_message_iter_close_container(&value, &all);
    }

    // Sends `call` and hands its reply out, or null with the reason; what else arrives is kept.
    [[nodiscard]] dbus::Message* answer(dbus::Message* call, std::int64_t wait_ns, std::string& why) {
        std::uint32_t serial = 0;
        const bool sent = bus_.dbus_connection_send(connection_, call, &serial) != 0;
        bus_.dbus_message_unref(call);
        const std::int64_t end = monotonic_ns() + wait_ns;
        while (sent && !gone_ && !dropped_->load()) {
            if (const auto r = replies_.find(serial); r != replies_.end()) {
                dbus::Message* reply = r->second;
                replies_.erase(r);
                if (bus_.dbus_message_get_type(reply) != dbus::kErrorReply) return reply;
                const char* name = bus_.dbus_message_get_error_name(reply);
                why = std::string("it refused: ") + (name != nullptr ? name : "no reason given");
                bus_.dbus_message_unref(reply);
                return nullptr;
            }
            if (monotonic_ns() >= end) break;
            read();
        }
        why = gone_ ? "it ended" : "it gave no answer in " + std::to_string(wait_ns / 1'000'000'000) + " s";
        return nullptr;
    }

    // Waits a moment for the bus and sorts what came: replies, responses and the portal's own end.
    void read() {
        if (bus_.dbus_connection_read_write(connection_, kReadMs) == 0) gone_ = true;
        while (dbus::Message* m = bus_.dbus_connection_pop_message(connection_)) {
            const int type = bus_.dbus_message_get_type(m);
            if (type == dbus::kMethodReturn || type == dbus::kErrorReply) {
                if (dbus::Message*& kept = replies_[bus_.dbus_message_get_reply_serial(m)]; kept == nullptr) { kept = m; continue; }
            } else if (bus_.dbus_message_is_signal(m, kRequest, "Response") != 0) {
                response(m);
            } else if (bus_.dbus_message_is_signal(m, "org.freedesktop.DBus", "NameOwnerChanged") != 0) {
                owner_changed(m);
            }
            bus_.dbus_message_unref(m);
        }
    }
    void owner_changed(dbus::Message* m) {
        const char* name[3] = {"", "", ""};
        dbus::Iter at{};
        if (bus_.dbus_message_iter_init(m, &at) == 0) return;
        for (const char*& n : name) {
            if (bus_.dbus_message_iter_get_arg_type(&at) != dbus::kString) return;
            bus_.dbus_message_iter_get_basic(&at, static_cast<void*>(&n));
            (void)bus_.dbus_message_iter_next(&at);
        }
        if (std::strcmp(name[0], kPortal) == 0 && *name[1] != '\0' && *name[2] == '\0') gone_ = true;
    }
    void response(dbus::Message* m) {
        const char* path = bus_.dbus_message_get_path(m);
        dbus::Iter at{};
        if (path == nullptr || bus_.dbus_message_iter_init(m, &at) == 0 || bus_.dbus_message_iter_get_arg_type(&at) != dbus::kUint32) return;
        auto& [code, uris] = responses_[path];
        bus_.dbus_message_iter_get_basic(&at, &code);
        if (bus_.dbus_message_iter_next(&at) == 0 || bus_.dbus_message_iter_get_arg_type(&at) != dbus::kArray) return;
        dbus::Iter entries{};
        bus_.dbus_message_iter_recurse(&at, &entries);
        for (; bus_.dbus_message_iter_get_arg_type(&entries) == dbus::kDictEntry; (void)bus_.dbus_message_iter_next(&entries)) {
            dbus::Iter entry{}, value{}, list{};
            const char* key = "";
            bus_.dbus_message_iter_recurse(&entries, &entry);
            if (bus_.dbus_message_iter_get_arg_type(&entry) != dbus::kString) continue;
            bus_.dbus_message_iter_get_basic(&entry, static_cast<void*>(&key));
            if (std::strcmp(key, "uris") != 0 || bus_.dbus_message_iter_next(&entry) == 0 || bus_.dbus_message_iter_get_arg_type(&entry) != dbus::kVariant) continue;
            bus_.dbus_message_iter_recurse(&entry, &value);
            if (bus_.dbus_message_iter_get_arg_type(&value) != dbus::kArray) continue;
            bus_.dbus_message_iter_recurse(&value, &list);
            for (; bus_.dbus_message_iter_get_arg_type(&list) == dbus::kString; (void)bus_.dbus_message_iter_next(&list)) {
                const char* uri = "";
                bus_.dbus_message_iter_get_basic(&list, static_cast<void*>(&uri));
                uris.emplace_back(uri);
            }
        }
    }

    const dbus::Api& bus_;
    const std::atomic<bool>* dropped_;
    dbus::Connection* connection_ = nullptr;
    std::map<std::uint32_t, dbus::Message*> replies_;
    std::map<std::string, std::pair<std::uint32_t, std::vector<std::string>>> responses_;  // by the request's path: one may come before its call's reply
    bool gone_ = false;
};

struct Work {
    std::shared_ptr<Talk> talk;
    FileQuestion question;
    std::string address;
};

void talk_to_portal(void* arg) {
    const std::unique_ptr<Work> work(static_cast<Work*>(arg));
    Chooser::State state = Chooser::State::Failed;
    std::vector<std::string> paths;
    std::string why;
    {
        Conversation c(dbus::api(), &work->talk->dropped);
        if (c.open(work->address, why)) state = c.ask(work->question, paths, why);
    }
    const std::lock_guard lock(work->talk->mutex);
    if (work->talk->dropped.load()) return;
    work->talk->state = state;
    work->talk->paths = std::move(paths);
    work->talk->why = "the desktop portal: " + why;
    wake_events();
}

class PortalChooser final : public Chooser {
public:
    explicit PortalChooser(std::shared_ptr<Talk> talk) : talk_(std::move(talk)) {}
    ~PortalChooser() override {
        const std::lock_guard lock(talk_->mutex);  // from here on the conversation wakes nobody
        talk_->dropped.store(true);
    }
    State poll(std::vector<std::string>& out) override {
        const std::lock_guard lock(talk_->mutex);
        out = std::move(talk_->paths);
        why = talk_->why;
        return talk_->state;
    }

private:
    std::shared_ptr<Talk> talk_;
};

}  // namespace

std::unique_ptr<Chooser> ask_portal(const FileQuestion& q, const std::string& address) {
    auto talk = std::make_shared<Talk>();
    auto work = std::make_unique<Work>(Work{talk, q, address});
    ThreadHandle thread;
    if (!start_thread_with_stack(ThreadKind::Service, std::size_t{256} << 10, &talk_to_portal, work.get(), thread)) return nullptr;
    (void)work.release();
    detach_thread(thread);  // it ends by itself at the latest when a method's wait is over
    return std::make_unique<PortalChooser>(std::move(talk));
}

std::uint32_t portal_version(const std::string& address, int wait_ms, std::string& why) {
    const dbus::Api& bus = dbus::api();
    if (!bus.error.empty()) { why = bus.error; return 0; }
    const std::atomic<bool> dropped{false};
    Conversation c(bus, &dropped);
    return c.open(address, why) ? c.version(std::int64_t{wait_ms} * 1'000'000, why) : 0;
}

}  // namespace jage::platform::linux_desktop
