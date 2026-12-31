#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <ole2.h>
#endif

#include "../src/capture_ring.hpp"
#include "jage/audio/voice.hpp"
#include "jage/audio/audio.hpp"
#include "jage/scene/components.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/net/simulator.hpp"
#include "jage/platform/file.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/test/loopback.hpp"
#include "jage/test/test.hpp"

namespace {
namespace a = jage::audio;
namespace r = jage::replication;
namespace net = jage::net;
using namespace jage::audio;
using jage::scene::Transform;

struct Input final : Microphone {
    InputState status = InputState::Ready;
    std::uint32_t rate() const override { return 24000; }
    InputState state() override { return status; }
    int cursor = 0;
    bool available = false;
    float level = 0.3f;
    std::size_t read(std::span<float> out) override {
        if (!available) return 0;
        available = false;
        for (auto& sample : out.first(480)) {
            const double t = static_cast<double>(cursor++) / rate();
            const double envelope = 0.55 + 0.35 * std::sin(25 * t) + 0.1 * std::cos(47 * t);
            const double phase = 880 * t + 6 * std::sin(15 * t);
            sample = level * static_cast<float>(envelope * (std::sin(phase) + 0.45 * std::sin(4 * phase) + 0.2 * std::sin(13 * phase)));
        }
        return 480;
    }
};

struct Output {
    std::vector<float> mix;
    Output() {
        set_voice_settings({});
        auto& e = a::engine();
        a::EngineDesc desc;
        desc.device = "offline";
        std::string error;
        JAGE_CHECK(e.start(desc, error));
        e.set_listener({});
        std::uint32_t rate = 0, channels = 0;
        JAGE_CHECK(e.start_tap([this](std::span<const float> data) { mix.insert(mix.end(), data.begin(), data.end()); }, rate, channels, error));
        JAGE_CHECK(rate == 48000 && channels == 2);
    }
    ~Output() { a::engine().stop(); set_voice_settings({}); }
    double energy(std::size_t channel) const {
        double sum = 0;
        for (auto i = channel; i < mix.size(); i += 2) sum += static_cast<double>(mix[i] * mix[i]);
        return sum;
    }
};

jage::ecs::Entity speaker(r::Session& listener, std::int32_t id) {
    auto& w = listener.world();
    const auto e = w.create<VoiceSpeaker, Transform>();
    w.get<VoiceSpeaker>(e)->player = id;
    *w.get<Transform>(e) = Transform::from_position(2, 0, 0);
    return e;
}

void join(r::Session& c) {
    auto& w = c.world();
    const auto connection = c.client()->connection();
    if (c.client()->connection_id() > 0 && !w.has<r::NetInGame>(connection)) w.add(connection, jage::ecs::type_id<r::NetInGame>());
}

struct Pair {
    Output out;
    std::int64_t now = 0;
    r::LocalHost host;
    r::Session& tx = host.client(0);
    r::Session& rx = host.client(1);
    Input* input = nullptr;
    std::int32_t id = 0;
    jage::ecs::Entity actor{};
    explicit Pair(bool enter = true) : host([this] {
        r::LocalHostOptions options;
        options.hz = 50;
        options.clock = [this] { return now; };
        return options;
    }()) {
        host.server().server()->set_voice_relay(true);
        for (int i = 0; i < 50; ++i) {
            host.update(now += 20'000'000);
            if (enter) join(tx);
            join(rx);
        }
        JAGE_CHECK(host.server().server()->stats().in_game == (enter ? 2u : 1u));
        id = tx.client()->connection_id();
        JAGE_CHECK(id > 0 && rx.client()->connection_id() > 0);
        actor = speaker(rx, id);
        auto source = std::make_unique<Input>();
        input = source.get();
        start_voice(tx, std::move(source));
        start_voice(rx, std::unique_ptr<Microphone>{});
    }
    void frame(bool push = true) {
        input->available = true;
        voice_frame(tx, 0.02, push);
        host.update(now += 20'000'000);
        voice_frame(rx, 0.02, false);
        a::engine().frame(0.02);
    }
    void run(int count) {
        out.mix.clear();
        for (int i = 0; i < count; ++i) frame();
    }
};

JAGE_TEST(voice, injected_capture_reaches_the_player_through_opus_and_loopback) {
    Pair pair;
    pair.run(30);
    const auto& mix = pair.out.mix;
    std::size_t first = 0;
    while (first < mix.size() && std::abs(mix[first]) < 0.005f) ++first;
    const double ms = 20 + static_cast<double>(first / 2) / 48;
    std::printf("  capture through first audible sample %.2f ms (bound 150 ms), L/R energy %.3f %.3f\n", ms, pair.out.energy(0), pair.out.energy(1));
    JAGE_CHECK(first < mix.size() && ms < 150 && pair.out.energy(1) > 5 * pair.out.energy(0));
    JAGE_CHECK(voice_stats(pair.rx, pair.id).speaking && voice_stats(pair.tx).speaking);
    JAGE_CHECK(voice_stats(pair.tx).bytes < 30 * 120);
    pair.rx.world().get<Transform>(pair.actor)->position.x = -2;
    pair.run(20);
    JAGE_CHECK(pair.out.energy(0) > 5 * pair.out.energy(1));
}

JAGE_TEST(voice, ten_percent_burst_loss_preserves_the_signal) {
    auto record = [](bool impaired) {
        Pair pair;
        auto rng = jage::core::Rng::stream(31, "voice.loss", 0);
        std::array<bool, 200> drop{};
        for (std::size_t offset = 0; offset < drop.size(); offset += 20) {
            const auto first = offset + 1 + rng.next_u32() % 17;
            drop[first] = drop[first + 1] = impaired;
        }
        // Prime both clocks identically so the comparison measures decoded samples at the same instant.
        for (int i = 0; i < 4; ++i) {
            pair.input->available = true;
            voice_frame(pair.tx, 0.02, true);
            pair.host.update(pair.now += 20'000'000);
        }
        for (bool lost : drop) {
            net::SimProfile down;
            down.loss = lost ? 1 : 0;
            JAGE_CHECK(pair.host.set_profile(1, {}, down));
            pair.frame();
        }
        JAGE_CHECK(pair.host.set_profile(1, {}, {}));
        for (int i = 0; i < 5; ++i) pair.frame();
        pair.host.update(pair.now += 20'000'000);
        voice_frame(pair.rx, 0, false);
        const auto stats = voice_stats(pair.rx, pair.id);
        JAGE_CHECK(stats.concealed == (impaired ? 20u : 0u));
        JAGE_CHECK(stats.packets == (impaired ? 189u : 209u));
        return std::move(pair.out.mix);
    };
    const auto clean = record(false);
    const auto mix = record(true);
    JAGE_CHECK(mix.size() == clean.size() && mix.size() >= 205 * 1920);
    double sum = 0, signal = 0, noise = 0;
    for (std::size_t block = 5; block < 205 && (block + 1) * 1920 <= std::min(clean.size(), mix.size()); ++block) {
        double x = 0, y = 0;
        for (auto i = block * 1920 + 1; i < (block + 1) * 1920; i += 2) {
            x += static_cast<double>(clean[i] * clean[i]);
            y += static_cast<double>(mix[i] * mix[i]);
            const double delta = static_cast<double>(clean[i]) - static_cast<double>(mix[i]);
            noise += delta * delta;
        }
        signal += x;
        sum += 2 * std::sqrt(x * y) / (x + y + 1e-12);
    }
    const double snr = 10 * std::log10(signal / std::max(noise, 1e-12));
    std::printf("  20/200 missing in ten pairs, mean frame energy similarity %.5f, SNR %.2f dB\n", sum / 200, snr);
    JAGE_CHECK(sum / 200 > 0.92 && snr > 6);
}

JAGE_TEST(voice, a_connected_sender_must_enter_the_game_before_the_server_relays) {
    Pair pair(false);
    const std::array<std::uint8_t, 8> message{1, 0, 0, 0, 3, 0xf8, 0xff, 0xfe};
    auto transmit = [&] {
        JAGE_CHECK(pair.tx.transport_client()->send(r::kChannelVoice, message) == net::SendResult::Queued);
        for (int i = 0; i < 5; ++i) pair.host.update(pair.now += 20'000'000);
        return pair.rx.client()->take_voice();
    };
    JAGE_CHECK(transmit().empty());
    join(pair.tx);
    for (int i = 0; i < 10; ++i) pair.host.update(pair.now += 20'000'000);
    const auto heard = transmit();
    JAGE_CHECK(heard.size() == 1 && heard.front().speaker == pair.id);
}

std::uint64_t send(Pair& pair, std::uint32_t sequence, std::span<const std::uint8_t> bytes) {
    const auto before = voice_stats(pair.rx, pair.id).packets;
    JAGE_CHECK(pair.tx.client()->send_voice(sequence, bytes));
    for (int i = 0; i < 3; ++i) pair.host.update(pair.now += 20'000'000);
    voice_frame(pair.rx, 0, false);
    return voice_stats(pair.rx, pair.id).packets - before;
}

JAGE_TEST(voice, the_server_rejects_an_oversized_voice_message_on_the_wire) {
    Pair pair;
    auto* sender = pair.tx.transport_client();
    auto* server = pair.host.server().transport_server();
    const auto index = sender->client_index();
    const auto before = server->connection_stats(index).protocol_violations;
    std::array<std::uint8_t, 4 + r::kVoiceBytes + 1> oversized{};
    JAGE_CHECK(sender->send(r::kChannelVoice, oversized) == net::SendResult::Queued);
    for (int i = 0; i < 5; ++i) pair.host.update(pair.now += 20'000'000);
    JAGE_CHECK(server->connection_stats(index).protocol_violations > before);
    JAGE_CHECK(pair.rx.client()->take_voice().empty());
}

JAGE_TEST(voice, malformed_frames_never_enter_playout) {
    Pair pair;
    const std::array<std::uint8_t, r::kVoiceBytes + 1> oversized{};
    JAGE_CHECK(!pair.tx.client()->send_voice(1, oversized));
    std::array<std::uint8_t, r::kVoiceBytes> noise;
    auto random = jage::core::Rng::stream(31, "voice.frame", 0);
    for (auto& byte : noise) byte = static_cast<std::uint8_t>(random.next_u32());
    noise[0] = 100;
    noise[1] = 0xf8;
    JAGE_CHECK(send(pair, 1, noise) == 0);
    JAGE_CHECK(send(pair, 2, std::array<std::uint8_t, 3>{3, 0xf8, 0xff}) == 0);
    JAGE_CHECK(send(pair, 3, std::array<std::uint8_t, 4>{3, 0x18, 0xff, 0xfe}) == 0);
    JAGE_CHECK(send(pair, 4, std::array<std::uint8_t, 5>{3, 0xf8, 0xff, 0xfe, 0x18}) == 0);
    JAGE_CHECK(send(pair, 5, std::array<std::uint8_t, 3>{2, 0xf3, 0x82}) == 0);
}

JAGE_TEST(voice, duplicate_and_stale_sequences_never_enter_playout) {
    Pair pair;
    const std::array<std::uint8_t, 4> valid{3, 0xf8, 0xff, 0xfe};
    JAGE_CHECK(send(pair, 10, valid) == 1);
    JAGE_CHECK(send(pair, 10, valid) == 0);
    JAGE_CHECK(send(pair, 9, valid) == 0);
    JAGE_CHECK(send(pair, 11, valid) == 1);
    voice_frame(pair.rx, 0.06, false);
    JAGE_CHECK(send(pair, 10, valid) == 0);
}

JAGE_TEST(voice, playout_handles_two_jittery_hops_and_seeded_bursts) {
    Pair pair;
    pair.run(10);
    net::SimProfile jitter;
    jitter.jitter_ms = 56;
    JAGE_CHECK(pair.host.set_profile(0, jitter, {}));
    JAGE_CHECK(pair.host.set_profile(1, {}, jitter));
    pair.run(150);
    const auto clear = voice_stats(pair.rx, pair.id);
    std::printf("  jitter only: %llu received, %llu concealed\n", static_cast<unsigned long long>(clear.packets),
                static_cast<unsigned long long>(clear.concealed));
    JAGE_CHECK(clear.packets >= 150 && clear.concealed == 0 && clear.speaking);
    net::SimProfile bursts;
    bursts.burst_loss = 0.035;
    bursts.burst_length = 2;
    JAGE_CHECK(pair.host.set_profile(1, {}, bursts));
    pair.run(300);
    const auto impaired = voice_stats(pair.rx, pair.id);
    const auto drops = pair.host.link(1)->incoming_stats().burst_lost;
    std::printf("  simulated bursts: %llu datagrams lost, %llu frames concealed\n",
                static_cast<unsigned long long>(drops), static_cast<unsigned long long>(impaired.concealed));
    JAGE_CHECK(drops > 1 && impaired.concealed > 1 && impaired.packets > clear.packets + 200 && pair.out.energy(1) > 0);
}

JAGE_TEST(voice, the_headless_probe_exercises_voice_without_a_device) {
    const auto probes = jage::core::probes();
    const auto probe = std::find_if(probes.begin(), probes.end(), [](const auto& item) {
        return item.subsystem == "audio" && item.name == "voice";
    });
    JAGE_CHECK(probe != probes.end() && jage::core::run_probe(*probe).ok);
}

JAGE_TEST(voice, a_server_route_is_directional_and_requires_current_connections) {
    Pair pair;
    auto& server = *pair.host.server().server();
    const auto listener = pair.rx.client()->connection_id();
    JAGE_CHECK(!server.set_voice_route(pair.id, 0, false));
    JAGE_CHECK(!server.set_voice_route(listener, listener, false));
    JAGE_CHECK(server.set_voice_route(pair.id, listener, false));
    JAGE_CHECK(pair.rx.client()->send_voice(1, std::array<std::uint8_t, 4>{3, 0xf8, 0xff, 0xfe}));
    for (int i = 0; i < 5; ++i) pair.host.update(pair.now += 20'000'000);
    const auto reverse = pair.tx.client()->take_voice();
    JAGE_CHECK(reverse.size() == 1 && reverse.front().speaker == listener);
    pair.run(5);
    JAGE_CHECK(voice_stats(pair.rx, pair.id).packets == 0);
    for (int i = 0; i < 3; ++i) pair.host.update(pair.now += 20'000'000);
    JAGE_CHECK(pair.rx.client()->take_voice().empty());
    JAGE_CHECK(server.set_voice_route(pair.id, listener, true));
    const std::array<std::uint8_t, 7> speech{3, 0xf8, 0xff, 0xfe, 0xf8, 0xff, 0xfe};
    for (std::uint32_t sequence : {6u, 7u}) {
        JAGE_CHECK(pair.tx.client()->send_voice(sequence, speech));
        for (int i = 0; i < 3; ++i) pair.host.update(pair.now += 20'000'000);
        const auto heard = pair.rx.client()->take_voice();
        JAGE_CHECK(heard.size() == 1 && heard.front().size == (sequence == 6 ? 4u : speech.size()));
    }
}

JAGE_TEST(voice, a_device_packet_that_does_not_fit_is_retried_whole) {
    CaptureRing ring;
    JAGE_CHECK(ring.push(nullptr, 8000));
    std::array<float, 480> packet;
    packet.fill(0.25f);
    JAGE_CHECK(!ring.push(packet.data(), packet.size()));
    std::array<float, 4096> samples;
    JAGE_CHECK(ring.read(samples) == samples.size());
    JAGE_CHECK(ring.push(packet.data(), packet.size()));
    JAGE_CHECK(ring.read(samples) == samples.size());
    JAGE_CHECK(samples[3903] == 0 && samples[3904] == 0.25f);
    JAGE_CHECK(ring.read(samples) == 288 && samples[287] == 0.25f);
    JAGE_CHECK(ring.read(samples) == 0);
}

#if defined(_WIN32)
JAGE_TEST(voice, opening_a_microphone_leaves_the_window_thread_free_for_ole) {
    bool initialized = false;
    jage::test::Thread window([&] {
        auto input = open_microphone("jage-no-such-endpoint");
        initialized = input && SUCCEEDED(OleInitialize(nullptr));
        if (initialized) OleUninitialize();
    });
    window.join();
    JAGE_CHECK(initialized);
}
#endif

JAGE_TEST(voice, joining_never_replays_pregame_capture_as_a_recovery_frame) {
    Pair pair;
    auto& w = pair.tx.world();
    pair.frame();
    const auto first = voice_stats(pair.tx).bytes;
    JAGE_CHECK(first > 0);
    pair.frame(false);
    w.remove(pair.tx.client()->connection(), jage::ecs::type_id<r::NetInGame>());
    pair.input->available = true;
    voice_frame(pair.tx, 0.02, true);
    JAGE_CHECK(voice_stats(pair.tx).bytes == first);
    join(pair.tx);
    pair.frame();
    JAGE_CHECK(voice_stats(pair.tx).bytes == 2 * first);
}

JAGE_TEST(voice, push_activity_denial_and_mutes_gate_capture_and_playback) {
    Pair pair;
    pair.frame(false);
    pair.input->status = InputState::Denied;
    pair.frame();
    JAGE_CHECK(voice_stats(pair.tx).input == InputState::Denied);
    pair.input->status = InputState::Ready;
    VoiceSettings settings;
    settings.activity = true;
    settings.threshold = 0.8f;
    set_voice_settings(settings);
    pair.frame(false);
    JAGE_CHECK(voice_stats(pair.tx).bytes == 0);
    settings.threshold = 0.01f;
    set_voice_settings(settings);
    pair.frame(false);
    JAGE_CHECK(voice_stats(pair.tx).packets == 1);
    settings.mute = true;
    set_voice_settings(settings);
    pair.run(10);
    JAGE_CHECK(voice_stats(pair.tx).packets == 1 && !voice_stats(pair.tx).speaking);
    set_voice_settings({});
    pair.run(30);
    auto& w = pair.rx.world();
    auto& control = *w.get<VoiceSpeaker>(pair.actor);
    control.volume = 0.5f;
    pair.run(30);
    const auto half = pair.out.energy(1);
    control.volume = 1;
    pair.run(30);
    const double full = pair.out.energy(1);
    JAGE_CHECK(half > 0 && full > 2 * half);
    a::OccluderBox wall;
    wall.world[0] = 0.1f;
    wall.world[5] = wall.world[10] = 6;
    wall.world[12] = wall.world[15] = 1;
    a::engine().set_occluders(std::array{wall});
    pair.run(20);
    pair.run(30);
    JAGE_CHECK(pair.out.energy(1) > 0 && pair.out.energy(1) < 0.65 * full);
    a::engine().set_occluders({});
    w.get<Transform>(pair.actor)->position.x = 50;
    pair.run(5);
    pair.run(10);
    JAGE_CHECK(pair.out.energy(1) < 0.001);
    control.radio = true;
    pair.run(30);
    JAGE_CHECK(a::engine().find_bus("jage.radio") != UINT32_MAX);
    JAGE_CHECK(pair.out.energy(0) > 0 && std::abs(pair.out.energy(0) - pair.out.energy(1)) < 0.01);
    control.seat = 2;
    settings.mute = false;
    settings.muted[1] = true;
    set_voice_settings(settings);
    pair.run(10);
    JAGE_CHECK(!voice_stats(pair.rx, pair.id).speaking);
    set_voice_settings({});
    pair.run(10);
    JAGE_CHECK(voice_stats(pair.rx, pair.id).speaking);
    control.mute = true;
    pair.run(5);
    pair.run(10);
    JAGE_CHECK(pair.out.energy(0) == 0 && !voice_stats(pair.rx, pair.id).speaking);
}

void four_speakers(bool relay) {
    Output out;
    std::int64_t now = 0;
    r::SessionOptions options;
    options.clock = [&] { return now; };
    options.hz = 50;
    net::LoopbackHub hub;
    r::Session server(options);
    std::string error;
    if (relay) {
        JAGE_CHECK(server.listen_loopback(hub, 1));
        JAGE_CHECK(server.listen_relay(1));
    } else JAGE_CHECK(server.listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), error));
    options.role = r::NetRole::Client;
    std::array<std::unique_ptr<r::Session>, 4> clients;
    std::array<Input*, 4> inputs{};
    const std::array addresses{server.listen_address()};
    for (std::size_t i = 0; i < clients.size(); ++i) {
        clients[i] = std::make_unique<r::Session>(options);
        if (!relay) JAGE_CHECK(clients[i]->connect_udp(r::local_token(i + 1, addresses), error));
        else if (!i) JAGE_CHECK(clients[i]->connect(r::local_token(1, addresses), std::make_unique<net::LoopbackLink>(hub, 2)));
        else {
            std::array<std::uint8_t, net::kConnectTokenBytes> grant{};
            JAGE_CHECK(server.grant_relay(i + 1, grant));
            JAGE_CHECK(clients[i]->connect_relay(i + 1, 1, grant));
        }
    }
    auto pump = [&](std::int64_t at) {
        server.update(at);
        for (auto& c : clients) { c->update(at); join(*c); }
        if (!relay) return;
        std::uint64_t id = 0;
        std::array<std::uint8_t, net::kMaxDatagram> data;
        for (std::size_t i = 1; i < clients.size(); ++i) {
            while (const auto n = clients[i]->relay()->take(id, data))
                JAGE_CHECK(id == 1 && server.relay()->feed(i + 1, std::span(data).first(n)));
        }
        while (const auto n = server.relay()->take(id, data))
            JAGE_CHECK(id >= 2 && id <= clients.size() && clients[static_cast<std::size_t>(id - 1)]->relay()->feed(1, std::span(data).first(n)));
    };
    if (relay) {
        for (int i = 0; i < 50; ++i) pump(now += 20'000'000);
        JAGE_CHECK(server.server()->stats().in_game == 4);
    } else JAGE_CHECK(jage::test::step_real_until(now, pump, [&] { return server.server()->stats().in_game == 4; }));
    for (std::size_t i = 0; i < clients.size(); ++i) {
        auto source = std::make_unique<Input>();
        inputs[i] = source.get();
        start_voice(*clients[i], std::move(source));
        for (auto& c : clients) if (c != clients[i]) (void)speaker(*clients[i], c->client()->connection_id());
    }
    int frames = 0;
    auto frame = [&](std::int64_t at) {
        if (frames == 10) {
            for (auto& c : clients) for (auto& peer : clients)
                if (peer != c) JAGE_CHECK(voice_stats(*c, peer->client()->connection_id()).packets == 0);
            server.server()->set_voice_relay(true);
        }
        for (std::size_t i = 0; i < clients.size(); ++i) {
            inputs[i]->available = true;
            voice_frame(*clients[i], 0.02, true);
        }
        pump(at);
        a::engine().frame(0.02);
        ++frames;
    };
    if (relay) {
        while (frames < 110) frame(now += 20'000'000);
    } else JAGE_CHECK(jage::test::step_paced_until(now, 20'000'000, frame, [&] { return frames == 110; }));
    for (auto& c : clients) {
        const auto sent = voice_stats(*c);
        std::printf("  %s player %d: %llu packets, %.3f kbit/s uplink payload\n", relay ? "relay" : "UDP", c->client()->connection_id(),
                    static_cast<unsigned long long>(sent.packets), static_cast<double>(sent.bytes) * 8 / 2200);
        JAGE_CHECK(sent.packets == 110 && sent.bytes < 110 * 120);
        for (auto& peer : clients) {
            if (peer == c) continue;
            const auto heard = voice_stats(*c, peer->client()->connection_id());
            JAGE_CHECK(heard.packets > 80 && heard.speaking);
            if (relay) JAGE_CHECK(heard.concealed == 0);
        }
    }
}
JAGE_TEST(voice_udp, four_speakers_share_a_server_without_self_echo) { four_speakers(false); }
JAGE_TEST(voice, a_local_host_and_three_relay_members_hear_each_other) { four_speakers(true); }

struct ReplayWarnings {
    int count = 0;
    std::string last;
    jage::core::DiagnosticSink prev = nullptr;
    void* prev_user = nullptr;
    ReplayWarnings() {
        prev = jage::core::diagnostic_sink(&prev_user);
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
            auto* self = static_cast<ReplayWarnings*>(u);
            if (d.severity == jage::core::Severity::Warning && d.subsystem == "audio") { ++self->count; self->last = d.message; }
            if (self->prev) self->prev(d, self->prev_user);
        }, this);
    }
    ~ReplayWarnings() { jage::core::set_diagnostic_sink(prev, prev_user); }
};

JAGE_TEST(voice, replay_buffer_is_off_by_default_and_writes_nothing_to_disk) {
    Pair p;
    for (int i = 0; i < 20; ++i) p.frame(true);
    JAGE_CHECK(voice_replay_buffer(p.rx, p.id) == 0.0);
    JAGE_CHECK(voice_replay_pieces(p.rx).empty());
    const auto loudspeaker = p.rx.world().create<Transform>();
    *p.rx.world().get<Transform>(loudspeaker) = Transform::from_position(-4, 0, 0);
    ReplayWarnings warnings;
    JAGE_CHECK(!replay_voice(p.rx, p.id, 1, 10, loudspeaker).valid());
    JAGE_CHECK(warnings.count == 1);

    // Even when opted in, recording and replaying keep audio strictly in memory with zero disk writes.
    jage::core::mark_frame();
    const auto frame = jage::core::current_frame();
    set_voice_replay_buffer(p.rx, p.id, 60.0);
    for (int i = 0; i < 20; ++i) p.frame(true);
    const auto pieces = voice_replay_pieces(p.rx, p.id);
    JAGE_CHECK(!pieces.empty());
    const a::VoiceHandle v = replay_voice(p.rx, pieces.front().speaker, pieces.front().start_frame, pieces.front().frame_count, loudspeaker);
    JAGE_CHECK(v.valid());
    for (int i = 0; i < 10; ++i) p.frame(false);
    const auto trace = jage::core::capture();
    int writes = 0;
    for (const auto& z : trace.zones) if (z.frame >= frame && z.name == "file.write") ++writes;
    JAGE_CHECK(writes == 0);
}

JAGE_TEST(voice, two_speakers_recorded_and_replayed_from_third_place_in_two_clients) {
    Output out;
    auto& e = a::engine();
    a::BusDesc loud_bus;
    loud_bus.id = "loudspeaker";
    JAGE_CHECK(e.define_bus(loud_bus) != 0);

    std::int64_t now = 0;
    r::LocalHostOptions options;
    options.clients = 4;
    options.hz = 50;
    options.clock = [&] { return now; };
    r::LocalHost host(options);
    host.server().server()->set_voice_relay(true);
    auto& tx1 = host.client(0);
    auto& tx2 = host.client(1);
    auto& rx1 = host.client(2);
    auto& rx2 = host.client(3);
    for (int i = 0; i < 50; ++i) {
        host.update(now += 20'000'000);
        join(tx1); join(tx2); join(rx1); join(rx2);
    }
    JAGE_CHECK(host.server().server()->stats().in_game == 4u);
    const std::int32_t id1 = tx1.client()->connection_id();
    const std::int32_t id2 = tx2.client()->connection_id();
    JAGE_CHECK(id1 > 0 && id2 > 0 && id1 != id2);

    // Place both live speakers on the right (+4 m, +6 m) in both listener clients.
    const auto s1_rx1 = speaker(rx1, id1), s2_rx1 = speaker(rx1, id2);
    const auto s1_rx2 = speaker(rx2, id1), s2_rx2 = speaker(rx2, id2);
    *rx1.world().get<Transform>(s1_rx1) = Transform::from_position(4, 0, 0);
    *rx1.world().get<Transform>(s2_rx1) = Transform::from_position(6, 0, 0);
    *rx2.world().get<Transform>(s1_rx2) = Transform::from_position(4, 0, 0);
    *rx2.world().get<Transform>(s2_rx2) = Transform::from_position(6, 0, 0);

    auto in1_u = std::make_unique<Input>(), in2_u = std::make_unique<Input>();
    Input* in1 = in1_u.get();
    Input* in2 = in2_u.get();
    in2->level = 0.45f;
    start_voice(tx1, std::move(in1_u));
    start_voice(tx2, std::move(in2_u));
    start_voice(rx1, std::unique_ptr<Microphone>{});
    start_voice(rx2, std::unique_ptr<Microphone>{});

    // Opt in both listener clients with a 60 s in-memory ring buffer.
    set_voice_replay_buffer(rx1, 0, 60.0);
    set_voice_replay_buffer(rx2, 0, 60.0);
    JAGE_CHECK(voice_replay_buffer(rx1, id1) == 60.0 && voice_replay_buffer(rx2, id2) == 60.0);

    const auto tick_all = [&](bool push1, bool push2) {
        in1->available = true;
        in2->available = true;
        voice_frame(tx1, 0.02, push1);
        voice_frame(tx2, 0.02, push2);
        host.update(now += 20'000'000);
        voice_frame(rx1, 0.02, false);
        voice_frame(rx2, 0.02, false);
        e.frame(0.02);
    };

    // Speaker 1 speaks for 360 ms, pause, Speaker 2 speaks for 360 ms, then silence to let live voices stop.
    for (int i = 0; i < 18; ++i) tick_all(true, false);
    for (int i = 0; i < 20; ++i) tick_all(false, false);
    for (int i = 0; i < 18; ++i) tick_all(false, true);
    for (int i = 0; i < 20; ++i) tick_all(false, false);

    const auto pieces_rx1_s1 = voice_replay_pieces(rx1, id1);
    const auto pieces_rx2_s1 = voice_replay_pieces(rx2, id1);
    const auto pieces_rx1_s2 = voice_replay_pieces(rx1, id2);
    const auto pieces_rx2_s2 = voice_replay_pieces(rx2, id2);
    JAGE_CHECK(!pieces_rx1_s1.empty() && !pieces_rx2_s1.empty());
    JAGE_CHECK(!pieces_rx1_s2.empty() && !pieces_rx2_s2.empty());
    const VoicePiece chosen = pieces_rx1_s1.front();
    JAGE_CHECK(chosen.speaker == id1 && chosen.frame_count >= 4 && chosen.seconds > 0.05 && chosen.loudness > 0.01f);
    JAGE_CHECK(pieces_rx2_s1.front().start_frame == chosen.start_frame && pieces_rx2_s1.front().frame_count == chosen.frame_count);

    // Replay the server-chosen (speaker, start_frame, frame_count) from a third place on the left (-4, 0, 0) in both clients.
    const auto speaker_box_1 = rx1.world().create<Transform>();
    const auto speaker_box_2 = rx2.world().create<Transform>();
    *rx1.world().get<Transform>(speaker_box_1) = Transform::from_position(-4, 0, 0);
    *rx2.world().get<Transform>(speaker_box_2) = Transform::from_position(-4, 0, 0);
    host.update(now += 20'000'000);

    VoiceReplayOptions replay_opt;
    replay_opt.bus = "loudspeaker";
    replay_opt.volume = 1.0f;
    replay_opt.max_distance = 30.0f;

    out.mix.clear();
    const a::VoiceHandle v1 = replay_voice(rx1, chosen.speaker, chosen.start_frame, chosen.frame_count, speaker_box_1, replay_opt);
    JAGE_CHECK(v1.valid());
    for (int i = 0; i < 25; ++i) { voice_frame(rx1, 0.02, false); e.frame(0.02); }
    const double left1 = out.energy(0), right1 = out.energy(1);
    JAGE_CHECK(left1 > 0.01 && left1 > right1 * 1.5);

    out.mix.clear();
    const a::VoiceHandle v2 = replay_voice(rx2, chosen.speaker, chosen.start_frame, chosen.frame_count, speaker_box_2, replay_opt);
    JAGE_CHECK(v2.valid());
    for (int i = 0; i < 25; ++i) { voice_frame(rx2, 0.02, false); e.frame(0.02); }
    const double left2 = out.energy(0), right2 = out.energy(1);
    JAGE_CHECK(left2 > 0.01 && left2 > right2 * 1.5);

    // A piece whose frames have already left the ring returns invalid handle and one Warning, never a half piece.
    set_voice_replay_buffer(rx1, id1, 0.24);
    for (int i = 0; i < 20; ++i) tick_all(true, false);
    ReplayWarnings evicted_warn;
    JAGE_CHECK(!replay_voice(rx1, chosen.speaker, chosen.start_frame, chosen.frame_count, speaker_box_1, replay_opt).valid());
    JAGE_CHECK(evicted_warn.count == 1 && evicted_warn.last.find("left the replay ring") != std::string::npos);

    stop_voice(tx1);
    stop_voice(tx2);
    stop_voice(rx1);
    stop_voice(rx2);
    JAGE_CHECK(voice_replay_pieces(rx1).empty() && voice_replay_pieces(rx2).empty());
}

JAGE_TEST(voice, replay_buffer_clears_when_player_leaves) {
    Pair p;
    set_voice_replay_buffer(p.rx, p.id, 60.0);
    for (int i = 0; i < 25; ++i) p.frame(true);
    JAGE_CHECK(!voice_replay_pieces(p.rx, p.id).empty());
    const auto chosen = voice_replay_pieces(p.rx, p.id).front();
    const auto box = p.rx.world().create<Transform>();
    *p.rx.world().get<Transform>(box) = Transform::from_position(-3, 0, 0);
    const a::VoiceHandle running = replay_voice(p.rx, chosen.speaker, chosen.start_frame, chosen.frame_count, box);
    JAGE_CHECK(running.valid() && a::engine().active(running));
    p.rx.world().destroy(p.actor);
    p.frame(false);
    JAGE_CHECK(voice_replay_pieces(p.rx, p.id).empty());
    JAGE_CHECK(!a::engine().active(running));
}

JAGE_TEST(voice, replay_buffer_clears_and_stops_running_replay_when_speaker_opts_out) {
    Pair p;
    set_voice_replay_buffer(p.rx, p.id, 60.0);
    for (int i = 0; i < 25; ++i) p.frame(true);
    const auto pieces = voice_replay_pieces(p.rx, p.id);
    JAGE_CHECK(!pieces.empty());
    const auto box = p.rx.world().create<Transform>();
    *p.rx.world().get<Transform>(box) = Transform::from_position(-3, 0, 0);
    const a::VoiceHandle running = replay_voice(p.rx, pieces.front().speaker, pieces.front().start_frame, pieces.front().frame_count, box);
    JAGE_CHECK(running.valid() && a::engine().active(running));
    set_voice_replay_buffer(p.rx, p.id, 0.0);
    JAGE_CHECK(voice_replay_buffer(p.rx, p.id) == 0.0);
    JAGE_CHECK(voice_replay_pieces(p.rx, p.id).empty());
    JAGE_CHECK(!a::engine().active(running));
}

JAGE_TEST(voice, replay_buffer_is_empty_after_world_closes) {
    Output out;
    std::int64_t now = 0;
    r::LocalHostOptions options;
    options.hz = 50;
    options.clock = [&] { return now; };
    r::LocalHost host(options);
    host.server().server()->set_voice_relay(true);
    auto& tx = host.client(0);
    auto& rx = host.client(1);
    for (int i = 0; i < 50; ++i) { host.update(now += 20'000'000); join(tx); join(rx); }
    const std::int32_t id = tx.client()->connection_id();
    (void)speaker(rx, id);
    auto src = std::make_unique<Input>();
    Input* in = src.get();
    start_voice(tx, std::move(src));
    start_voice(rx, std::unique_ptr<Microphone>{});
    set_voice_replay_buffer(rx, 0, 60.0);
    for (int i = 0; i < 20; ++i) {
        in->available = true;
        voice_frame(tx, 0.02, true);
        host.update(now += 20'000'000);
        voice_frame(rx, 0.02, false);
        a::engine().frame(0.02);
    }
    JAGE_CHECK(!voice_replay_pieces(rx, id).empty());
    stop_voice(rx);
    JAGE_CHECK(voice_replay_pieces(rx, id).empty());
    stop_voice(tx);
}

JAGE_TEST(voice, voice_replay_abi_round_trip) {
    Output out;
    net::LoopbackHub hub;
    std::int64_t now = 0;
    const auto make_reg = [&](r::NetRole role, const char* name) {
        r::SessionOptions so;
        so.role = role;
        so.name = name;
        so.hz = 50;
        so.clock = [&] { return now; };
        return r::register_session(std::make_unique<r::Session>(std::move(so)));
    };
    const std::uint64_t srv_id = make_reg(r::NetRole::Server, "voice-abi-srv");
    const std::uint64_t tx_id = make_reg(r::NetRole::Client, "voice-abi-tx");
    const std::uint64_t rx_id = make_reg(r::NetRole::Client, "voice-abi-rx");
    r::Session* srv = r::find_session(srv_id);
    r::Session* tx = r::find_session(tx_id);
    r::Session* rx = r::find_session(rx_id);
    JAGE_CHECK(srv != nullptr && tx != nullptr && rx != nullptr);
    JAGE_CHECK(srv->listen_loopback(hub, 51));
    srv->server()->set_voice_relay(true);
    const net::Address srv_addr = net::Address::local(51);
    JAGE_CHECK(tx->connect(r::local_token(1, std::span<const net::Address>(&srv_addr, 1)), std::make_unique<net::LoopbackLink>(hub, 52)));
    JAGE_CHECK(rx->connect(r::local_token(2, std::span<const net::Address>(&srv_addr, 1)), std::make_unique<net::LoopbackLink>(hub, 53)));
    for (int i = 0; i < 50; ++i) {
        now += 20'000'000;
        srv->update(now);
        tx->update(now);
        rx->update(now);
        join(*tx);
        join(*rx);
    }
    const std::int32_t speaker_id = tx->client()->connection_id();
    JAGE_CHECK(speaker_id > 0 && rx->client()->connection_id() > 0);
    (void)speaker(*rx, speaker_id);
    auto source = std::make_unique<Input>();
    Input* in = source.get();
    start_voice(*tx, std::move(source));
    start_voice(*rx, std::unique_ptr<Microphone>{});

    const JageApi& api = jage::scripting::api();
    JageWorld* w = jage::scripting::handle(rx->world());
    JAGE_CHECK(api.voice_chat(w, 7, speaker_id, 60.0, nullptr, 0) == 1);
    for (int i = 0; i < 25; ++i) {
        in->available = true;
        voice_frame(*tx, 0.02, true);
        now += 20'000'000;
        srv->update(now);
        tx->update(now);
        rx->update(now);
        voice_frame(*rx, 0.02, false);
        a::engine().frame(0.02);
    }
    char* text = nullptr;
    const std::uint32_t len = api.voice_replay_pieces(w, speaker_id, &text);
    JAGE_CHECK(text != nullptr && len > 2);
    jage::core::json::Value doc;
    jage::core::json::ParseError pe;
    const bool parsed = text != nullptr && jage::core::json::parse(std::string_view(text, len), doc, pe) &&
                        doc.type() == jage::core::json::Type::Array && !doc.as_array().empty();
    JAGE_CHECK(parsed);
    if (text != nullptr) api.memory_free(text);
    if (parsed) {
        const auto& row = doc.as_array().front();
        const auto sf = static_cast<std::uint32_t>(row.find("start_frame")->as_int());
        const auto fc = static_cast<std::uint32_t>(row.find("frame_count")->as_int());
        const auto box = rx->world().create<Transform>();
        *rx->world().get<Transform>(box) = Transform::from_position(-2, 0, 0);
        const std::uint64_t handle = api.voice_replay(w, speaker_id, sf, fc, box.id(), nullptr, 0, 1.0f, 1.0f, 25.0f);
        JAGE_CHECK(handle != 0);
    }
    JAGE_CHECK(api.voice_chat(w, 7, speaker_id, 0.0, nullptr, 0) == 1);
    char* empty_text = nullptr;
    const std::uint32_t empty_len = api.voice_replay_pieces(w, speaker_id, &empty_text);
    JAGE_CHECK(empty_text != nullptr && std::string_view(empty_text, empty_len) == "[]");
    if (empty_text != nullptr) api.memory_free(empty_text);
    stop_voice(*rx);
    stop_voice(*tx);
    (void)r::destroy_session(rx_id);
    (void)r::destroy_session(tx_id);
    (void)r::destroy_session(srv_id);
}
}  // namespace
