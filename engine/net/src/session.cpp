#include "session.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>

#include "wire.hpp"

namespace jage::net {
namespace {

constexpr std::uint64_t kMinWindow = 2 * kMaxDatagram;
constexpr std::uint64_t kInitialWindow = std::min<std::uint64_t>(10 * kMaxDatagram, std::max<std::uint64_t>(14720, 2 * kMaxDatagram));
constexpr std::int64_t kGranularity = 1'000'000;  // 1 ms
constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::uint64_t kPacketThreshold = 3;
constexpr std::size_t kRefsPerPacket = kMaxPlaintext / 4;
constexpr std::int64_t kWelcomeRepeat = 20'000'000;  // the welcome rides a packet this often until the client confirms
constexpr std::uint32_t kNewestKept = 64;  // of an unreliable channel nobody polls: as many snapshots as a server remembers sending
constexpr std::uint64_t kMaxWindow = (kSentRing / 2) * kMaxDatagram;

bool reliable(ChannelKind k) noexcept { return k != ChannelKind::UnreliableSequenced; }

std::size_t message_frame_bytes(std::uint64_t id, std::size_t len) noexcept { return 2 + wire::varint_size(id) + wire::varint_size(len) + len; }
std::size_t fragment_frame_bytes(std::uint64_t id, std::size_t total, std::uint32_t index, std::size_t len) noexcept {
    return 2 + wire::varint_size(id) + wire::varint_size(total) + wire::varint_size(index) + wire::varint_size(len) + len;
}

std::span<const std::uint8_t> fragment_of(std::span<const std::uint8_t> data, std::uint32_t index) noexcept {
    const std::size_t at = std::size_t{index} * kFragmentBytes;
    return data.subspan(at, std::min(kFragmentBytes, data.size() - at));
}

}  // namespace

Session::Session(const Config& config, std::int64_t now) : config_(config), sent_(kSentRing), cwnd_(kInitialWindow) {
    if (config_.channels.size() > kMaxChannels) config_.channels.resize(kMaxChannels);
    std::size_t delivery_slots = config_.max_pending_receive_bytes / kFragmentBytes + 1;
    std::size_t receive_max = 0, units_in_flight = 0;
    channels_.resize(config_.channels.size());
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        Channel& c = channels_[i];
        c.config = config_.channels[i];
        c.config.window_messages = std::max<std::uint32_t>(c.config.window_messages, 1);
        c.config.buffer_bytes = std::max(c.config.buffer_bytes, c.config.max_message_bytes);  // both ends: the largest message always fits
        const std::size_t window = c.config.window_messages;
        const std::size_t incoming = c.config.max_receive_bytes != 0 ? c.config.max_receive_bytes : c.config.max_message_bytes;
        const std::size_t out_units = unit_count(c.config.max_message_bytes), in_units = unit_count(incoming);
        delivery_slots += window;
        receive_max = std::max(receive_max, incoming);
        outgoing_.budget(window, c.config.buffer_bytes, c.config.max_message_bytes);
        if (reliable(c.config.kind)) {
            c.out.resize(window);
            c.in.resize(window);
            c.units.reserve(window * out_units);
            c.seen.reserve(window * in_units);
            c.resend.reserve(window * out_units);
            for (std::size_t j = 0; j < window; ++j) {
                c.out[j].units.reset({c.units.get() + j * out_units, out_units});
                c.in[j].seen.reset({c.seen.get() + j * in_units, in_units});
            }
            payloads_.budget(window, c.config.buffer_bytes, incoming);
            units_in_flight += window + c.config.buffer_bytes / kFragmentBytes;
        } else {
            c.queue.reserve(window);
            c.seen.reserve(in_units);
            c.partial.seen.reset({c.seen.get(), in_units});
            payloads_.budget(1, incoming, incoming);
        }
        c.tokens = c.config.receive_burst != 0 ? c.config.receive_burst : c.config.receive_messages_per_second;
        c.refill = now;
    }
    ref_mask_ = std::bit_ceil(2 * units_in_flight + kRefsPerPacket) - 1;
    refs_.reserve(static_cast<std::size_t>(ref_mask_ + 1));
    delivered_.reserve(delivery_slots);
    payloads_.budget(delivery_slots, config_.max_pending_receive_bytes, receive_max);
    payloads_.budget(1, receive_max, receive_max);
    payloads_.reserve();
    outgoing_.reserve();
    if (config_.bandwidth_kbps) charges_.reserve(256);
    tokens_time_ = now;
    budget_tokens_ = static_cast<double>(4 * kMaxDatagram);
    rate_window_ = now;
    last_send_ = now;
}

std::uint32_t Session::unit_count(std::size_t bytes) noexcept {
    return bytes <= kFragmentBytes ? 1u : static_cast<std::uint32_t>((bytes + kFragmentBytes - 1) / kFragmentBytes);
}

SendResult Session::send(std::uint8_t channel, std::span<const std::uint8_t> data, std::int64_t now) {
    if (channel >= channels_.size()) return SendResult::BadChannel;
    Channel& c = channels_[channel];
    if (data.size() > c.config.max_message_bytes) return SendResult::TooLarge;
    if (reliable(c.config.kind)) {
        if (c.next_id - c.oldest >= c.config.window_messages) return SendResult::QueueFull;
        if (c.out_bytes + data.size() > c.config.buffer_bytes) return SendResult::QueueFull;
        Payload bytes;
        if (!outgoing_.copy(data, bytes)) return SendResult::QueueFull;
        OutMessage& m = c.out[c.next_id % c.out.size()];
        m.id = c.next_id++;
        outgoing_.move(bytes, m.data);
        m.units.assign(unit_count(data.size()), Unit{});
        m.acked_units = 0;
        m.used = true;
        c.out_bytes += data.size();
    } else {
        while (!c.queue.empty() && (c.queue.full() || c.out_bytes + data.size() > c.config.buffer_bytes)) {
            c.out_bytes -= c.queue.front().data.size();
            outgoing_.release(c.queue.front().data);
            c.queue.pop_front();
            ++stats_.messages_dropped;
        }
        Payload bytes;
        if (!outgoing_.copy(data, bytes)) return SendResult::QueueFull;
        const std::uint32_t units = unit_count(data.size());
        (void)c.queue.push_back({c.next_id++, {}, now, units > 1 ? units : 0, 0});
        outgoing_.move(bytes, c.queue.back().data);
        c.out_bytes += data.size();
    }
    ++stats_.messages_sent;
    return SendResult::Queued;
}

void Session::queue_welcome(std::uint16_t client_index, std::uint16_t max_clients, std::uint32_t connection_id) {
    welcome_ = true;
    welcome_index_ = client_index;
    welcome_max_ = max_clients;
    welcome_id_ = connection_id;
}

void Session::reserve_snapshot(std::uint8_t channel, std::uint32_t bytes, std::uint32_t hz) {
    if (channel >= channels_.size() || reliable(channels_[channel].config.kind)) return;
    snapshot_channel_ = channel;
    const std::uint64_t per_tick = static_cast<std::uint64_t>(bytes) + 64;
    snapshot_size_ = per_tick;
    snapshot_reserve_ = hz && per_tick <= byte_rate() / hz ? per_tick * hz : 0;
}

void Session::refill_send_tokens(std::int64_t now) {
    const double dt = static_cast<double>(std::max<std::int64_t>(now - tokens_time_, 0)) / 1e9;
    tokens_time_ = now;
    if (config_.bandwidth_kbps != 0) {
        const double rate = config_.bandwidth_kbps * 1000.0 / 8.0;
        while (!charges_.empty() && now - charges_.front().time >= kSecond) {
            spent_ -= charges_.front().total;
            other_spent_ -= charges_.front().other;
            saved_ -= charges_.front().saved;
            charges_.pop_front();
        }
        budget_tokens_ = std::min(budget_tokens_ + rate * dt, std::max(rate * 0.1, 4.0 * kMaxDatagram));
    }
}

bool Session::can_send_data(std::int64_t) const noexcept {
    if (next_seq_ - first_unresolved_ >= kSentRing - 64) return false;  // the sent ring keeps every unresolved packet
    if (bytes_in_flight_ > 0 && bytes_in_flight_ + kMaxDatagram > cwnd_) return false;
    if (config_.bandwidth_kbps != 0 && budget_tokens_ < static_cast<double>(kMaxDatagram)) return false;
    return true;
}

std::size_t Session::send_budget(std::int64_t now) const noexcept {
    if (!can_send_data(now)) return 0;
    const std::uint64_t window = cwnd_ > bytes_in_flight_ ? cwnd_ - bytes_in_flight_ : 0;
    if (config_.bandwidth_kbps == 0) return static_cast<std::size_t>(window);
    return static_cast<std::size_t>(std::min<double>(static_cast<double>(window), std::max(budget_tokens_, 0.0)));
}

bool Session::write_reliable(Channel& c, std::uint8_t index, std::uint64_t id, std::uint32_t unit, std::span<std::uint8_t> out, std::size_t& at, Sent& sent) {
    OutMessage& m = c.out[id % c.out.size()];
    const bool fragmented = m.units.size() > 1;
    const std::span<const std::uint8_t> payload = fragmented ? fragment_of(m.data, unit) : std::span<const std::uint8_t>(m.data);
    const std::size_t need = fragmented ? fragment_frame_bytes(id, m.data.size(), unit, payload.size()) : message_frame_bytes(id, payload.size());
    if (out.size() - at < need || (ref_head_ - ref_tail_ > ref_mask_ && !free_refs(sent))) return false;
    wire::Writer w(out.subspan(at));
    w.u8(static_cast<std::uint8_t>(fragmented ? FrameType::Fragment : FrameType::Message));
    w.u8(index);
    w.varint(id);
    if (fragmented) {
        w.varint(m.data.size());
        w.varint(unit);
        ++stats_.fragments_sent;
    }
    w.varint(payload.size());
    w.bytes(payload);
    at += w.size();
    refs_[static_cast<std::size_t>(ref_head_++ & ref_mask_)] = {index, unit, id};
    ++sent.ref_count;
    return true;
}

bool Session::free_refs(const Sent& current) noexcept {
    if (next_seq_ - ref_seq_ > kSentRing) ref_seq_ = next_seq_ - kSentRing;
    for (; ref_seq_ < next_seq_; ++ref_seq_) {
        Sent& s = sent_[ref_seq_ % kSentRing];
        if (!s.valid || s.seq != ref_seq_ || s.ref_count == 0) continue;
        if (!s.lost) break;
        s.ref_count = 0;  // a lost packet's references only credit a late acknowledgement
    }
    ref_tail_ = ref_seq_ < next_seq_ ? sent_[ref_seq_ % kSentRing].ref_begin : current.ref_begin;
    return ref_head_ - ref_tail_ <= ref_mask_;
}

bool Session::write_unreliable(Channel& c, std::uint8_t index, std::span<std::uint8_t> out, std::size_t& at, std::int64_t now) {
    bool wrote = false;
    while (!c.queue.empty()) {
        OutUnreliable& m = c.queue.front();
        if (now - m.queued > c.config.unreliable_timeout_ns) {
            ++stats_.messages_dropped;
            c.out_bytes -= m.data.size();
            outgoing_.release(m.data);
            c.queue.pop_front();
            continue;
        }
        const bool fragmented = m.fragments != 0;
        const std::span<const std::uint8_t> payload = fragmented ? fragment_of(m.data, m.next) : std::span<const std::uint8_t>(m.data);
        const std::size_t need = fragmented ? fragment_frame_bytes(m.id, m.data.size(), m.next, payload.size()) : message_frame_bytes(m.id, payload.size());
        if (out.size() - at < need) return wrote;
        wire::Writer w(out.subspan(at));
        w.u8(static_cast<std::uint8_t>(fragmented ? FrameType::Fragment : FrameType::Message));
        w.u8(index);
        w.varint(m.id);
        if (fragmented) {
            w.varint(m.data.size());
            w.varint(m.next);
            ++stats_.fragments_sent;
        }
        w.varint(payload.size());
        w.bytes(payload);
        at += w.size();
        wrote = true;
        if (!fragmented || ++m.next == m.fragments) {
            c.out_bytes -= m.data.size();
            outgoing_.release(m.data);
            c.queue.pop_front();
        }
    }
    return wrote;
}

std::size_t Session::write(std::uint64_t seq, std::int64_t now, std::span<std::uint8_t> out, bool keepalive) {
    refill_send_tokens(now);
    const bool limited = snapshot_channel_ < channels_.size() && byte_rate() >= kMaxDatagram;
    const auto room = limited ? byte_rate() - std::min(byte_rate(), spent_) : kMaxDatagram;
    const bool ack_only = room < 96;
    if (ack_only && !ack_needed_) return 0;
    if (!ack_only) out = out.first(static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), room - kPacketOverhead)));
    if (!sent_any_) {
        sent_any_ = true;
        first_unresolved_ = next_seq_ = ref_seq_ = seq;
    }
    Sent& s = sent_[seq % kSentRing];
    if (s.valid && !s.acked && !s.lost) {
        lost_packet(s);
        if (s.in_flight) congestion_event(s.time, s.time, 1, now);
    }
    s.valid = false;
    s.ref_begin = ref_head_;
    s.ref_count = 0;
    out = out.first(std::min(out.size(), kMaxPlaintext));
    std::size_t at = 0;
    bool eliciting = false, wrote_ack = false;
    if (received_any_) {
        wire::Writer w(out);
        w.u8(static_cast<std::uint8_t>(FrameType::Ack));
        w.varint(largest_received_);
        w.varint(static_cast<std::uint64_t>(std::max<std::int64_t>(now - largest_received_time_, 0) / 1000));
        w.u64(received_bits_);
        at = w.size();
        wrote_ack = true;
    }
    if (away_) out[at++] = static_cast<std::uint8_t>(FrameType::Away);
    if (standing_) out[at++] = static_cast<std::uint8_t>(FrameType::Standing);
    if (!ack_only) {
        wire::Writer w(out.subspan(at));
        if (welcome_ && (welcome_time_ < 0 || now - welcome_time_ >= kWelcomeRepeat)) {
            welcome_time_ = now;
            w.u8(static_cast<std::uint8_t>(FrameType::Welcome));
            w.u16(welcome_index_);
            w.u16(welcome_max_);
            w.u32(welcome_id_);
        }
        if (path_challenge_) {
            w.u8(static_cast<std::uint8_t>(FrameType::PathChallenge));
            w.u64(challenge_);
            path_challenge_ = false;
        }
        if (path_response_) {
            w.u8(static_cast<std::uint8_t>(FrameType::PathResponse));
            w.u64(response_);
            path_response_ = false;
        }
        eliciting = w.size() > 0;
        at += w.size();
    }
    const bool probe = !ack_only && probes_ > 0;
    std::uint32_t snapshot_cost = 0;
    if (!ack_only && (probe || can_send_data(now))) {
        bool full = false;
        if (limited && snapshot_reserve_ != 0) {
            if (write_unreliable(channels_[snapshot_channel_], static_cast<std::uint8_t>(snapshot_channel_), out, at, now)) {
                snapshot_cost = datagram_bytes(at);
                eliciting = true;
            }
            const auto quota = byte_rate() - snapshot_reserve_ + saved_;
            const auto other = quota - std::min(quota, other_spent_);
            const auto tokens = static_cast<std::uint64_t>(std::max(0.0, budget_tokens_ - kMaxDatagram));
            const auto cap = std::min(other + snapshot_cost, tokens);
            const auto plain = cap > kPacketOverhead ? cap - kPacketOverhead : 0;
            out = out.first(std::max(at, static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), plain))));
        }
        // channel index is priority: each channel's repairs, then its new data, before the next channel
        for (std::size_t i = 0; i < channels_.size() && !full; ++i) {
            Channel& c = channels_[i];
            if (!reliable(c.config.kind)) {
                if (write_unreliable(c, static_cast<std::uint8_t>(i), out, at, now)) eliciting = true;
                if (!c.queue.empty()) full = true;
                continue;
            }
            while (!c.resend.empty()) {
                const auto [id, unit] = c.resend.front();
                OutMessage& m = c.out[id % c.out.size()];
                if (id < c.oldest || !m.used || m.id != id || m.units[unit].acked || !m.units[unit].queued) {
                    c.resend.pop_front();
                    continue;
                }
                if (!write_reliable(c, static_cast<std::uint8_t>(i), id, unit, out, at, s)) {
                    full = true;
                    break;
                }
                m.units[unit].queued = false;
                ++stats_.messages_resent;
                eliciting = true;
                c.resend.pop_front();
            }
            while (!full && c.cursor_id < c.next_id) {
                if (!write_reliable(c, static_cast<std::uint8_t>(i), c.cursor_id, c.cursor_unit, out, at, s)) {
                    full = true;
                    break;
                }
                eliciting = true;
                if (++c.cursor_unit == c.out[c.cursor_id % c.out.size()].units.size()) {
                    c.cursor_unit = 0;
                    ++c.cursor_id;
                }
            }
        }
    }
    if (!ack_only && !eliciting && (keepalive || probe) && at < out.size()) {
        out[at++] = static_cast<std::uint8_t>(FrameType::Ping);
        eliciting = true;
    }
    if (at == 0 || (!eliciting && !ack_needed_)) {
        ref_head_ = s.ref_begin;
        s.ref_count = 0;
        return 0;
    }
    if (wrote_ack) {
        ack_needed_ = false;
        eliciting_since_ack_ = 0;
    }
    s.seq = seq;
    s.time = now;
    s.bytes = datagram_bytes(at);
    if (limited) {
        // Combine equal times and charge excess samples at the newest time if the ring fills.
        if (charges_.empty() || (charges_.back().time != now && !charges_.full())) (void)charges_.push_back({now, 0, 0, 0});
        Charge& charge = charges_.back();
        charge.time = now;
        charge.total += s.bytes;
        if (snapshot_cost && snapshot_size_ > snapshot_cost) {
            charge.saved += snapshot_size_ - snapshot_cost;
            saved_ += snapshot_size_ - snapshot_cost;
        }
        charge.other += s.bytes - snapshot_cost;
        spent_ += s.bytes;
        other_spent_ += s.bytes - snapshot_cost;
    }
    s.valid = true;
    s.eliciting = eliciting;
    s.in_flight = eliciting;
    s.acked = false;
    s.lost = false;
    if (eliciting) {
        bytes_in_flight_ += s.bytes;
        last_eliciting_sent_ = now;
        if (config_.bandwidth_kbps != 0) budget_tokens_ -= s.bytes;
    }
    if (probe) --probes_;
    ++stats_.packets_sent;
    stats_.bytes_sent += s.bytes;
    rate_sent_ += s.bytes;
    last_send_ = now;
    next_seq_ = seq + 1;
    return at;
}

bool Session::read(std::uint64_t seq, std::span<const std::uint8_t> plain, std::int64_t now, Control& control) {
    // a validation pass first: a malformed packet changes nothing
    bool eliciting = false;
    for (int pass = 0; pass < 2; ++pass) {
        const bool apply = pass == 1;
        int acks = 0;
        wire::Reader r(plain);
        while (r.left() > 0) {
            std::uint8_t type = 0;
            (void)r.u8(type);
            if (type != static_cast<std::uint8_t>(FrameType::Ack) && type != static_cast<std::uint8_t>(FrameType::Padding) && type != static_cast<std::uint8_t>(FrameType::Away) &&
                type != static_cast<std::uint8_t>(FrameType::Standing))
                eliciting = true;
            switch (static_cast<FrameType>(type)) {
                case FrameType::Padding: break;
                case FrameType::Ping: break;
                case FrameType::Away: control.away = apply; break;
                case FrameType::Standing: control.standing = apply; break;
                case FrameType::Ack: {
                    std::uint64_t largest = 0, delay = 0, bits = 0;
                    if (!r.varint(largest) || !r.varint(delay) || !r.u64(bits) || largest >= next_seq_ || ++acks > 1) return ++stats_.protocol_violations, false;
                    if (apply) on_ack(largest, static_cast<std::int64_t>(std::min<std::uint64_t>(delay, 1'000'000'000ull)) * 1000, bits, now);
                    break;
                }
                case FrameType::Message:
                case FrameType::Fragment: {
                    const bool fragment = static_cast<FrameType>(type) == FrameType::Fragment;
                    std::uint8_t channel = 0;
                    std::uint64_t id = 0, total = 0, index = 0, len = 0;
                    std::span<const std::uint8_t> bytes;
                    if (!r.u8(channel) || !r.varint(id)) return ++stats_.protocol_violations, false;
                    if (fragment && (!r.varint(total) || !r.varint(index))) return ++stats_.protocol_violations, false;
                    if (!r.varint(len) || !r.bytes(bytes, static_cast<std::size_t>(std::min<std::uint64_t>(len, r.left() + 1)))) return ++stats_.protocol_violations, false;
                    if (channel >= channels_.size()) return ++stats_.protocol_violations, false;
                    if (!fragment) total = len;
                    const ChannelConfig& cc = channels_[channel].config;
                    if (total > (cc.max_receive_bytes != 0 ? cc.max_receive_bytes : cc.max_message_bytes)) return ++stats_.protocol_violations, false;
                    if (fragment) {
                        const std::uint32_t count = unit_count(static_cast<std::size_t>(total));
                        const std::uint64_t expect = index + 1 < count ? kFragmentBytes : total - std::uint64_t{kFragmentBytes} * (count - 1);
                        if (total <= kFragmentBytes || index >= count || len != expect) return ++stats_.protocol_violations, false;
                    } else if (len > kFragmentBytes) {
                        return ++stats_.protocol_violations, false;
                    }
                    if (apply && !read_message(channel, id, total, index, bytes, fragment, now)) ++stats_.protocol_violations;
                    break;
                }
                case FrameType::Welcome: {
                    std::uint16_t index = 0, max = 0;
                    std::uint32_t id = 0;
                    if (!r.u16(index) || !r.u16(max) || !r.u32(id)) return ++stats_.protocol_violations, false;
                    if (apply) {
                        control.welcome = true;
                        control.client_index = index;
                        control.max_clients = max;
                        control.connection_id = id;
                    }
                    break;
                }
                case FrameType::PathChallenge:
                case FrameType::PathResponse: {
                    std::uint64_t v = 0;
                    if (!r.u64(v)) return ++stats_.protocol_violations, false;
                    if (apply && static_cast<FrameType>(type) == FrameType::PathChallenge) control.path_challenge = true, control.challenge = v;
                    if (apply && static_cast<FrameType>(type) == FrameType::PathResponse) control.path_response = true, control.response = v;
                    break;
                }
                case FrameType::Disconnect: {
                    std::uint8_t reason = 0;
                    std::uint16_t game_code = 0;
                    if (!r.u8(reason) || !r.u16(game_code) || reason > static_cast<std::uint8_t>(kLastWireReason)) return ++stats_.protocol_violations, false;
                    if (apply) control.disconnect = true, control.reason = static_cast<DisconnectReason>(reason), control.game_code = game_code;
                    break;
                }
                default: return ++stats_.protocol_violations, false;
            }
        }
    }
    ++stats_.packets_received;
    stats_.bytes_received += plain.size() + kPacketOverhead;
    rate_received_ += plain.size() + kPacketOverhead;
    if (!received_any_ || seq > largest_received_) {
        if (received_any_) {
            const std::uint64_t d = seq - largest_received_;
            received_bits_ = d > 64 ? 0 : d == 64 ? (std::uint64_t{1} << 63) : (received_bits_ << d) | (std::uint64_t{1} << (d - 1));
        }
        largest_received_ = seq;
        largest_received_time_ = now;
        received_any_ = true;
    } else if (seq < largest_received_ && largest_received_ - seq <= 64) {
        received_bits_ |= std::uint64_t{1} << (largest_received_ - seq - 1);
    }
    if (eliciting) {
        if (!ack_needed_) first_unacked_eliciting_ = now;
        ack_needed_ = true;
        ++eliciting_since_ack_;
    }
    return true;
}

// an unreliable message over the rate is dropped; a reliable one was acknowledged already, so the peer broke the contract: close
void Session::over_rate(const Channel& c) noexcept {
    ++stats_.messages_rate_limited;
    if (reliable(c.config.kind)) must_close_ = true;
}

bool Session::rate_allows(Channel& c, std::int64_t now) {
    const std::uint32_t rate = c.config.receive_messages_per_second;
    if (rate == 0) return true;
    const double burst = c.config.receive_burst != 0 ? c.config.receive_burst : rate;
    c.tokens = std::min(burst, c.tokens + rate * static_cast<double>(std::max<std::int64_t>(now - c.refill, 0)) / 1e9);
    c.refill = now;
    if (c.tokens < 1.0) return false;
    c.tokens -= 1.0;
    return true;
}

// Nobody polls: the oldest message of a full unreliable channel is lost before the next one comes in.
void Session::keep_newest(std::uint8_t channel) noexcept {
    if (!standing_ || reliable(channels_[channel].config.kind) || channels_[channel].undelivered < kNewestKept) return;
    std::size_t i = 0;
    while (delivered_.at(i).channel != channel) ++i;
    delivered_bytes_ -= delivered_.at(i).data.size();
    recycle(delivered_.at(i).data);
    for (; i > 0; --i) {
        delivered_.at(i).channel = delivered_.at(i - 1).channel;
        payloads_.move(delivered_.at(i - 1).data, delivered_.at(i).data);
    }
    delivered_.pop_front();
    --channels_[channel].undelivered;
    ++stats_.messages_dropped;
}

void Session::deliver(std::uint8_t channel, std::span<const std::uint8_t> bytes, std::int64_t now) {
    if (!rate_allows(channels_[channel], now)) {
        over_rate(channels_[channel]);
        return;
    }
    keep_newest(channel);
    if (delivered_.full() || delivered_bytes_ + bytes.size() > config_.max_pending_receive_bytes) { must_close_ = true; return; }
    Payload data;
    if (!payloads_.copy(bytes, data)) { must_close_ = true; return; }
    delivered_bytes_ += data.size();
    (void)delivered_.push_back({channel, {}});
    payloads_.move(data, delivered_.back().data);
    ++channels_[channel].undelivered;
    ++stats_.messages_delivered;
}

void Session::deliver_owned(std::uint8_t channel, Payload& bytes, std::int64_t now) {
    if (!rate_allows(channels_[channel], now)) {
        over_rate(channels_[channel]);
        recycle(bytes);
        return;
    }
    keep_newest(channel);
    if (delivered_.full() || delivered_bytes_ + bytes.size() > config_.max_pending_receive_bytes) {
        must_close_ = true;
        recycle(bytes);
        return;
    }
    delivered_bytes_ += bytes.size();
    (void)delivered_.push_back({channel, {}});
    payloads_.move(bytes, delivered_.back().data);
    ++channels_[channel].undelivered;
    ++stats_.messages_delivered;
}

bool Session::read_message(std::uint8_t channel, std::uint64_t id, std::uint64_t total, std::uint64_t index, std::span<const std::uint8_t> bytes, bool fragment, std::int64_t now) {
    Channel& c = channels_[channel];
    const std::uint32_t count = fragment ? unit_count(static_cast<std::size_t>(total)) : 1u;
    if (fragment) ++stats_.fragments_received;
    if (!reliable(c.config.kind)) {
        if (c.delivered_any && id <= c.latest) return true;
        if (!fragment) {
            deliver(channel, bytes, now);
            c.latest = id;
            c.delivered_any = true;
            if (c.partial.state != InMessage::State::Empty && c.partial.id <= id) {
                recycle(c.partial.data);
                c.partial.state = InMessage::State::Empty;
            }
            return true;
        }
        InMessage& p = c.partial;
        if (p.state != InMessage::State::Empty && p.id != id) {
            if (id < p.id) return true;
            recycle(p.data);
            p.state = InMessage::State::Empty;
        }
        if (p.state == InMessage::State::Empty) {
            p.id = id;
            p.fragments = count;
            p.received = 0;
            if (!payloads_.acquire(static_cast<std::size_t>(total), p.data)) return false;
            p.seen.assign(count, 0);
            p.state = InMessage::State::Partial;
        } else if (p.data.size() != total) {
            return false;
        }
        if (p.seen[static_cast<std::size_t>(index)] == 0) {
            std::memcpy(p.data.data() + index * kFragmentBytes, bytes.data(), bytes.size());
            p.seen[static_cast<std::size_t>(index)] = 1;
            ++p.received;
        }
        if (p.received == p.fragments) {
            deliver_owned(channel, p.data, now);
            c.latest = id;
            c.delivered_any = true;
            p.state = InMessage::State::Empty;
        }
        return true;
    }
    const std::size_t window = c.in.size();
    if (id < c.expected) return true;
    if (id >= c.expected + window) return false;
    InMessage& m = c.in[id % window];
    if (m.state == InMessage::State::Empty) {
        if (c.in_bytes + total > c.config.buffer_bytes) return false;
        m.id = id;
        m.fragments = count;
        m.received = 0;
        if (!payloads_.acquire(static_cast<std::size_t>(total), m.data)) return false;
        m.seen.assign(count, 0);
        m.state = InMessage::State::Partial;
        c.in_bytes += total;
    } else if (m.id != id) {
        return false;
    } else if (m.state != InMessage::State::Partial) {
        return true;
    } else if (m.data.size() != total) {
        return false;
    }
    if (m.seen[static_cast<std::size_t>(index)] == 0) {
        if (!bytes.empty()) std::memcpy(m.data.data() + index * kFragmentBytes, bytes.data(), bytes.size());
        m.seen[static_cast<std::size_t>(index)] = 1;
        ++m.received;
    }
    if (m.received < m.fragments) return true;
    m.state = InMessage::State::Complete;
    if (c.config.kind == ChannelKind::ReliableUnordered) {
        c.in_bytes -= m.data.size();
        deliver_owned(channel, m.data, now);
        m.state = InMessage::State::Delivered;
        while (c.in[c.expected % window].state == InMessage::State::Delivered && c.in[c.expected % window].id == c.expected) {
            c.in[c.expected % window].state = InMessage::State::Empty;
            ++c.expected;
        }
        return true;
    }
    while (c.in[c.expected % window].state == InMessage::State::Complete && c.in[c.expected % window].id == c.expected) {
        InMessage& next = c.in[c.expected % window];
        c.in_bytes -= next.data.size();
        deliver_owned(channel, next.data, now);
        next.state = InMessage::State::Empty;
        ++c.expected;
    }
    return true;
}

bool Session::poll(std::uint8_t& channel, std::span<const std::uint8_t>& data) {
    recycle(current_.data);
    current_.data = {};
    if (delivered_.empty()) return false;
    current_.channel = delivered_.front().channel;
    payloads_.move(delivered_.front().data, current_.data);
    delivered_.pop_front();
    delivered_bytes_ -= current_.data.size();
    --channels_[current_.channel].undelivered;
    channel = current_.channel;
    data = current_.data;
    return true;
}

void Session::on_ack(std::uint64_t largest, std::int64_t delay, std::uint64_t vector, std::int64_t now) {
    std::int64_t sample = -1;
    bool newly = false;
    auto ack_one = [&](std::uint64_t seq) {
        Sent& s = sent_[seq % kSentRing];
        if (!s.valid || s.seq != seq || s.acked) return;
        if (seq == largest && s.eliciting) sample = now - s.time;
        acked_packet(s, now);
        newly = true;
    };
    ack_one(largest);
    for (std::uint64_t i = 0; i < 64 && i + 1 <= largest; ++i)
        if ((vector >> i) & 1u) ack_one(largest - 1 - i);
    if (!any_acked_ || largest > largest_acked_) {
        largest_acked_ = largest;
        any_acked_ = true;
    }
    if (sample >= 0) {
        latest_rtt_ = sample;
        if (!have_rtt_) {
            min_rtt_ = smoothed_rtt_ = sample;
            rtt_var_ = sample / 2;
            have_rtt_ = true;
        } else {
            min_rtt_ = std::min(min_rtt_, sample);
            const std::int64_t ack_delay = std::min(delay, config_.max_ack_delay_ns);
            const std::int64_t adjusted = sample >= min_rtt_ + ack_delay ? sample - ack_delay : sample;
            rtt_var_ = (3 * rtt_var_ + std::abs(smoothed_rtt_ - adjusted)) / 4;
            smoothed_rtt_ = (7 * smoothed_rtt_ + adjusted) / 8;
        }
    }
    if (newly) pto_count_ = 0;
    detect_losses(now);
    for (Channel& c : channels_) if (reliable(c.config.kind)) release_acked(c);
}

void Session::acked_packet(Sent& s, std::int64_t now) {
    (void)now;
    s.acked = true;
    ++stats_.packets_acked;
    if (s.lost && s.in_flight) {
        ++stats_.spurious_losses;
        if (event_lost_ > 0 && s.time >= event_first_sent_ && s.time <= recovery_start_ && ++event_spurious_ >= event_lost_) {
            cwnd_ = std::max(cwnd_, undo_cwnd_);
            ssthresh_ = undo_ssthresh_;
            event_lost_ = event_spurious_ = 0;
            ++stats_.congestion_undos;
        }
    }
    if (s.in_flight && !s.lost) {
        const bool limited = bytes_in_flight_ + kMaxDatagram >= cwnd_ / 2;
        bytes_in_flight_ -= std::min<std::uint64_t>(s.bytes, bytes_in_flight_);
        if (s.time > recovery_start_ && limited) {
            if (cwnd_ < ssthresh_) cwnd_ += s.bytes;
            else cwnd_ += std::max<std::uint64_t>(1, kMaxDatagram * s.bytes / cwnd_);
            cwnd_ = std::min(cwnd_, kMaxWindow);
        }
    }
    for (std::uint32_t k = 0; k < s.ref_count; ++k) {
        const Ref& ref = refs_[static_cast<std::size_t>((s.ref_begin + k) & ref_mask_)];
        Channel& c = channels_[ref.channel];
        if (!reliable(c.config.kind) || ref.id < c.oldest) continue;
        OutMessage& m = c.out[ref.id % c.out.size()];
        if (!m.used || m.id != ref.id || ref.unit >= m.units.size() || m.units[ref.unit].acked) continue;
        m.units[ref.unit].acked = true;
        ++m.acked_units;
    }
    s.ref_count = 0;
}

void Session::release_acked(Channel& c) {
    while (c.oldest < c.next_id) {
        OutMessage& m = c.out[c.oldest % c.out.size()];
        if (!m.used || m.acked_units < m.units.size()) break;
        c.out_bytes -= m.data.size();
        outgoing_.release(m.data);
        m.data = {};
        m.used = false;
        ++c.oldest;
        if (c.cursor_id < c.oldest) {
            c.cursor_id = c.oldest;
            c.cursor_unit = 0;
        }
    }
}

void Session::lost_packet(Sent& s) {
    s.lost = true;
    ++stats_.packets_lost;
    if (s.in_flight) bytes_in_flight_ -= std::min<std::uint64_t>(s.bytes, bytes_in_flight_);
    for (std::uint32_t k = 0; k < s.ref_count; ++k) {
        const Ref& ref = refs_[static_cast<std::size_t>((s.ref_begin + k) & ref_mask_)];
        Channel& c = channels_[ref.channel];
        if (!reliable(c.config.kind) || ref.id < c.oldest) continue;
        OutMessage& m = c.out[ref.id % c.out.size()];
        if (!m.used || m.id != ref.id || ref.unit >= m.units.size()) continue;
        Unit& u = m.units[ref.unit];
        if (u.acked || u.queued) continue;
        u.queued = true;
        if (!c.resend.push_back({ref.id, ref.unit})) must_close_ = true;
    }
}

void Session::detect_losses(std::int64_t now) {
    if (!any_acked_) return;
    loss_time_ = 0;
    const std::int64_t loss_delay = std::max<std::int64_t>(9 * std::max(latest_rtt_, smoothed_rtt_) / 8, kGranularity);
    std::int64_t newest_lost = -1, earliest_lost = -1, run_start = -1;
    std::uint64_t batch = 0;
    bool persistent = false;
    // RFC 9002 section 7.6: lost packets spanning three probe timeouts with nothing acknowledged between them
    const std::int64_t persistent_after = 3 * (smoothed_rtt_ + std::max<std::int64_t>(4 * rtt_var_, kGranularity) + config_.max_ack_delay_ns);
    std::uint64_t seq = std::max<std::uint64_t>(first_unresolved_, largest_acked_ >= kSentRing ? largest_acked_ - kSentRing + 1 : 0);
    for (; seq < largest_acked_; ++seq) {
        Sent& s = sent_[seq % kSentRing];
        if (!s.valid || s.seq != seq) continue;
        if (s.acked) run_start = -1;
        if (s.acked || s.lost) continue;
        if (largest_acked_ - seq >= kPacketThreshold || s.time <= now - loss_delay) {
            lost_packet(s);
            if (s.in_flight) {
                newest_lost = std::max(newest_lost, s.time);
                earliest_lost = earliest_lost < 0 ? s.time : std::min(earliest_lost, s.time);
                ++batch;
                if (run_start < 0) run_start = s.time;
                else if (have_rtt_ && s.time - run_start > persistent_after) persistent = true;
            }
        } else {
            loss_time_ = loss_time_ == 0 ? s.time + loss_delay : std::min(loss_time_, s.time + loss_delay);
        }
    }
    if (next_seq_ - first_unresolved_ > kSentRing) first_unresolved_ = next_seq_ - kSentRing;
    while (first_unresolved_ < next_seq_) {
        const Sent& s = sent_[first_unresolved_ % kSentRing];
        if (s.valid && s.seq == first_unresolved_ && !s.acked && !s.lost) break;
        ++first_unresolved_;
    }
    if (newest_lost >= 0) congestion_event(newest_lost, earliest_lost, batch, now);
    if (persistent) {
        cwnd_ = min_window();
        event_lost_ = 0;  // never undone
        ++stats_.persistent_congestions;
    }
    const std::uint64_t total = stats_.packets_acked + stats_.packets_lost;
    stats_.loss = total != 0 ? static_cast<double>(stats_.packets_lost) / static_cast<double>(total) : 0.0;
}

void Session::congestion_event(std::int64_t sent_time, std::int64_t earliest, std::uint64_t lost, std::int64_t now) {
    if (sent_time <= recovery_start_ && event_lost_ != 0) {
        event_lost_ += lost;
        event_first_sent_ = std::min(event_first_sent_, earliest);
        return;
    }
    undo_cwnd_ = cwnd_;
    undo_ssthresh_ = ssthresh_;
    event_spurious_ = 0;
    event_lost_ = lost;
    event_first_sent_ = earliest;
    recovery_start_ = now;
    ssthresh_ = std::max<std::uint64_t>(cwnd_ / 2, min_window());
    cwnd_ = ssthresh_;
    ++stats_.congestion_events;
}

std::uint64_t Session::min_window() const noexcept {
    const double floor = config_.min_send_kbps * 125.0 * static_cast<double>(have_rtt_ ? smoothed_rtt_ : 100'000'000) / 1e9;
    return std::max<std::uint64_t>(kMinWindow, static_cast<std::uint64_t>(floor));
}

std::int64_t Session::pto_interval() const noexcept {
    const std::int64_t srtt = have_rtt_ ? smoothed_rtt_ : 333'000'000;  // RFC 9002's initial RTT
    const std::int64_t var = have_rtt_ ? rtt_var_ : srtt / 2;
    return srtt + std::max<std::int64_t>(4 * var, kGranularity) + config_.max_ack_delay_ns;
}

void Session::update(std::int64_t now) {
    if (loss_time_ != 0 && now >= loss_time_) detect_losses(now);
    if (bytes_in_flight_ > 0 && now >= last_eliciting_sent_ + (pto_interval() << std::min<std::uint32_t>(pto_count_, 6))) {
        ++pto_count_;
        ++stats_.pto_count;
        probes_ = 2;
        last_eliciting_sent_ = now;
        for (Channel& c : channels_) {
            if (!reliable(c.config.kind)) continue;
            for (std::uint64_t id = c.oldest; id < c.cursor_id + (c.cursor_unit > 0 ? 1 : 0) && id < c.next_id; ++id) {
                OutMessage& m = c.out[id % c.out.size()];
                bool queued = false;
                for (std::uint32_t u = 0; u < m.units.size(); ++u) {
                    if (m.units[u].acked || m.units[u].queued) continue;
                    m.units[u].queued = true;
                    if (!c.resend.push_front({id, u})) must_close_ = true;
                    queued = true;
                    break;
                }
                if (queued) break;
            }
        }
        if (pto_count_ >= 3) cwnd_ = min_window();  // persistent congestion (RFC 9002 section 7.6)
    }
    if (now - rate_window_ >= kSecond) {
        const double seconds = static_cast<double>(now - rate_window_) / 1e9;
        send_kbps_ = static_cast<double>(rate_sent_) * 8.0 / 1000.0 / seconds;
        receive_kbps_ = static_cast<double>(rate_received_) * 8.0 / 1000.0 / seconds;
        rate_sent_ = rate_received_ = 0;
        rate_window_ = now;
    }
}

bool Session::reliable_idle() const noexcept {
    for (const Channel& c : channels_)
        if (reliable(c.config.kind) && c.oldest != c.next_id) return false;
    return true;
}

void Session::reset_path() noexcept {
    cwnd_ = kInitialWindow;
    ssthresh_ = ~std::uint64_t{0};
    recovery_start_ = -1;
    have_rtt_ = false;
    pto_count_ = 0;
}

ConnectionStats Session::stats(std::int64_t) const {
    ConnectionStats s = stats_;
    s.rtt_ms = static_cast<double>(smoothed_rtt_) / 1e6;
    s.rtt_var_ms = static_cast<double>(rtt_var_) / 1e6;
    s.min_rtt_ms = static_cast<double>(min_rtt_) / 1e6;
    s.cwnd_bytes = cwnd_;
    s.bytes_in_flight = bytes_in_flight_;
    s.ssthresh_bytes = ssthresh_ == ~std::uint64_t{0} ? 0 : ssthresh_;
    s.send_kbps = send_kbps_;
    s.receive_kbps = receive_kbps_;
    s.receive_buffered_bytes = delivered_bytes_;
    for (const Channel& c : channels_) {
        s.receive_buffered_bytes += c.in_bytes;
        if (c.partial.state == InMessage::State::Partial) s.receive_buffered_bytes += c.partial.data.size();
    }
    return s;
}

}  // namespace jage::net
