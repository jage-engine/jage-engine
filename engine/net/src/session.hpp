#pragma once
#include <cstdint>
#include <span>
#include <vector>

#include "jage/net/transport.hpp"
#include "storage.hpp"

namespace jage::net {

constexpr std::size_t kPacketOverhead = 1 + 4 + 8 + kTagBytes;  // prefix, connection id, sequence at most, tag
constexpr std::size_t kMaxPlaintext = kMaxDatagram - kPacketOverhead;
constexpr std::size_t kSentRing = 2048;

enum class FrameType : std::uint8_t { Padding = 0, Ack = 1, Ping = 2, Message = 3, Fragment = 4, Welcome = 5, PathChallenge = 6, PathResponse = 7, Disconnect = 8, Away = 9, Standing = 10 };

// Frames a packet carried for the endpoint rather than the channels.
struct Control {
    bool welcome = false;
    std::uint16_t client_index = 0, max_clients = 0;
    std::uint32_t connection_id = 0;
    bool path_challenge = false, path_response = false;
    std::uint64_t challenge = 0, response = 0;
    bool disconnect = false;
    DisconnectReason reason = DisconnectReason::None;
    std::uint16_t game_code = 0;
    bool away = false, standing = false;
};

// One connection's channels, acknowledgements, fragmentation, loss recovery and congestion control.
// Loss detection and the congestion controller follow RFC 9002 (QUIC loss detection, NewReno, section 7).
class Session {
public:
    Session(const Config& config, std::int64_t now);
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    SendResult send(std::uint8_t channel, std::span<const std::uint8_t> data, std::int64_t now);
    // The plaintext of packet `seq`; 0 when nothing is due. `keepalive` forces an ack-eliciting packet.
    std::size_t write(std::uint64_t seq, std::int64_t now, std::span<std::uint8_t> out, bool keepalive);
    // A decrypted packet; false when its frames are malformed (the packet is dropped as a whole).
    bool read(std::uint64_t seq, std::span<const std::uint8_t> plain, std::int64_t now, Control& control);
    void update(std::int64_t now);  // loss and probe timers
    [[nodiscard]] bool poll(std::uint8_t& channel, std::span<const std::uint8_t>& data);
    void reserve_snapshot(std::uint8_t channel, std::uint32_t bytes, std::uint32_t hz);
    void queue_welcome(std::uint16_t client_index, std::uint16_t max_clients, std::uint32_t connection_id);
    void stop_welcome() noexcept { welcome_ = false; }
    void queue_path_challenge(std::uint64_t value) { path_challenge_ = true; challenge_ = value; }
    void queue_path_response(std::uint64_t value) { path_response_ = true; response_ = value; }
    void set_away(bool away) noexcept { away_ = away; }              // every packet says that this end may stop
    void set_standing(bool standing) noexcept { standing_ = standing; }  // nobody polls: every packet says so, unreliable channels keep their newest messages
    [[nodiscard]] bool reliable_idle() const noexcept;  // nothing reliable is unacknowledged
    [[nodiscard]] ConnectionStats stats(std::int64_t now) const;
    [[nodiscard]] std::size_t send_budget(std::int64_t now) const noexcept;
    [[nodiscard]] std::int64_t last_send() const noexcept { return last_send_; }
    [[nodiscard]] std::size_t pending_receive_bytes() const noexcept { return delivered_bytes_; }
    [[nodiscard]] std::uint64_t violations() const noexcept { return stats_.protocol_violations; }
    [[nodiscard]] bool must_close() const noexcept { return must_close_; }  // a reliable message over the receive rate
    void count_migration() noexcept { ++stats_.migrations; }
    void note_sent(std::uint64_t seq) noexcept {  // a packet the endpoint wrote itself
        if (!sent_any_) sent_any_ = true, first_unresolved_ = ref_seq_ = seq;
        if (seq + 1 > next_seq_) next_seq_ = seq + 1;
    }
    [[nodiscard]] std::size_t payload_storage_bytes() const noexcept { return payloads_.reserved_bytes() + outgoing_.reserved_bytes(); }
    [[nodiscard]] std::size_t payload_compactions() const noexcept { return payloads_.compactions() + outgoing_.compactions(); }
    [[nodiscard]] std::size_t reference_storage_bytes() const noexcept { return static_cast<std::size_t>(ref_mask_ + 1) * sizeof(Ref); }
    [[nodiscard]] std::uint64_t reference_ring_laps() const noexcept { return ref_head_ / (ref_mask_ + 1); }
    void reset_path() noexcept;  // a migrated path starts the congestion controller over (RFC 9000 section 9.4)

private:
    struct Unit {
        bool acked;
        bool queued;  // waits in the resend queue
    };
    struct OutMessage {
        std::uint64_t id = 0;
        Payload data;
        SlotArray<Unit> units;
        std::uint32_t acked_units = 0;
        bool used = false;
    };
    struct InMessage {
        std::uint64_t id = 0;
        Payload data;
        SlotArray<std::uint8_t> seen;  // per fragment
        std::uint32_t fragments = 0, received = 0;
        enum class State : std::uint8_t { Empty, Partial, Complete, Delivered } state = State::Empty;
    };
    struct OutUnreliable {
        std::uint64_t id = 0;
        Payload data;
        std::int64_t queued = 0;
        std::uint32_t fragments = 0, next = 0;
    };
    struct Resend { std::uint64_t id; std::uint32_t unit; };
    struct Channel {
        ChannelConfig config;
        std::uint64_t next_id = 0;
        // reliable sending
        std::vector<OutMessage> out;
        std::uint64_t oldest = 0, cursor_id = 0;
        std::uint32_t cursor_unit = 0;
        std::uint64_t out_bytes = 0;
        Ring<Resend> resend;
        Reserved<Unit> units;
        Reserved<std::uint8_t> seen;
        // reliable receiving
        std::vector<InMessage> in;
        std::uint64_t expected = 0;
        std::uint64_t in_bytes = 0;
        // unreliable
        Ring<OutUnreliable> queue;
        bool delivered_any = false;
        std::uint64_t latest = 0;
        InMessage partial;
        std::uint32_t undelivered = 0;  // messages waiting for poll
        // receive rate limit
        double tokens = 0;
        std::int64_t refill = 0;
    };
    struct Ref {
        std::uint8_t channel;
        std::uint32_t unit;
        std::uint64_t id;
    };
    struct Sent {
        std::uint64_t seq = 0;
        std::int64_t time = 0;
        std::uint32_t bytes = 0;
        bool valid = false, eliciting = false, in_flight = false, acked = false, lost = false;
        std::uint64_t ref_begin = 0;  // the packet's references are refs_[ref_begin, ref_begin + ref_count) modulo the ring
        std::uint32_t ref_count = 0;
    };
    struct Delivered {
        std::uint8_t channel = 0;
        Payload data;
    };

    [[nodiscard]] static std::uint32_t unit_count(std::size_t bytes) noexcept;
    [[nodiscard]] bool can_send_data(std::int64_t now) const noexcept;
    bool write_reliable(Channel& c, std::uint8_t index, std::uint64_t id, std::uint32_t unit, std::span<std::uint8_t> out, std::size_t& at, Sent& sent);
    bool write_unreliable(Channel& c, std::uint8_t index, std::span<std::uint8_t> out, std::size_t& at, std::int64_t now);
    bool read_message(std::uint8_t channel, std::uint64_t id, std::uint64_t total, std::uint64_t index, std::span<const std::uint8_t> bytes, bool fragment, std::int64_t now);
    void keep_newest(std::uint8_t channel) noexcept;
    void deliver(std::uint8_t channel, std::span<const std::uint8_t> bytes, std::int64_t now);
    void deliver_owned(std::uint8_t channel, Payload& bytes, std::int64_t now);
    [[nodiscard]] bool rate_allows(Channel& c, std::int64_t now);
    void over_rate(const Channel& c) noexcept;
    void on_ack(std::uint64_t largest, std::int64_t delay, std::uint64_t vector, std::int64_t now);
    void acked_packet(Sent& s, std::int64_t now);
    void lost_packet(Sent& s);
    void detect_losses(std::int64_t now);
    void congestion_event(std::int64_t sent_time, std::int64_t earliest, std::uint64_t lost, std::int64_t now);
    void release_acked(Channel& c);
    [[nodiscard]] std::int64_t pto_interval() const noexcept;
    [[nodiscard]] std::uint64_t min_window() const noexcept;
    [[nodiscard]] std::uint32_t datagram_bytes(std::size_t plain) const noexcept { return static_cast<std::uint32_t>(plain + kPacketOverhead); }
    void refill_send_tokens(std::int64_t now);
    [[nodiscard]] bool free_refs(const Sent& current) noexcept;
    void recycle(Payload& bytes) noexcept { payloads_.release(bytes); }

    Config config_;
    std::vector<Channel> channels_;
    std::vector<Sent> sent_;
    Reserved<Ref> refs_;  // one ring in send order, so a packet's references sit beside the last packet's
    std::uint64_t ref_mask_ = 0, ref_head_ = 0, ref_tail_ = 0, ref_seq_ = 0;
    Ring<Delivered> delivered_;
    PayloadPool payloads_, outgoing_;
    Delivered current_;
    std::size_t delivered_bytes_ = 0;

    // acknowledgement state of what we received
    bool received_any_ = false, ack_needed_ = false;
    std::uint64_t largest_received_ = 0, received_bits_ = 0;
    std::int64_t largest_received_time_ = 0, first_unacked_eliciting_ = 0;
    std::uint32_t eliciting_since_ack_ = 0;

    // loss recovery (RFC 9002 section 6)
    std::uint64_t largest_acked_ = 0, first_unresolved_ = 0, next_seq_ = 0;
    bool any_acked_ = false, sent_any_ = false;
    std::int64_t smoothed_rtt_ = 0, rtt_var_ = 0, min_rtt_ = 0, latest_rtt_ = 0;
    bool have_rtt_ = false;
    std::int64_t loss_time_ = 0, last_eliciting_sent_ = 0, last_send_ = 0;
    std::uint32_t pto_count_ = 0, probes_ = 0;

    // congestion control (RFC 9002 section 7) and the per-connection budget
    std::uint64_t cwnd_, ssthresh_ = ~std::uint64_t{0}, bytes_in_flight_ = 0;
    std::int64_t recovery_start_ = -1;
    std::uint64_t undo_cwnd_ = 0, undo_ssthresh_ = 0, event_lost_ = 0, event_spurious_ = 0;  // a loss event whose packets all arrive late is undone
    std::int64_t event_first_sent_ = 0;
    double budget_tokens_ = 0;
    std::int64_t tokens_time_ = 0;
    struct Charge { std::int64_t time; std::uint64_t total, other, saved; };
    Ring<Charge> charges_;
    std::uint64_t spent_ = 0, other_spent_ = 0, snapshot_reserve_ = 0, saved_ = 0, snapshot_size_ = 0;
    std::size_t snapshot_channel_ = kMaxChannels;
    [[nodiscard]] std::uint64_t byte_rate() const noexcept { return 125ULL * config_.bandwidth_kbps; }

    // endpoint control frames
    bool welcome_ = false, path_challenge_ = false, path_response_ = false;
    std::uint16_t welcome_index_ = 0, welcome_max_ = 0;
    std::uint32_t welcome_id_ = 0;
    std::int64_t welcome_time_ = -1;
    std::uint64_t challenge_ = 0, response_ = 0;

    ConnectionStats stats_;
    bool must_close_ = false;
    bool away_ = false, standing_ = false;
    std::int64_t rate_window_ = 0;
    std::uint64_t rate_sent_ = 0, rate_received_ = 0;
    double send_kbps_ = 0, receive_kbps_ = 0;
};

}  // namespace jage::net
