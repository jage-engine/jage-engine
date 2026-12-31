#include <string>
#include <string_view>

#include "jage/core/third_party.hpp"
#include "jage/platform/agreed_terms.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
using p::TermsAnswer;

namespace {

// A person's own data folder and a folder of texts that stands for a Windows engine's.
struct Stand {
    explicit Stand(std::string_view person) : dir("agreed-terms") {
        had = p::get_env("JAGE_USER_DATA_DIR", before);
        JAGE_CHECK(p::set_env("JAGE_USER_DATA_DIR", p::join(dir.path(), person)));
        p::set_terms_folder(p::join(dir.path(), "licences"));
    }
    ~Stand() {
        p::set_terms_folder({});
        if (had) (void)p::set_env("JAGE_USER_DATA_DIR", before);
        else (void)p::unset_env("JAGE_USER_DATA_DIR");
    }
    Stand(const Stand&) = delete;
    Stand& operator=(const Stand&) = delete;
    void texts(std::string_view hash) const {
        JAGE_CHECK(p::create_directories(p::join(dir.path(), "licences")));
        JAGE_CHECK(p::write_text(p::join(dir.path(), "licences/terms.json"), "{\"format\": \"jage-terms\", \"hash\": \"" + std::string(hash) +
                                                                                 "\", \"texts\": [{\"title\": \"DirectX 12\", \"file\": \"directx-12.txt\", \"covers\": [\"D3D12Core.dll\"]}]}"));
    }
    p::ScopedTempDir dir;
    std::string before;
    bool had = false;
};

bool waits(TermsAnswer wanted) {
    p::AgreedTerms terms;
    return p::terms_wait(wanted, terms);
}

}  // namespace

JAGE_TEST(agreed_terms, the_same_texts_ask_once_and_other_texts_ask_again) {
    const Stand stand("person");
    JAGE_CHECK(!waits(TermsAnswer::Said) && !waits(TermsAnswer::Accepted));  // no folder of texts: nothing to ask
    stand.texts("one");
    p::AgreedTerms terms;
    JAGE_CHECK(p::terms_wait(TermsAnswer::Said, terms) && terms.hash == "one" && terms.answer == TermsAnswer::None && terms.texts.size() == 1);
    JAGE_CHECK(p::shown_title(terms.texts.at(0)) == "DirectX 12 (D3D12Core.dll)" && p::terms_text(terms).contains(terms.folder));

    // what the command line printed ends its own question and leaves the window's
    JAGE_CHECK(p::keep_terms_answer(terms, TermsAnswer::Said));
    JAGE_CHECK(!waits(TermsAnswer::Said) && waits(TermsAnswer::Accepted));
    JAGE_CHECK(p::terms_wait(TermsAnswer::Accepted, terms) && p::keep_terms_answer(terms, TermsAnswer::Accepted));
    JAGE_CHECK(!waits(TermsAnswer::Said) && !waits(TermsAnswer::Accepted));
    const p::AgreedTerms kept = p::agreed_terms();
    JAGE_CHECK(kept.answer == TermsAnswer::Accepted && kept.when.size() == 20 && kept.when.ends_with("Z"));

    stand.texts("two");
    JAGE_CHECK(waits(TermsAnswer::Said) && waits(TermsAnswer::Accepted) && p::agreed_terms().answer == TermsAnswer::None);
    stand.texts("one");
    JAGE_CHECK(!waits(TermsAnswer::Accepted));

    // a damaged answer is none
    JAGE_CHECK(p::write_text(p::join(p::engine_data_directory(), "terms.json"), "{\"format\": \"jage-te"));
    JAGE_CHECK(waits(TermsAnswer::Said));
}

JAGE_TEST(agreed_terms, a_folder_that_takes_no_file_asks_again_and_blocks_nothing) {
    const Stand stand("person");
    stand.texts("one");
    // a file where the person's folder would lie takes no folder on any system
    JAGE_CHECK(p::write_text(p::join(stand.dir.path(), "person"), "a file"));
    for (int start = 0; start < 2; ++start) {
        p::AgreedTerms terms;
        JAGE_CHECK(p::terms_wait(TermsAnswer::Accepted, terms) && !p::keep_terms_answer(terms, TermsAnswer::Accepted));
    }
}

JAGE_TEST(agreed_terms, a_build_that_holds_no_file_of_microsoft_asks_nobody) {
    if (!jage::core::agreed_terms_hash().empty()) return;  // a Windows build, whose tree has no folder of texts
    const Stand stand("person");
    stand.texts("one");
    p::set_terms_folder({});
    JAGE_CHECK(!waits(TermsAnswer::Said) && !waits(TermsAnswer::Accepted) && p::agreed_terms().texts.empty());
}
