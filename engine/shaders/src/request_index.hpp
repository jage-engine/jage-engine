#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>

namespace jage::shaders {
struct CompileRequest;
namespace detail {

struct RequestIndex {
    using Digest = std::array<std::uint8_t, 16>;
    std::map<Digest, std::uint64_t> keys;
    std::set<std::uint64_t> declarations;  // digests of a source with a function name
    std::string error;
    bool lookup(const CompileRequest& req, std::uint64_t& key) const;
    bool declares(const std::string& path, std::string_view entry) const;
    bool undeclared(const std::string& path, std::string_view entry) const;
};

bool collect_entry_names(const CompileRequest& req, std::set<std::string>& names);
void reset_request_index();
std::shared_ptr<const RequestIndex> request_index(const std::string& directory);

}  // namespace detail
}  // namespace jage::shaders
