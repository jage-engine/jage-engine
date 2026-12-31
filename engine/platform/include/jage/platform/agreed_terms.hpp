#pragma once
#include <cstdint>
#include <string>
#include <vector>

// The licence texts of Microsoft's files, which a person agrees to once before the engine's first use on Windows (manual 28, "Files by Microsoft").
namespace jage::platform {

enum class TermsAnswer : std::uint8_t {
    None,
    Said,      // the command line printed them and went on
    Accepted,  // Accept in the editor's window
};

struct AgreedText {
    std::string title, file;          // `file` in AgreedTerms::folder
    std::vector<std::string> covers;  // file names, or folders of the engine with a slash at the end
};

struct AgreedTerms {
    std::string folder, hash;  // both empty: this engine asks nobody
    std::vector<AgreedText> texts;
    TermsAnswer answer = TermsAnswer::None;  // this person's, to these very texts
    std::string when;                        // of the answer, as format_utc writes it
};

[[nodiscard]] AgreedTerms agreed_terms();
// Whether this person still has to give `wanted`. One small file read where they did, and none where the build has no such text; `out` is filled only for true.
[[nodiscard]] bool terms_wait(TermsAnswer wanted, AgreedTerms& out);
// False where the person's folder takes no file: the next start asks again.
bool keep_terms_answer(const AgreedTerms& terms, TermsAnswer answer);
// What the command line prints, in English as all it says.
[[nodiscard]] std::string terms_text(const AgreedTerms& terms);
// Prints it on stderr unless this person saw it or accepted, and goes on.
void say_terms();
// "DirectX 12 (D3D12Core.dll)"
[[nodiscard]] std::string shown_title(const AgreedText& text);
// Tests: a folder of texts with its terms.json, for which this process asks as a Windows engine asks for its own; empty takes that back.
void set_terms_folder(std::string folder);

}  // namespace jage::platform
