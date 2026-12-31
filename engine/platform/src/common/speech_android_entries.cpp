// The Android backend's reading of JageSpeech's listener entries and voice lines (manual 04, "Text to speech"), compiled everywhere for its tests.
#include <algorithm>
#include <charconv>

#include "speech_internal.hpp"

namespace jage::platform::speech::detail {
namespace {

std::uint32_t index16(std::int64_t v) noexcept { return v <= 0 ? 0u : v >= 0xFFFFFFFF ? 0xFFFFFFFFu : static_cast<std::uint32_t>(v); }

bool integer(std::string_view text, std::int64_t& out) noexcept {
    const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
    return ec == std::errc() && p == text.data() + text.size();
}

}  // namespace

AndroidReport android_translate(AndroidFlight& f, const AndroidEntry& e) {
    AndroidReport r;
    if (f.id == 0 || f.key == 0 || e.key != f.key) return r;
    switch (static_cast<AndroidKind>(e.kind)) {
    case AndroidKind::Start: r.kind = AndroidReport::Kind::Started; break;
    case AndroidKind::Range: {
        const std::uint32_t start = index16(e.a), end = index16(e.b);
        r.kind = AndroidReport::Kind::Word;
        r.offset16 = f.from16 + start;
        r.length16 = end > start ? end - start : 0;
        f.word16 = r.offset16;
        break;
    }
    case AndroidKind::Done: r.kind = AndroidReport::Kind::Finished; break;
    case AndroidKind::Stopped: r.kind = AndroidReport::Kind::Stopped; break;
    case AndroidKind::Error: {
        std::string name;
        r.kind = AndroidReport::Kind::Failed;
        r.failure = android_failure(e.a, name);
        r.reason = "TextToSpeech reported " + name + " (" + std::to_string(e.a) + ")";
        break;
    }
    case AndroidKind::Ready: case AndroidKind::InitFailed: case AndroidKind::Closed: break;
    }
    return r;
}

Failure android_failure(std::int64_t code, std::string& name) {
    switch (code) {
    case -1: name = "ERROR"; return Failure::System;
    case -3: name = "ERROR_SYNTHESIS"; return Failure::System;
    case -4: name = "ERROR_SERVICE"; return Failure::System;
    case -5: name = "ERROR_OUTPUT"; return Failure::System;
    case -6: name = "ERROR_NETWORK"; return Failure::System;
    case -7: name = "ERROR_NETWORK_TIMEOUT"; return Failure::System;
    case -8: name = "ERROR_INVALID_REQUEST"; return Failure::System;
    case -9: name = "ERROR_NOT_INSTALLED_YET"; return Failure::UnknownLanguage;
    default: name = "an unknown error code"; return Failure::System;
    }
}

VoiceQuality android_quality(std::int64_t quality) noexcept {
    if (quality >= 500) return VoiceQuality::Premium;
    if (quality >= 400) return VoiceQuality::Enhanced;
    if (quality >= 100) return VoiceQuality::Default;
    return VoiceQuality::Unknown;
}

void android_voices(std::string_view lines, std::vector<Voice>& out) {
    out.clear();
    while (!lines.empty()) {
        const std::size_t end = std::min(lines.find('\n'), lines.size());
        std::string_view line = lines.substr(0, end);
        lines.remove_prefix(std::min(end + 1, lines.size()));
        if (std::count(line.begin(), line.end(), '\t') != 3) continue;
        std::string_view field[4];
        for (std::string_view& f : field) {
            const std::size_t tab = std::min(line.find('\t'), line.size());
            f = line.substr(0, tab);
            line.remove_prefix(std::min(tab + 1, line.size()));
        }
        std::int64_t quality = 0;
        if (field[0].empty() || field[1].empty() || !integer(field[2], quality) || (field[3] != "0" && field[3] != "1")) continue;
        Voice v;
        v.id = field[0];
        v.name = field[0];
        v.language = field[1];
        v.quality = android_quality(quality);
        v.network = field[3] == "1";
        out.push_back(std::move(v));
    }
}

}  // namespace jage::platform::speech::detail
