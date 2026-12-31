#pragma once

#include "jage/platform/process.hpp"

namespace jage::platform {

// Keep UTF-8 argument storage alive until the executable's entry returns.
class EntryArguments {
public:
    EntryArguments(int& argc, char**& argv) {
#if defined(_WIN32)
        pointers_.reserve(words_.size() + 1);
        for (auto& word : words_) pointers_.push_back(word.data());
        pointers_.push_back(nullptr);
        argc = static_cast<int>(words_.size());
        argv = pointers_.data();
#else
        (void)argc;
        (void)argv;
#endif
    }
    EntryArguments(const EntryArguments&) = delete;
    EntryArguments& operator=(const EntryArguments&) = delete;

private:
#if defined(_WIN32)
    std::vector<std::string> words_ = process_arguments();
    std::vector<char*> pointers_;
#endif
};

}  // namespace jage::platform
