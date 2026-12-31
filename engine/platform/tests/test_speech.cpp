// platform.speech: the text-to-speech contract on the null backend, through the real speech thread and mailbox (manual 04, "Text to speech").
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "../src/common/speech_internal.hpp"
#include "alloc_hook.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/library.hpp"
#include "jage/platform/speech.hpp"
#include "jage/platform/speech_backend.hpp"
#include "jage/test/test.hpp"

namespace {

namespace sp = jage::platform::speech;
namespace nb = jage::platform::speech::null_backend;
using sp::EventType;

// The null backend, freshly configured, with nothing open.
void fresh(nb::Config c = {}) {
    sp::select(sp::Backend::Null);
    nb::configure(c);
    std::vector<sp::Event> drop;
    (void)sp::poll(drop);
}

nb::Config stepped(sp::PauseKind pause = sp::PauseKind::InPlace) {
    nb::Config c;
    c.mode = nb::Mode::Stepped;
    c.pause = pause;
    return c;
}

std::vector<sp::Event> take() {
    std::vector<sp::Event> e;
    (void)sp::poll(e);
    return e;
}

sp::UtteranceId say(const std::string& text, const std::string& language = {}, const std::string& voice = {}, bool interrupt = false) {
    sp::Utterance u;
    u.text = text;
    u.language = language;
    u.voice = voice;
    u.interrupt = interrupt;
    sp::UtteranceId id = 0;
    JAGE_CHECK(sp::speak(u, &id) == sp::Status::Ok);
    return id;
}

bool is(const sp::Event& e, EventType t, sp::UtteranceId id) { return e.type == t && e.id == id; }

}  // namespace

JAGE_TEST(speech, one_utterance_gives_started_its_words_in_utf8_and_utf16_and_finished) {
    fresh();
    const sp::UtteranceId id = say("Grüße \xF0\x9F\x98\x80 dir");
    const auto e = take();
    JAGE_CHECK(e.size() == 5 && is(e[0], EventType::Started, id) && is(e[4], EventType::Finished, id));
    JAGE_CHECK(e[1].type == EventType::Word && e[1].offset == 0 && e[1].length == 7 && e[1].offset16 == 0 && e[1].length16 == 5);
    JAGE_CHECK(e[2].offset == 8 && e[2].length == 4 && e[2].offset16 == 6 && e[2].length16 == 2);
    JAGE_CHECK(e[3].offset == 13 && e[3].length == 3 && e[3].offset16 == 9 && e[3].length16 == 3);
    JAGE_CHECK(!sp::speaking());
}

JAGE_TEST(speech, two_utterances_keep_their_order_and_the_second_starts_without_a_poll) {
    fresh(stepped());
    const sp::UtteranceId a = say("eins"), b = say("zwei");
    JAGE_CHECK(b > a);
    JAGE_CHECK(nb::step() && nb::step() && nb::step());  // a: Started, Word, Finished
    JAGE_CHECK(nb::step());  // b is in flight already: its Started
    const auto e = take();
    JAGE_CHECK(e.size() == 4 && is(e[2], EventType::Finished, a) && is(e[3], EventType::Started, b));
    JAGE_CHECK(nb::step() && nb::step());
    JAGE_CHECK(take().back().type == EventType::Finished && !sp::speaking());
}

JAGE_TEST(speech, stop_ends_the_one_in_flight_and_the_queued_one_in_order_and_drops_later_reports) {
    fresh(stepped());
    const sp::UtteranceId a = say("eins zwei"), b = say("drei");
    JAGE_CHECK(nb::step());
    JAGE_CHECK(sp::stop() == sp::Status::Ok);
    JAGE_CHECK(!nb::step());  // the backend stopped: nothing in flight
    sp::report_finished(a);   // a late report from a system thread
    const auto e = take();
    JAGE_CHECK(e.size() == 3 && is(e[0], EventType::Started, a) && is(e[1], EventType::Stopped, a) && is(e[2], EventType::Stopped, b));
    JAGE_CHECK(take().empty() && !sp::speaking());
}

JAGE_TEST(speech, stop_when_idle_is_not_speaking) {
    fresh();
    JAGE_CHECK(sp::stop() == sp::Status::NotSpeaking && sp::pause() == sp::Status::NotSpeaking && sp::resume() == sp::Status::NotSpeaking);
}

JAGE_TEST(speech, pause_and_resume_answer_by_the_last_accepted_request_in_one_frame) {
    fresh(stepped());
    const sp::UtteranceId id = say("eins");
    JAGE_CHECK(sp::pause() == sp::Status::Ok && sp::resume() == sp::Status::Ok && sp::resume() == sp::Status::NotSpeaking);
    JAGE_CHECK(nb::step() && nb::step() && nb::step());
    const auto e = take();
    JAGE_CHECK(e.size() == 3 && is(e[0], EventType::Started, id) && is(e[2], EventType::Finished, id) && !sp::paused());
}

JAGE_TEST(speech, pause_holds_the_steps_and_resume_continues) {
    fresh(stepped());
    const sp::UtteranceId id = say("eins zwei");
    JAGE_CHECK(nb::step() && nb::step());
    JAGE_CHECK(sp::pause() == sp::Status::Ok);
    JAGE_CHECK(!nb::step());
    auto e = take();
    JAGE_CHECK(e.size() == 3 && is(e[2], EventType::Paused, id) && sp::paused());
    JAGE_CHECK(sp::pause() == sp::Status::NotSpeaking);
    JAGE_CHECK(sp::resume() == sp::Status::Ok && sp::resume() == sp::Status::NotSpeaking);
    JAGE_CHECK(nb::step() && nb::step());
    e = take();
    JAGE_CHECK(e.size() == 3 && is(e[0], EventType::Resumed, id) && e[1].offset == 5 && is(e[2], EventType::Finished, id) && !sp::paused());
}

JAGE_TEST(speech, stop_while_paused_clears_paused) {
    fresh(stepped());
    const sp::UtteranceId id = say("eins");
    JAGE_CHECK(nb::step() && sp::pause() == sp::Status::Ok);
    (void)take();
    JAGE_CHECK(sp::paused() && sp::stop() == sp::Status::Ok);
    const auto e = take();
    JAGE_CHECK(e.size() == 1 && is(e[0], EventType::Stopped, id) && !sp::paused() && !sp::speaking());
}

JAGE_TEST(speech, interrupt_stops_the_earlier_ones_before_the_new_one_starts) {
    fresh(stepped());
    const sp::UtteranceId a = say("eins"), b = say("zwei");
    JAGE_CHECK(nb::step());
    const sp::UtteranceId c = say("drei", {}, {}, true);
    JAGE_CHECK(nb::step());
    const auto e = take();
    JAGE_CHECK(e.size() == 4 && is(e[0], EventType::Started, a) && is(e[1], EventType::Stopped, a) && is(e[2], EventType::Stopped, b) && is(e[3], EventType::Started, c));
    JAGE_CHECK(sp::stop() == sp::Status::Ok);
    (void)take();
}

JAGE_TEST(speech, a_failed_utterance_names_its_reason_and_the_next_one_starts) {
    fresh(stepped());
    const sp::UtteranceId a = say("eins"), b = say("zwei");
    JAGE_CHECK(nb::step() && nb::fail_current("engine error -3"));
    JAGE_CHECK(nb::step());
    const auto e = take();
    JAGE_CHECK(e.size() == 3 && is(e[1], EventType::Failed, a) && e[1].failure == sp::Failure::System && e[1].reason == "engine error -3" && is(e[2], EventType::Started, b));
    JAGE_CHECK(sp::stop() == sp::Status::Ok);
    (void)take();
}

JAGE_TEST(speech, an_unknown_voice_is_accepted_and_fails_as_an_event) {
    fresh();
    const sp::UtteranceId id = say("eins", {}, "no.such.voice");
    const auto e = take();
    JAGE_CHECK(e.size() == 1 && is(e[0], EventType::Failed, id) && e[0].failure == sp::Failure::UnknownVoice && !sp::speaking());
}

JAGE_TEST(speech, languages_resolve_by_the_matching_rule) {
    nb::Config c;
    c.voices = {{"de.net", "Netz", "de-DE", sp::VoiceQuality::Premium, true}, {"de.low", "Leise", "de-DE", sp::VoiceQuality::Default, false},
                {"de.hi", "Hoch", "de-DE", sp::VoiceQuality::Enhanced, false}, {"en", "English", "en-US", sp::VoiceQuality::Default, false}};
    fresh(c);
    const sp::UtteranceId bad = say("eins", "fr-FR");
    auto e = take();
    JAGE_CHECK(e.size() == 1 && is(e[0], EventType::Failed, bad) && e[0].failure == sp::Failure::UnknownLanguage);
    (void)say("eins", "de");
    (void)take();
    JAGE_CHECK(nb::last_received().voice == "de.hi");  // local before network, then the higher quality
    (void)say("eins", "de_de");
    e = take();
    JAGE_CHECK(e.back().type == EventType::Finished && nb::last_received().voice == "de.hi");
    (void)say("eins", "de-AT");
    e = take();
    JAGE_CHECK(e.size() == 1 && e[0].failure == sp::Failure::UnknownLanguage);
}

JAGE_TEST(speech, a_voice_with_a_language_of_another_primary_tag_is_refused) {
    fresh();
    sp::Utterance u;
    u.text = "eins";
    u.voice = "jage.null.de-DE";
    u.language = "en";
    JAGE_CHECK(sp::speak(u) == sp::Status::InvalidParameter && !sp::speaking());
    u.language = "de";
    JAGE_CHECK(sp::speak(u) == sp::Status::Ok);
    JAGE_CHECK(take().back().type == EventType::Finished);
}

JAGE_TEST(speech, bad_requests_are_refused_without_an_id_or_an_event) {
    fresh();
    sp::Utterance u;
    u.text = "eins";
    sp::UtteranceId id = 0;
    for (const float r : {0.49f, 2.01f, std::numeric_limits<float>::quiet_NaN()}) {
        u.rate = r;
        JAGE_CHECK(sp::speak(u, &id) == sp::Status::InvalidParameter);
    }
    u.rate = 1.0f;
    u.pitch = 0.4f;
    JAGE_CHECK(sp::speak(u, &id) == sp::Status::InvalidParameter);
    u.pitch = 1.0f;
    u.volume = 1.5f;
    JAGE_CHECK(sp::speak(u, &id) == sp::Status::InvalidParameter);
    u.volume = 1.0f;
    u.text.clear();
    JAGE_CHECK(sp::speak(u, &id) == sp::Status::InvalidText);
    u.text.assign(sp::kMaxTextBytes + 1, 'a');
    JAGE_CHECK(sp::speak(u, &id) == sp::Status::InvalidText);
    u.text = "ab\xC3";
    JAGE_CHECK(sp::speak(u, &id) == sp::Status::InvalidText);
    JAGE_CHECK(id == 0 && !sp::speaking() && take().empty());
}

JAGE_TEST(speech, not_available_answers_with_its_reason) {
    nb::Config c;
    c.available = false;
    c.reason = "no service in this test";
    fresh(c);
    std::vector<sp::Voice> v;
    sp::Utterance u;
    u.text = "eins";
    JAGE_CHECK(sp::speak(u) == sp::Status::NotAvailable && sp::voices(v) == sp::Status::NotAvailable);
    const sp::Availability a = sp::availability();
    JAGE_CHECK(a.state == sp::State::Unavailable && a.backend == "null" && a.reason == "no service in this test");
}

JAGE_TEST(speech, a_starting_backend_queues_and_starts_at_ready_or_fails_when_it_turns_unavailable) {
    nb::Config c;
    c.ready = false;
    fresh(c);
    std::vector<sp::Voice> v;
    JAGE_CHECK(sp::voices(v) == sp::Status::NotReady && sp::availability().state == sp::State::Starting);
    const sp::UtteranceId id = say("eins");
    JAGE_CHECK(take().empty());
    nb::set_ready();
    auto e = take();
    JAGE_CHECK(e.size() == 3 && is(e[0], EventType::Started, id) && sp::voices(v) == sp::Status::Ok && v.size() == 2);
    fresh(c);
    const sp::UtteranceId late = say("zwei");
    nb::set_unavailable("the service did not bind");
    e = take();
    JAGE_CHECK(e.size() == 1 && is(e[0], EventType::Failed, late) && e[0].failure == sp::Failure::Unavailable && e[0].reason == "the service did not bind");
    JAGE_CHECK(sp::availability().state == sp::State::Unavailable);
}

JAGE_TEST(speech, a_service_that_dies_reopens_once_and_unavailable_is_final_until_prepare) {
    fresh(stepped());
    const sp::UtteranceId a = say("eins");
    JAGE_CHECK(nb::step());
    nb::set_unavailable("the service disconnected");
    auto e = take();
    JAGE_CHECK(e.size() == 2 && is(e[1], EventType::Failed, a) && e[1].failure == sp::Failure::System && e[1].reason == "the service disconnected");
    JAGE_CHECK(sp::availability().state == sp::State::Ready);  // opened again at once
    nb::set_unavailable("the service disconnected again");     // no utterance since the reopen
    const sp::Availability gone = sp::availability();
    JAGE_CHECK(gone.state == sp::State::Unavailable && gone.reason == "the service disconnected again");
    sp::Utterance u;
    u.text = "zwei";
    JAGE_CHECK(sp::speak(u) == sp::Status::NotAvailable);
    sp::prepare();
    JAGE_CHECK(sp::availability().state == sp::State::Ready && sp::speak(u) == sp::Status::Ok);
    JAGE_CHECK(sp::stop() == sp::Status::Ok);
    (void)take();
}

// A silent port backend in place of the build's own, so the select test opens no system synthesiser.
class QuietBackend final : public sp::SystemBackend {
public:
    std::string_view name() const noexcept override { return "quiet"; }
    void open() override { sp::report_ready({}, {}); }
    void start(const sp::Request&) override {}
    void stop() override {}
    bool pause() override { return true; }
    bool resume() override { return true; }
    void close() override {}
};
std::unique_ptr<sp::SystemBackend> make_quiet() { return std::make_unique<QuietBackend>(); }

JAGE_TEST(speech, select_ends_open_utterances_and_the_state_follows_the_polled_events) {
    sp::register_system_backend("quiet", &make_quiet);
    fresh(stepped());
    const sp::UtteranceId id = say("eins");
    JAGE_CHECK(nb::step() && sp::pause() == sp::Status::Ok);
    JAGE_CHECK(sp::speaking() && !sp::paused());  // nothing polled yet
    (void)take();
    JAGE_CHECK(sp::paused());
    sp::select(sp::Backend::System);
    JAGE_CHECK(sp::speaking() && sp::paused() && sp::availability().backend == "quiet");
    sp::select(sp::Backend::Null);
    const auto e = take();
    JAGE_CHECK(e.size() == 1 && is(e[0], EventType::Stopped, id) && !sp::speaking() && !sp::paused());
}

JAGE_TEST(speech, the_pure_helpers_map_offsets_escapes_words_and_parameters) {
    namespace d = sp::detail;
    d::OffsetCursor c;
    const std::string text = "a\xF0\x9F\x98\x80" "b\xC3\xA4";
    c.reset(text);
    JAGE_CHECK(c.byte_of(1) == 1 && c.byte_of(3) == 5 && c.byte_of(4) == 6 && c.byte_of(0) == 0 && c.unit_of(6) == 4 && c.unit_of(8) == 5);
    const d::SapiText t = d::sapi_text("a<b&\xC3\xA4", 3);
    JAGE_CHECK(t.xml == u"<pitch absmiddle=\"3\"/>a&lt;b&amp;ä" && t.prefix == 22);
    JAGE_CHECK(d::sapi_source_unit(t, 22) == 0 && d::sapi_source_unit(t, 23) == 1 && d::sapi_source_unit(t, 27) == 2 && d::sapi_source_unit(t, 28) == 3 && d::sapi_source_unit(t, 33) == 4 && d::sapi_source_unit(t, 34) == 5);
    std::vector<d::WordRange> w;
    d::split_words("  eins\tzwei  ", w);
    JAGE_CHECK(w.size() == 2 && w[0].offset == 2 && w[0].length == 4 && w[1].offset == 7);
    JAGE_CHECK(d::ssml_with_marks("a <b>", {{0, 1}, {2, 3}}) == "<speak><mark name=\"0\"/>a <mark name=\"1\"/>&lt;b&gt;</speak>");
    JAGE_CHECK(d::sapi_rate(0.5f) == -6 && d::sapi_rate(1.0f) == 0 && d::sapi_rate(2.0f) == 6);
    JAGE_CHECK(d::sapi_pitch(0.5f) == -10 && d::sapi_pitch(1.0f) == 0 && d::sapi_pitch(2.0f) == 10 && d::sapi_volume(0.5f) == 50);
    JAGE_CHECK(d::spd_rate(0.5f) == -63 && d::spd_rate(2.0f) == 63 && d::spd_pitch(0.5f) == -100 && d::spd_volume(0.0f) == -100 && d::spd_volume(1.0f) == 100);
}

JAGE_TEST(speech, an_idle_poll_takes_no_lock_and_nothing_allocates_on_the_consumer_after_speak) {
    sp::shutdown();  // the mailbox starts from its reserved room, not from the earlier cases' bursts
    fresh();
    std::vector<sp::Event> out;
    out.reserve(128);
    auto& counts = sp::detail::lock_counts();
    sp::detail::wait_until_idle();  // the counts are the speech thread's too: it ends its batch before they are read
    const std::uint64_t before = counts.outbox.load() + counts.mailbox.load();
    for (int i = 0; i < 1000; ++i) (void)sp::poll(out);
    JAGE_CHECK(counts.outbox.load() + counts.mailbox.load() == before && out.empty());
    std::string text;
    for (int i = 0; i < 50; ++i) text += "wort ";
    sp::Utterance u;
    u.text = text;
    JAGE_CHECK(sp::speak(u) == sp::Status::Ok);
    jage::platform::alloc_hook::thread_count = 0;
    jage::platform::alloc_hook::thread_watch = true;
    for (int i = 0; i < 1000; ++i) (void)sp::poll(out);
    jage::platform::alloc_hook::thread_watch = false;
    if (jage::platform::alloc_hook::counts()) JAGE_CHECK(jage::platform::alloc_hook::thread_count == 0);
    JAGE_CHECK(out.size() == 52 && out.back().type == EventType::Finished && !sp::speaking());
    nb::configure(stepped());
    u.text = "eins zwei";
    JAGE_CHECK(sp::speak(u) == sp::Status::Ok && nb::step());
    out.clear();
    // the thread held, the calls queue in the mailbox as they do where it wakes late
    jage::platform::alloc_hook::thread_count = 0;
    jage::platform::alloc_hook::thread_watch = true;
    sp::detail::hold_thread(true);
    const bool calls = sp::pause() == sp::Status::Ok && sp::resume() == sp::Status::Ok && sp::stop() == sp::Status::Ok;
    sp::detail::hold_thread(false);
    (void)sp::poll(out);
    jage::platform::alloc_hook::thread_watch = false;
    if (jage::platform::alloc_hook::counts()) JAGE_CHECK(jage::platform::alloc_hook::thread_count == 0);
    JAGE_CHECK(calls && !sp::speaking());
}

JAGE_TEST(speech, prepare_warms_the_voice_the_rule_picks_and_an_unknown_language_warms_nothing) {
    fresh();
    sp::prepare("de");
    JAGE_CHECK(nb::last_received().warmed == "jage.null.de-DE" && !sp::availability().warming);
    sp::prepare({}, "jage.null.en-US");
    JAGE_CHECK(nb::last_received().warmed == "jage.null.en-US");
    sp::prepare("fr");
    JAGE_CHECK(nb::last_received().warmed == "jage.null.en-US" && !sp::availability().warming && sp::availability().state == sp::State::Ready);
    JAGE_CHECK(take().empty() && !sp::speaking());
}

JAGE_TEST(speech, an_at_word_pause_repeats_the_last_word_without_a_second_started) {
    fresh(stepped(sp::PauseKind::AtWord));
    JAGE_CHECK(sp::availability().pause == sp::PauseKind::AtWord);
    const sp::UtteranceId id = say("eins zwei");
    JAGE_CHECK(nb::step() && nb::step() && nb::step());  // Started, eins, zwei
    JAGE_CHECK(sp::pause() == sp::Status::Ok);
    (void)take();
    JAGE_CHECK(sp::resume() == sp::Status::Ok && nb::step() && nb::step());
    const auto e = take();
    JAGE_CHECK(e.size() == 3 && is(e[0], EventType::Resumed, id) && e[1].type == EventType::Word && e[1].offset == 5 && e[1].length == 4 && is(e[2], EventType::Finished, id));
}

// Android: entries count only for the flight's system utterance, words lie in the whole text, a resume restarts at the last word.
JAGE_TEST(speech, the_android_entries_follow_the_flights_system_utterance_and_count_words_in_the_whole_text) {
    namespace d = sp::detail;
    using K = d::AndroidKind;
    using R = d::AndroidReport::Kind;
    const auto entry = [](K k, std::int64_t key, std::int64_t a = 0, std::int64_t b = 0) { return d::AndroidEntry{static_cast<std::int64_t>(k), key, a, b}; };
    d::AndroidFlight f;
    f.id = 7;
    f.key = 1;
    JAGE_CHECK(d::android_translate(f, entry(K::Start, 1)).kind == R::Started);
    d::AndroidReport r = d::android_translate(f, entry(K::Range, 1, 5, 9));
    JAGE_CHECK(r.kind == R::Word && r.offset16 == 5 && r.length16 == 4 && f.word16 == 5);
    f.key = 0;  // paused: the stop of the old system utterance is dropped
    JAGE_CHECK(d::android_translate(f, entry(K::Stopped, 1, 1)).kind == R::None);
    f.key = 2;
    f.from16 = f.word16;
    r = d::android_translate(f, entry(K::Range, 2, 0, 4));
    JAGE_CHECK(r.kind == R::Word && r.offset16 == 5 && r.length16 == 4);
    JAGE_CHECK(d::android_translate(f, entry(K::Range, 1, 10, 14)).kind == R::None && d::android_translate(f, entry(K::Done, 1)).kind == R::None);
    r = d::android_translate(f, entry(K::Range, 2, 6, 3));
    JAGE_CHECK(r.kind == R::Word && r.offset16 == 11 && r.length16 == 0);
    JAGE_CHECK(d::android_translate(f, entry(K::Done, 2)).kind == R::Finished && d::android_translate(f, entry(K::Stopped, 2)).kind == R::Stopped);
    r = d::android_translate(f, entry(K::Error, 2, -9));
    JAGE_CHECK(r.kind == R::Failed && r.failure == sp::Failure::UnknownLanguage && r.reason.find("ERROR_NOT_INSTALLED_YET (-9)") != std::string::npos);
    r = d::android_translate(f, entry(K::Error, 2, -6));
    JAGE_CHECK(r.kind == R::Failed && r.failure == sp::Failure::System && r.reason.find("ERROR_NETWORK (-6)") != std::string::npos);
    JAGE_CHECK(d::android_translate(f, entry(K::Ready, 2)).kind == R::None && d::android_translate(f, entry(K::Closed, 2)).kind == R::None);
    d::AndroidFlight idle;
    JAGE_CHECK(d::android_translate(idle, entry(K::Start, 0)).kind == R::None);
}

JAGE_TEST(speech, the_android_voice_lines_become_voices_and_a_malformed_line_is_skipped) {
    namespace d = sp::detail;
    std::vector<sp::Voice> v;
    d::android_voices("de-de-x-deb-local\tde-DE\t400\t0\nno tabs\nen-us-x-sfg-network\ten-US\t500\t1\n\tde-DE\t300\t0\nx\ten-GB\tloud\t0\n"
                      "y\ten-GB\t300\t2\nz\ten-GB\t300\t0\textra\nfr-fr-language\tfr-FR\t300\t0",
                      v);
    JAGE_CHECK(v.size() == 3);
    if (v.size() != 3) return;
    JAGE_CHECK(v[0].id == "de-de-x-deb-local" && v[0].name == v[0].id && v[0].language == "de-DE" && v[0].quality == sp::VoiceQuality::Enhanced && !v[0].network);
    JAGE_CHECK(v[1].quality == sp::VoiceQuality::Premium && v[1].network && v[2].id == "fr-fr-language" && v[2].quality == sp::VoiceQuality::Default);
    JAGE_CHECK(d::android_quality(100) == sp::VoiceQuality::Default && d::android_quality(0) == sp::VoiceQuality::Unknown);
    JAGE_CHECK(sp::match_voice(v, "en") == 1 && sp::match_voice(v, "de-DE") == 0 && sp::match_voice(v, "it") == -1);
}

// The report of `jage play --tts-report` passes on the null backend and names what failed when the service is unavailable.
JAGE_TEST(speech, the_device_report_passes_on_the_null_backend_and_fails_without_a_service) {
    fresh(stepped());
    const sp::Report r = sp::device_report([](void*) { (void)nb::step(); }, nullptr);
    std::string all;
    for (const std::string& line : r.lines) all += line + "\n";
    JAGE_CHECK(!r.failed && all.find("FAILED") == std::string::npos);
    for (const char* want : {"tts: backend null state ready", "tts: voice jage.null.de-DE de-DE", "2 voices, 1 for de-DE", "warm-up of de-DE ended after ", "rate 1: started ", "rate 0.5: started ",
                             "rate 2: started ", "rates: the null backend speaks no audio", "6 words", "finished ", "pause at word 2 for 500 ms: paused ", "stop at started: started ", "stopped ",
                             "language xx-XX: failed ", "unknown-language: no installed voice speaks xx-XX"})
        JAGE_CHECK(all.find(want) != std::string::npos);
    JAGE_CHECK(!sp::detail::thread_running());
    nb::Config off;
    off.available = false;
    off.reason = "no service in this test";
    fresh(off);
    const sp::Report missing = sp::device_report([](void*) {}, nullptr);
    JAGE_CHECK(missing.failed && !missing.lines.empty() && missing.lines.back() == "tts: FAILED the speech service is not ready: no service in this test");
}

JAGE_TEST(speech, a_foreign_thread_report_reaches_poll_and_shutdown_stops_and_restarts) {
    fresh(stepped());
    const sp::UtteranceId id = say("eins zwei");
    std::thread([id] { sp::report_word8(id, 5, 4); }).join();
    auto e = take();
    JAGE_CHECK(e.size() == 2 && is(e[0], EventType::Started, id) && e[1].type == EventType::Word && e[1].offset == 5 && e[1].offset16 == 5);
    sp::shutdown();
    e = take();
    JAGE_CHECK(e.size() == 1 && is(e[0], EventType::Stopped, id) && !sp::speaking());
    nb::configure({});
    const sp::UtteranceId again = say("drei");
    e = take();
    JAGE_CHECK(e.size() == 3 && is(e[2], EventType::Finished, again));
    sp::shutdown();
}

JAGE_TEST(speech, a_pause_before_started_is_held_and_paused_follows_started) {
    fresh(stepped());
    const sp::UtteranceId id = say("eins zwei");
    JAGE_CHECK(sp::pause() == sp::Status::Ok);
    JAGE_CHECK(nb::step() && !nb::step());  // Started, then held
    const auto e = take();
    JAGE_CHECK(e.size() == 2 && is(e[0], EventType::Started, id) && is(e[1], EventType::Paused, id) && sp::paused());
    JAGE_CHECK(sp::stop() == sp::Status::Ok);
    (void)take();
}

JAGE_TEST(speech, a_pause_while_the_backend_starts_is_held_and_applied_at_the_start) {
    nb::Config c = stepped();
    c.ready = false;
    fresh(c);
    const sp::UtteranceId id = say("eins");
    JAGE_CHECK(sp::pause() == sp::Status::Ok);
    JAGE_CHECK(take().empty());
    nb::set_ready();
    JAGE_CHECK(nb::step() && !nb::step());
    const auto e = take();
    JAGE_CHECK(e.size() == 2 && is(e[0], EventType::Started, id) && is(e[1], EventType::Paused, id) && sp::paused());
    JAGE_CHECK(sp::resume() == sp::Status::Ok && nb::step() && nb::step());
    JAGE_CHECK(take().back().type == EventType::Finished && !sp::paused());
}

JAGE_TEST(speech, a_pause_racing_the_end_of_one_utterance_pauses_the_next) {
    fresh(stepped());
    const sp::UtteranceId a = say("eins"), b = say("zwei");
    JAGE_CHECK(nb::step() && nb::step() && nb::step());  // a ends, b is in flight
    JAGE_CHECK(sp::pause() == sp::Status::Ok && nb::step() && !nb::step());
    const auto e = take();
    JAGE_CHECK(e.size() == 5 && is(e[2], EventType::Finished, a) && is(e[3], EventType::Started, b) && is(e[4], EventType::Paused, b));
    JAGE_CHECK(sp::stop() == sp::Status::Ok);
    (void)take();
}

JAGE_TEST(speech, a_pause_the_backend_refuses_comes_back_and_clears_the_request) {
    nb::Config c = stepped();
    c.refuse_pause = true;
    fresh(c);
    (void)say("eins");
    JAGE_CHECK(nb::step() && sp::pause() == sp::Status::Ok && sp::pause() == sp::Status::NotSpeaking);
    const auto e = take();
    JAGE_CHECK(e.size() == 1 && !sp::paused());
    JAGE_CHECK(sp::pause() == sp::Status::Ok);  // the refusal ended the request
    JAGE_CHECK(sp::stop() == sp::Status::Ok);
    (void)take();
}

JAGE_TEST(speech, a_resume_the_backend_refuses_comes_back_and_clears_the_request) {
    nb::Config c = stepped();
    c.refuse_resume = true;
    fresh(c);
    (void)say("eins");
    JAGE_CHECK(nb::step() && sp::pause() == sp::Status::Ok);
    (void)take();
    JAGE_CHECK(sp::paused() && sp::resume() == sp::Status::Ok && sp::resume() == sp::Status::NotSpeaking);
    (void)take();
    JAGE_CHECK(sp::paused() && sp::resume() == sp::Status::Ok);  // still paused, the request ended
    JAGE_CHECK(sp::stop() == sp::Status::Ok);
    (void)take();
}

JAGE_TEST(speech, a_service_that_does_not_answer_its_start_becomes_unavailable_after_the_timeout) {
    sp::detail::set_start_timeout(0.05);
    nb::Config c;
    c.ready = false;
    fresh(c);
    const sp::UtteranceId id = say("eins");
    JAGE_CHECK(sp::wait(5.0));
    const auto e = take();
    sp::detail::set_start_timeout(sp::detail::kStartTimeoutSeconds);
    JAGE_CHECK(e.size() == 1 && is(e[0], EventType::Failed, id) && e[0].failure == sp::Failure::Unavailable && e[0].reason == "the speech service did not answer within 1 s");
    JAGE_CHECK(sp::availability().state == sp::State::Unavailable);
}

JAGE_TEST(speech, started_is_synthesised_before_a_finished_the_system_sent_alone) {
    fresh(stepped());
    const sp::UtteranceId id = say("eins");
    std::thread([id] { sp::report_finished(id); }).join();
    const auto e = take();
    JAGE_CHECK(e.size() == 2 && is(e[0], EventType::Started, id) && is(e[1], EventType::Finished, id));
}

JAGE_TEST(speech, a_word_range_past_the_text_is_clamped) {
    fresh(stepped());
    const sp::UtteranceId id = say("eins");
    std::thread([id] {
        sp::report_word16(id, 2, 0xFFFFFFFFu);
        sp::report_word16(id, 100, 5);
    }).join();
    const auto e = take();
    JAGE_CHECK(e.size() == 3 && e[1].offset == 2 && e[1].length == 2 && e[1].length16 == 2 && e[2].offset == 4 && e[2].length == 0);
    JAGE_CHECK(sp::stop() == sp::Status::Ok);
    (void)take();
}

JAGE_TEST(speech, a_report_of_a_closed_backend_instance_is_dropped) {
    nb::Config c;
    c.ready = false;
    fresh(c);
    std::thread([] { sp::report_ready({}, {}, 0xFFFFFFFFull); }).join();
    (void)nb::step();  // a marker: the stale report was handled before it
    JAGE_CHECK(sp::availability().state == sp::State::Starting);
    nb::set_ready();
    JAGE_CHECK(sp::availability().state == sp::State::Ready);
}

JAGE_TEST(speech, the_per_frame_state_reads_take_no_lock_and_allocate_nothing) {
    fresh();
    auto& counts = sp::detail::lock_counts();
    sp::detail::wait_until_idle();
    const std::uint64_t before = counts.outbox.load() + counts.mailbox.load();
    jage::platform::alloc_hook::thread_count = 0;
    jage::platform::alloc_hook::thread_watch = true;
    bool same = true;
    for (int i = 0; i < 1000; ++i) same &= sp::flags().state == sp::State::Ready && !sp::speaking() && !sp::paused();
    jage::platform::alloc_hook::thread_watch = false;
    if (jage::platform::alloc_hook::counts()) JAGE_CHECK(jage::platform::alloc_hook::thread_count == 0);
    JAGE_CHECK(same && counts.outbox.load() + counts.mailbox.load() == before);
    JAGE_CHECK(sp::has_voice("de") == 1 && sp::has_voice("fr") == 0);
}

JAGE_TEST(speech, the_end_of_a_run_leaves_nothing_for_the_next) {
    fresh(stepped());
    (void)say("eins");
    JAGE_CHECK(nb::step() && sp::stop() == sp::Status::Ok);
    sp::shutdown();  // what a run's end does: the thread joined, its last events taken
    std::vector<sp::Event> drop;
    (void)sp::poll(drop);
    JAGE_CHECK(!sp::speaking() && !sp::detail::thread_running() && (void(sp::flags()), !sp::detail::thread_running()));
    nb::configure({});
    const sp::UtteranceId next = say("zwei");
    const auto e = take();
    JAGE_CHECK(e.size() == 3 && is(e[0], EventType::Started, next) && is(e[2], EventType::Finished, next));
    sp::shutdown();
}

JAGE_TEST(speech, a_hold_left_set_ends_at_shutdown_and_the_next_start_takes_its_mail) {
    fresh();
    sp::detail::hold_thread(true);
    sp::shutdown();
    JAGE_CHECK(!sp::detail::thread_running());
    nb::configure({});
    const sp::UtteranceId next = say("zwei");
    const auto e = take();
    JAGE_CHECK(e.size() == 3 && is(e[0], EventType::Started, next) && is(e[2], EventType::Finished, next));
    sp::shutdown();
}

// Apple's events come on the main run loop: only frames that pass it by while somebody waits for an utterance are worth a warning.
JAGE_TEST(speech, a_loop_stands_when_frames_pass_it_by_while_an_utterance_waits) {
    using Watch = sp::detail::LoopWatch;
    using State = Watch::State;
    Watch watch;
    JAGE_CHECK(watch.check(1, 100, 5) == State::Fine);  // nobody spoke
    const std::uint64_t first = watch.begin(100);
    JAGE_CHECK(watch.check(first, 100, 5) == State::Busy && watch.check(first, 101, 5) == State::Busy);
    JAGE_CHECK(watch.check(first, 102, 5) == State::Stands);
    JAGE_CHECK(watch.check(first, 101, Watch::kPatience) == State::Stands);
    // the next utterance of a menu that speaks again and again does not start the wait anew
    const std::uint64_t second = watch.begin(200);
    JAGE_CHECK(watch.check(second, 200, 5) == State::Stands);
    watch.turned(first);
    JAGE_CHECK(watch.check(first, 200, 5) == State::Fine && watch.check(second, 200, 5) == State::Stands);
    watch.turned(second);
    JAGE_CHECK(watch.check(second, 300, 5) == State::Fine);
    const std::uint64_t third = watch.begin(300);
    JAGE_CHECK(watch.check(third, 301, 5) == State::Busy);
    watch.end();  // the run ended or the speech was stopped
    JAGE_CHECK(watch.check(third, 400, 60) == State::Fine);
    Watch tool;  // a process that counts no frames
    JAGE_CHECK(tool.check(tool.begin(0), 0, 5) == State::Stands);
}

#if defined(__APPLE__)
JAGE_TEST(speech, apple_system_prepare_and_warm_run_cleanly) {
    sp::shutdown();
    sp::register_system_backend("", nullptr);
    sp::select(sp::Backend::System);
    if (sp::detail::builtin_backend_name() == "avfoundation") {
        sp::prepare("", "");
        JAGE_CHECK(sp::wait_ready(15.0) == sp::State::Ready);
        const sp::Availability a = sp::availability();
        JAGE_CHECK(a.state == sp::State::Ready && !a.warming && a.backend == "avfoundation");
        sp::shutdown();
    }
    sp::select(sp::Backend::Null);
}
#endif

#if defined(JAGE_TEST_FAKE_SPEECHD)
namespace {

// The speech-dispatcher backend on the stand-in library: the test's side of it, opened beside the backend's own handle.
struct FakeSpeechd {
    jage::platform::Library lib;
    void (*fail_open)(int) = nullptr;
    int (*count)(const char*) = nullptr;
    const char* (*text)(const char*) = nullptr;
    void (*emit)(int, const char*, int) = nullptr;
    FakeSpeechd() {
        std::string error;
        JAGE_CHECK(lib.open(JAGE_TEST_FAKE_SPEECHD, error));
        fail_open = reinterpret_cast<void (*)(int)>(lib.symbol("jage_fake_speechd_fail_open"));
        count = reinterpret_cast<int (*)(const char*)>(lib.symbol("jage_fake_speechd_count"));
        text = reinterpret_cast<const char* (*)(const char*)>(lib.symbol("jage_fake_speechd_text"));
        emit = reinterpret_cast<void (*)(int, const char*, int)>(lib.symbol("jage_fake_speechd_emit"));
        JAGE_CHECK(fail_open != nullptr && count != nullptr && text != nullptr && emit != nullptr);
    }
};

void system_on(const std::string& library) {
    sp::shutdown();
    sp::register_system_backend("", nullptr);
    sp::detail::set_speechd_library(library);
    sp::select(sp::Backend::System);
    sp::prepare();
}

// The events until `id` ends, from the backend's own callback thread or the caller's.
std::vector<sp::Event> until_end(sp::UtteranceId id) {
    std::vector<sp::Event> all;
    for (int round = 0; round < 50; ++round) {
        (void)sp::wait(0.1);
        const std::size_t first = all.size();
        (void)sp::poll(all);
        for (std::size_t i = first; i < all.size(); ++i)
            if (all[i].id == id && (all[i].type == EventType::Finished || all[i].type == EventType::Stopped || all[i].type == EventType::Failed)) return all;
    }
    return all;
}

}  // namespace

JAGE_TEST(speech, linux_without_libspeechd_is_unavailable_with_the_loaders_reason) {
    system_on("/nonexistent/libjage-no-speechd.so.2");
    JAGE_CHECK(sp::wait_ready(5.0) == sp::State::Unavailable);
    const sp::Availability a = sp::availability();
    JAGE_CHECK(a.backend == "speech-dispatcher" && a.reason.starts_with("libspeechd could not be loaded: ") && a.reason.find("libjage-no-speechd.so.2") != std::string::npos);
    sp::Utterance u;
    u.text = "eins";
    JAGE_CHECK(sp::speak(u) == sp::Status::NotAvailable);
    FakeSpeechd fake;
    fake.fail_open(1);
    system_on(JAGE_TEST_FAKE_SPEECHD);
    JAGE_CHECK(sp::wait_ready(5.0) == sp::State::Unavailable && sp::availability().reason == "speech-dispatcher refused the connection: fake: no daemon answers");
    fake.fail_open(0);
    sp::shutdown();
    sp::detail::set_speechd_library({});
    sp::select(sp::Backend::Null);
}

JAGE_TEST(speech, linux_without_libspeechd_warns_when_the_game_asks_for_speech_not_at_start) {
    struct Seen {
        int warnings = 0;
        std::string last;
    } seen;
    sp::shutdown();
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old_sink = jage::core::diagnostic_sink(&old_user);
    jage::core::replace_diagnostic_sink(
        [](const jage::core::Diagnostic& d, void* user) {
            if (d.severity < jage::core::Severity::Warning) return;
            auto* p = static_cast<Seen*>(user);
            ++p->warnings;
            p->last = std::string(d.message);
        },
        &seen);
    system_on("/nonexistent/libjage-no-speechd.so.2");
    JAGE_CHECK(sp::wait_ready(5.0) == sp::State::Unavailable);
    JAGE_CHECK(sp::availability().reason.starts_with("libspeechd could not be loaded: "));
    JAGE_CHECK(seen.warnings == 0);
    sp::Utterance u;
    u.text = "eins";
    JAGE_CHECK(sp::speak(u) == sp::Status::NotAvailable);
    std::vector<sp::Voice> v;
    JAGE_CHECK(sp::voices(v) == sp::Status::NotAvailable);
    JAGE_CHECK(sp::speak(u) == sp::Status::NotAvailable);
    JAGE_CHECK(seen.warnings == 1 && seen.last.starts_with("text-to-speech is unavailable: libspeechd could not be loaded: "));
    jage::core::replace_diagnostic_sink(old_sink, old_user);
    sp::shutdown();
    sp::detail::set_speechd_library({});
    sp::select(sp::Backend::Null);
}

JAGE_TEST(speech, linux_speechd_speaks_ssml_with_marks_and_its_callbacks_become_events) {
    FakeSpeechd fake;
    system_on(JAGE_TEST_FAKE_SPEECHD);
    JAGE_CHECK(sp::wait_ready(5.0) == sp::State::Ready);
    const sp::Availability a = sp::availability();
    JAGE_CHECK(a.backend == "speech-dispatcher" && a.word_events && a.pause == sp::PauseKind::AtWord);
    JAGE_CHECK(fake.count("mode") == 1 && fake.count("data_mode") == 1 && fake.count("notifications") == (1 | 2 | 4 | 8));
    std::vector<sp::Voice> v;
    JAGE_CHECK(sp::voices(v) == sp::Status::Ok && v.size() == 2 && v[0].id == "fake-anna" && v[0].language == "de-DE" && v[1].name == "fake-ben");

    sp::Utterance u;
    u.text = "Grüße <dir> & Welt";
    u.language = "de";
    u.rate = 2.0f;
    u.volume = 0.5f;
    sp::UtteranceId id = 0;
    JAGE_CHECK(sp::speak(u, &id) == sp::Status::Ok);
    sp::detail::wait_until_idle();
    JAGE_CHECK(std::string(fake.text("text")) == "<speak><mark name=\"0\"/>Grüße <mark name=\"1\"/>&lt;dir&gt; <mark name=\"2\"/>&amp; <mark name=\"3\"/>Welt</speak>");
    JAGE_CHECK(std::string(fake.text("voice")) == "fake-anna" && fake.count("rate") == sp::detail::spd_rate(2.0f) && fake.count("volume") == 0 && fake.count("pitch") == 0);
    fake.emit(0, nullptr, 0);
    fake.emit(3, "1", 0);
    fake.emit(3, "spd_internal", 0);
    fake.emit(3, "9", 0);
    fake.emit(3, "3", 0);
    fake.emit(1, nullptr, 1);
    fake.emit(1, nullptr, 0);
    auto e = until_end(id);
    JAGE_CHECK(e.size() == 4 && is(e[0], EventType::Started, id) && is(e[3], EventType::Finished, id));
    JAGE_CHECK(e[1].type == EventType::Word && e[1].offset == 8 && e[1].length == 5 && e[1].offset16 == 6);
    JAGE_CHECK(e[2].type == EventType::Word && e[2].offset == 16 && e[2].length == 4);

    // no voice after one: back to the system's default voice type
    u = {};
    u.text = "eins zwei";
    JAGE_CHECK(sp::speak(u, &id) == sp::Status::Ok);
    sp::detail::wait_until_idle();
    JAGE_CHECK(std::string(fake.text("voice")).empty() && fake.count("voice_type") == 1);
    fake.emit(0, nullptr, 0);
    fake.emit(3, "0", 0);
    const int cancels = fake.count("cancels"), says = fake.count("says");
    JAGE_CHECK(sp::pause() == sp::Status::Ok);
    sp::detail::wait_until_idle();
    JAGE_CHECK(fake.count("cancels") == cancels + 1);
    fake.emit(2, nullptr, 0);
    JAGE_CHECK(sp::resume() == sp::Status::Ok);
    sp::detail::wait_until_idle();
    JAGE_CHECK(fake.count("says") == says + 1 && std::string(fake.text("text")) == "<speak><mark name=\"0\"/>eins <mark name=\"1\"/>zwei</speak>");
    fake.emit(2, nullptr, 1);
    fake.emit(0, nullptr, 0);
    fake.emit(3, "1", 0);
    JAGE_CHECK(sp::stop() == sp::Status::Ok);
    sp::detail::wait_until_idle();
    fake.emit(2, nullptr, 0);
    e = until_end(id);
    JAGE_CHECK(!e.empty() && is(e.back(), EventType::Stopped, id) && fake.count("cancels") == cancels + 2);
    int words = 0;
    for (const sp::Event& x : e) words += x.type == EventType::Word ? 1 : 0;
    JAGE_CHECK(words == 2 && e[e.size() - 2].type == EventType::Word && e[e.size() - 2].offset == 5 && e[e.size() - 2].length == 4);
    int started = 0, stopped = 0, paused = 0, resumed = 0;
    for (const sp::Event& x : e) {
        started += x.type == EventType::Started ? 1 : 0;
        stopped += x.type == EventType::Stopped ? 1 : 0;
        paused += x.type == EventType::Paused ? 1 : 0;
        resumed += x.type == EventType::Resumed ? 1 : 0;
    }
    JAGE_CHECK(started == 1 && stopped == 1 && paused == 1 && resumed == 1);

    // a second end of one utterance and a stale callback are dropped
    fake.emit(1, nullptr, 0);
    sp::detail::wait_until_idle();
    JAGE_CHECK(take().empty() && !sp::speaking());
    const int closes = fake.count("closes");
    sp::shutdown();
    JAGE_CHECK(fake.count("closes") == closes + 1);
    sp::detail::set_speechd_library({});
    sp::select(sp::Backend::Null);
}
#endif

JAGE_TEST(speech_first, nothing_starts_a_thread_before_the_first_use_and_a_build_without_a_backend_starts_none) {
    std::vector<sp::Event> out;
    (void)sp::poll(out);
    (void)sp::flags();
    (void)sp::speaking();
    (void)sp::availability();
    (void)sp::has_voice("de");
    JAGE_CHECK(!sp::detail::thread_running());
    if (sp::detail::builtin_backend_name() == "none") {
        sp::Utterance u;
        u.text = "eins";
        JAGE_CHECK(sp::speak(u) == sp::Status::NotAvailable && !sp::detail::thread_running() && sp::availability().state == sp::State::Unavailable);
    }
    sp::select(sp::Backend::Null);
    JAGE_CHECK(!sp::detail::thread_running());
    (void)say("eins");
    JAGE_CHECK(sp::detail::thread_running() && take().size() == 3);
}
