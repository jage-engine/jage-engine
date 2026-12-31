#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "../src/posix/stream_forward.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {

using Forwarder = jage::platform::posix::StreamForwarder;
using namespace std::chrono_literals;

struct Sink {
    std::mutex mutex;
    std::condition_variable ready;
    std::vector<std::string> lines;
    bool blocked = false;
    std::size_t entered = 0;

    static void write(std::string_view line, void* context) {
        auto& sink = *static_cast<Sink*>(context);
        std::unique_lock lock(sink.mutex);
        ++sink.entered;
        sink.ready.notify_all();
        sink.ready.wait(lock, [&sink] { return !sink.blocked; });
        sink.lines.emplace_back(line);
    }
};

}  // namespace

JAGE_TEST(android, stdout_and_stderr_including_partial_lines_reach_the_sink_before_the_end_marker) {
    Sink sink;
    sink.blocked = true;
    std::array<Forwarder, 2> forwarders;
    std::array<std::FILE*, 2> streams{std::tmpfile(), std::tmpfile()};
    std::array<std::array<char, 4096>, 2> buffers{};
    for (std::size_t i = 0; i < streams.size(); ++i) {
        JAGE_CHECK(streams[i] != nullptr);
        if (streams[i] == nullptr) return;
        JAGE_CHECK(std::setvbuf(streams[i], buffers[i].data(), _IOFBF, buffers[i].size()) == 0);
        JAGE_CHECK(forwarders[i].redirect(streams[i], &Sink::write, &sink));
    }
    const int fd = ::fileno(streams[0]);
    const std::string queued = std::string(255, 'q') + "\n";
    JAGE_CHECK(::write(fd, queued.data(), queued.size()) == static_cast<ssize_t>(queued.size()));
    {
        std::unique_lock lock(sink.mutex);
        JAGE_CHECK(sink.ready.wait_for(lock, 1s, [&sink] { return sink.entered; }));
    }
    const int flags = ::fcntl(fd, F_GETFL);
    JAGE_CHECK(flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
    std::size_t queued_count = 1;
    while (::write(fd, queued.data(), queued.size()) > 0) ++queued_count;
    JAGE_CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
    JAGE_CHECK(::fcntl(fd, F_SETFL, flags) == 0);
    const std::string long_line(3000, 'x');
    const std::string output = long_line + "\nplayed 600 frames, exit 0\npartial result";
    JAGE_CHECK(std::fwrite(output.data(), 1, output.size(), streams[0]) == output.size());
    JAGE_CHECK(std::fputs("warning\npartial warning", streams[1]) >= 0);
    jage::test::Thread release([&] {
        jage::platform::sleep_ns(10'000'000);
        {
            const std::lock_guard lock(sink.mutex);
            sink.blocked = false;
        }
        sink.ready.notify_all();
    });
    const bool drained = Forwarder::drain(forwarders, 1s);
    release.join();
    {
        const std::lock_guard lock(sink.mutex);
        sink.blocked = false;
    }
    sink.ready.notify_all();
    if (!drained) (void)Forwarder::drain(forwarders, 1s);
    Sink::write("jage_android_main returned 0", &sink);
    JAGE_CHECK(drained);
    {
        const std::lock_guard lock(sink.mutex);
        std::vector<std::string> output_lines, warnings;
        std::size_t delivered = 0;
        for (const auto& line : sink.lines) {
            if (line == "warning" || line == "partial warning") warnings.push_back(line);
            else if (line == std::string_view(queued).substr(0, queued.size() - 1)) ++delivered;
            else output_lines.push_back(line);
        }
        JAGE_CHECK(delivered == queued_count);
        JAGE_CHECK((output_lines == std::vector<std::string>{long_line, "played 600 frames, exit 0", "partial result", "jage_android_main returned 0"}));
        JAGE_CHECK((warnings == std::vector<std::string>{"warning", "partial warning"}));
        JAGE_CHECK(sink.lines.back() == "jage_android_main returned 0");
    }
    for (std::FILE* stream : streams) JAGE_CHECK(std::fclose(stream) == 0);
}

JAGE_TEST(android, a_final_flush_into_a_full_pipe_delivers_every_byte_in_order_before_the_end_marker) {
    Sink sink;
    sink.blocked = true;
    std::array<Forwarder, 1> forwarders;
    std::FILE* stream = std::tmpfile();
    JAGE_CHECK(stream != nullptr);
    if (stream == nullptr) return;
    std::array<char, 4096> buffer{};
    JAGE_CHECK(std::setvbuf(stream, buffer.data(), _IOFBF, buffer.size()) == 0);
    JAGE_CHECK(forwarders[0].redirect(stream, &Sink::write, &sink));
    const int fd = ::fileno(stream);
    JAGE_CHECK(::write(fd, "blocked\n", 8) == 8);
    {
        std::unique_lock lock(sink.mutex);
        JAGE_CHECK(sink.ready.wait_for(lock, 1s, [&sink] { return sink.entered; }));
    }
    std::string pattern;
    for (int i = 0; pattern.size() < (std::size_t{1} << 20); ++i) pattern += "fill " + std::to_string(i) + "\n";
    const int flags = ::fcntl(fd, F_GETFL);
    JAGE_CHECK(flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
    std::size_t filled = 0;
    for (ssize_t n = 0; (n = ::write(fd, pattern.data() + filled, 1024)) > 0;) filled += static_cast<std::size_t>(n);
    while (::write(fd, pattern.data() + filled, 1) == 1) ++filled;
    JAGE_CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
    JAGE_CHECK(::fcntl(fd, F_SETFL, flags) == 0);
    std::string output;
    for (int i = 0; output.size() < 4000; ++i) output += "result " + std::to_string(i) + "\n";
    output += "partial result";
    JAGE_CHECK(output.size() < buffer.size());
    JAGE_CHECK(std::fwrite(output.data(), 1, output.size(), stream) == output.size());
    jage::test::Thread release([&] {
        jage::platform::sleep_ns(10'000'000);
        {
            const std::lock_guard lock(sink.mutex);
            sink.blocked = false;
        }
        sink.ready.notify_all();
    });
    const bool drained = Forwarder::drain(forwarders, 1s);
    release.join();
    if (!drained) (void)Forwarder::drain(forwarders, 1s);
    Sink::write("jage_android_main returned 0", &sink);
    JAGE_CHECK(drained);
    {
        const std::lock_guard lock(sink.mutex);
        JAGE_CHECK(!sink.lines.empty() && sink.lines.back() == "jage_android_main returned 0");
        std::string delivered;
        for (std::size_t i = 0; i + 1 < sink.lines.size(); ++i) delivered += (i == 0 ? "" : "\n") + sink.lines[i];
        const std::string expected = "blocked\n" + pattern.substr(0, filled) + output;
        JAGE_CHECK(delivered.size() == expected.size());
        JAGE_CHECK(delivered == expected);
    }
    JAGE_CHECK(std::fclose(stream) == 0);
}

JAGE_TEST(android, a_stuck_sink_and_full_pipe_cannot_block_the_flush_or_exceed_the_shared_drain_bound) {
    jage::test::timing_bound("forwarding shutdown with a 50 ms shared deadline and scheduling allowance", jage::test::Bound::Below, 250, "ms", [] {
        Sink sink;
        sink.blocked = true;
        std::array<Forwarder, 2> forwarders;
        std::array<std::FILE*, 2> streams{std::tmpfile(), std::tmpfile()};
        std::array<std::array<char, 4096>, 2> buffers{};
        for (std::size_t i = 0; i < streams.size(); ++i) {
            JAGE_CHECK(streams[i] != nullptr);
            if (streams[i] == nullptr) return 0.0;
            JAGE_CHECK(std::setvbuf(streams[i], buffers[i].data(), _IOFBF, buffers[i].size()) == 0);
            JAGE_CHECK(forwarders[i].redirect(streams[i], &Sink::write, &sink));
            JAGE_CHECK(::write(::fileno(streams[i]), "blocked\n", 8) == 8);
        }
        {
            std::unique_lock lock(sink.mutex);
            JAGE_CHECK(sink.ready.wait_for(lock, 1s, [&sink, &streams] { return sink.entered == streams.size(); }));
        }
        const int fd = ::fileno(streams[0]);
        const int flags = ::fcntl(fd, F_GETFL);
        JAGE_CHECK(flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
        std::array<char, 1024> fill{};
        fill.fill('x');
        while (::write(fd, fill.data(), fill.size()) > 0) {}
        JAGE_CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
        JAGE_CHECK(::fcntl(fd, F_SETFL, flags) == 0);
        JAGE_CHECK(std::fputs("buffered tail", streams[0]) >= 0);
        const auto start = std::chrono::steady_clock::now();
        JAGE_CHECK(!Forwarder::drain(forwarders, 50ms));
        const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        {
            const std::lock_guard lock(sink.mutex);
            sink.blocked = false;
        }
        sink.ready.notify_all();
        JAGE_CHECK(Forwarder::drain(forwarders, 1s));
        for (std::FILE* stream : streams) JAGE_CHECK(std::fclose(stream) == 0);
        return elapsed;
    });
}
