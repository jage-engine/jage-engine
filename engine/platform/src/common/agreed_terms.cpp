#include "jage/platform/agreed_terms.hpp"

#include <cstdio>
#include <span>
#include <string_view>
#include <utility>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/third_party.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {
namespace {

using core::json::Object;
using core::json::Value;

constexpr std::string_view kAnswerFormat = "jage-terms-answer";
constexpr std::string_view kWindow = "window", kCommandLine = "command line";

std::string answer_file() { return join(engine_data_directory(), "terms.json"); }

bool read_object(std::string_view file, Value& out) {
    std::string text;
    core::json::ParseError error;
    return read_text(file, text) && core::json::parse(text, out, error) && out.type() == core::json::Type::Object;
}

std::string member(const Value& object, std::string_view name) {
    const Value* v = object.find(name);
    return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
}

std::string& stand_in() {
    static std::string folder;
    return folder;
}

// False without the texts: no build tree has them, so nobody is asked there.
bool read_index(const std::string& folder, AgreedTerms& out) {
    Value index;
    if (!read_object(join(folder, "terms.json"), index) || member(index, "format") != "jage-terms") return false;
    const Value* texts = index.find("texts");
    if (texts == nullptr || texts->type() != core::json::Type::Array) return false;
    out.hash = member(index, "hash");
    out.folder = folder;
    for (const Value& t : texts->as_array()) {
        if (t.type() != core::json::Type::Object) return false;
        AgreedText text{member(t, "title"), member(t, "file"), {}};
        if (const Value* covers = t.find("covers"); covers != nullptr && covers->type() == core::json::Type::Array)
            for (const Value& c : covers->as_array()) if (c.type() == core::json::Type::String) text.covers.push_back(c.as_string());
        out.texts.push_back(std::move(text));
    }
    return !out.hash.empty() && !out.texts.empty();
}

void read_answer(std::string_view hash, TermsAnswer& answer, std::string& when) {
    answer = TermsAnswer::None;
    Value kept;
    if (hash.empty() || !read_object(answer_file(), kept) || member(kept, "format") != kAnswerFormat || member(kept, "hash") != hash) return;
    const std::string by = member(kept, "by");
    if (by == kWindow) answer = TermsAnswer::Accepted;
    else if (by == kCommandLine) answer = TermsAnswer::Said;
    if (answer != TermsAnswer::None) when = member(kept, "when");
}

int cmd_licences(std::span<const std::string_view> args) {
    bool json = false;
    for (const std::string_view a : args) {
        if (a == "--json") json = true;
        else { core::emit(core::Severity::Error, "platform", "jage licences takes --json, not " + std::string(a)); return 2; }
    }
    const AgreedTerms terms = agreed_terms();
    if (json) {
        core::json::Array texts;
        for (const AgreedText& t : terms.texts) {
            core::json::Array covers;
            for (const std::string& c : t.covers) covers.emplace_back(c);
            texts.emplace_back(Object{{"title", Value(t.title)}, {"path", Value(join(terms.folder, t.file))}, {"covers", Value(std::move(covers))}});
        }
        Value answer;
        if (terms.answer != TermsAnswer::None) answer = Value(Object{{"when", Value(terms.when)}, {"by", Value(terms.answer == TermsAnswer::Accepted ? kWindow : kCommandLine)}});
        std::printf("%s", core::json::write(Value(Object{{"texts", Value(std::move(texts))}, {"accepted", std::move(answer)}})).c_str());
        return 0;
    }
    if (terms.texts.empty()) {
        std::printf("this engine has no licence text to agree to; jage notices prints the licences of the software in it\n");
        return 0;
    }
    std::printf("Microsoft's licence texts in this engine:\n");
    for (const AgreedText& t : terms.texts) std::printf("  %s: %s\n", shown_title(t).c_str(), join(terms.folder, t.file).c_str());
    if (terms.answer == TermsAnswer::Accepted) std::printf("accepted in the editor's window on %s\n", terms.when.c_str());
    else if (terms.answer == TermsAnswer::Said) std::printf("accepted by going on in the command line on %s\n", terms.when.c_str());
    else std::printf("not accepted yet\n");
    return 0;
}

}  // namespace

void set_terms_folder(std::string folder) { stand_in() = std::move(folder); }

AgreedTerms agreed_terms() {
    AgreedTerms out;
    if (stand_in().empty() && core::agreed_terms_hash().empty()) return out;
    if (!read_index(stand_in().empty() ? normalize(join(executable_directory(), "../share/jage/licences")) : stand_in(), out)) return {};
    read_answer(out.hash, out.answer, out.when);
    return out;
}

bool terms_wait(TermsAnswer wanted, AgreedTerms& out) {
    if (stand_in().empty()) {
        const std::string_view hash = core::agreed_terms_hash();
        TermsAnswer answer = TermsAnswer::None;
        std::string when;
        read_answer(hash, answer, when);
        if (hash.empty() || answer >= wanted) return false;
    }
    AgreedTerms terms = agreed_terms();
    if (terms.hash.empty() || terms.answer >= wanted) return false;
    out = std::move(terms);
    return true;
}

bool keep_terms_answer(const AgreedTerms& terms, TermsAnswer answer) {
    if (terms.hash.empty() || answer == TermsAnswer::None) return false;
    char when[21];
    format_utc(wall_ns(), when);
    const std::string file = answer_file();
    return make_folder_of(file) &&
           write_text(file, core::json::write(Value(Object{{"format", Value(kAnswerFormat)}, {"hash", Value(terms.hash)}, {"when", Value(when)},
                                                                     {"by", Value(answer == TermsAnswer::Accepted ? kWindow : kCommandLine)}})));
}

std::string shown_title(const AgreedText& text) {
    std::string files;
    for (const std::string& c : text.covers) files += (files.empty() ? "" : ", ") + c;
    return text.title + " (" + files + ")";
}

std::string terms_text(const AgreedTerms& terms) {
    return "The Windows version of JAGE contains files by Microsoft. Microsoft's licence terms apply to them. In short:\n"
           "  1. Use these files only on Windows, and only with JAGE or a game made with it.\n"
           "  2. Do not pass them on by themselves.\n"
           "  3. Do not remove Microsoft's notices.\n"
           "  4. Do not take the files apart unless the law allows it.\n"
           "  5. Do not use them for anything illegal, and keep to the export rules.\n"
           "Microsoft gives no warranty and no support for these files and is liable only as far as the licence texts say.\n"
           "According to these texts the files may send data about you and their use to Microsoft. More about this: https://aka.ms/privacy\n"
           "By going on you agree to these texts, also for the benefit of Microsoft. The English version applies.\n"
           "The full texts are in " + terms.folder + "; jage licences lists them. JAGE says this once.\n\n";
}

void say_terms() {
    AgreedTerms terms;
    if (!terms_wait(TermsAnswer::Said, terms)) return;
    const std::string text = terms_text(terms);
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fflush(stderr);
    (void)keep_terms_answer(terms, TermsAnswer::Said);
}

}  // namespace jage::platform

JAGE_COMMAND("licences", "platform", "list Microsoft's licence texts of a Windows engine and say whether and when they were accepted (jage notices prints the licences of all the software in it)", "[--json]",
             &jage::platform::cmd_licences, None, {.flags = "json"});
