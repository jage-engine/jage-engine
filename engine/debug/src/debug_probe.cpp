// The test-scene probe of the debug channel (manual 44, "Tests").
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/probes.hpp"
#include "jage/debug/channel.hpp"
#include "jage/debug/targets.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::debug {
namespace {
class Echo final : public Handler {
public:
    [[nodiscard]] std::string handle(std::string_view line) override { return std::string(line); }
    [[nodiscard]] bool initialized() const override { return true; }
};

struct Attaching {
    explicit Attaching(const Discovery& d) : discovery(d) {}
    const Discovery& discovery;
    Attached attached;
    std::string error;
    bool ok = false;
    std::atomic<bool> done{false};
    platform::ThreadHandle thread;
    static void run(void* arg) {
        auto* self = static_cast<Attaching*>(arg);
        self->ok = attach_to(self->discovery, self->attached, self->error, 30000);
        self->done.store(true);
    }
};

bool fail(const std::string& why) {
    core::emit(core::Severity::Error, "debug", why);
    return false;
}

// debug/channel: a channel in a scratch folder; the engine's client attaches with the challenge, gets the hello and its line back; the listing names it; the files go with it
bool probe_channel() {
    platform::ScopedTempDir tmp("debug-probe");
    if (tmp.path().empty()) return fail("no scratch folder");
    const std::string dir = platform::join(tmp.path(), "debug");
    std::string file;
    {
        ChannelOptions options;
        options.project = "probe";
        options.directory = dir;
        options.make_handler = [] { return std::make_unique<Echo>(); };
        Channel channel(std::move(options));
        std::string error, text;
        if (!channel.start(error)) return fail("the channel does not start: " + error);
        file = channel.discovery_file();
        if (!platform::is_owner_only(dir) || !platform::is_owner_only(file)) return fail("the discovery folder or file is not owner-only");
        Discovery d;
        if (!read_discovery(file, d, error) || d.token.size() != 2 * kTokenBytes) return fail("the discovery file has no 256-bit token: " + error);
        // the engine's client attaches on a thread of its own while this thread pumps the channel
        Attaching attaching(d);
        if (!platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, &Attaching::run, &attaching, attaching.thread)) return fail("no thread for the client");
        const std::int64_t until = platform::monotonic_ns() + std::int64_t{30} * 1'000'000'000;
        while (!attaching.done.load() && platform::monotonic_ns() < until) { channel.pump(); platform::sleep_ns(1'000'000); }
        platform::join_thread(attaching.thread);
        if (!attaching.ok) return fail("the client does not attach: " + attaching.error);
        if (attaching.attached.hello.major != kProtocolMajor || attaching.attached.hello.project != "probe") return fail("the hello is not protocol 1.0 of the probe's channel");
        platform::TcpStream& client = attaching.attached.stream;
        if (!client.send_all("{\"ping\":1}\n")) return fail("the client cannot send");
        std::string got = attaching.attached.rest;
        std::uint8_t chunk[1024];
        while (got.find("{\"ping\":1}\n") == std::string::npos && platform::monotonic_ns() < until) {
            channel.pump();
            if (!client.wait_readable(10)) continue;
            const std::ptrdiff_t n = client.recv_some(chunk);
            if (n <= 0) break;
            got.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n));
        }
        if (got.find("{\"ping\":1}\n") == std::string::npos) return fail("the client got no answer: " + got);
        if (channel.clients() != 1 || channel.stats().challenges != 1) return fail("the channel does not count its client and its challenge");
        std::vector<Target> targets;
        if (!list_targets(dir, targets, error) || targets.size() != 1 || targets[0].pid != platform::current_process_id() || !targets[0].problem.empty() || targets[0].hello.project != "probe")
            return fail("the listing of the probe's folder does not name its own channel: " + error);
    }
    if (platform::exists(file)) return fail("the discovery file stays after the channel");
    return true;
}
}  // namespace
}  // namespace jage::debug

JAGE_TEST_SCENE_PROBE("channel", "debug", &jage::debug::probe_channel);
