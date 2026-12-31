#include "jage/assets/read_marks.hpp"

#include <algorithm>
#include <memory>

#include "jage/platform/time.hpp"

namespace jage::assets {

ReadMarks::ReadMarks() : seen_ns_(platform::wall_ns()) {}

void ReadMarks::add(std::string path) {
    platform::FileIdentity id;
    whole_ = whole_ && platform::file_identity(path, id) && platform::on_local_volume(path);
    files_.emplace_back(std::move(path), id);
}

bool ReadMarks::hold() const {
    return whole_ && std::ranges::all_of(files_, [this](const auto& f) {
        platform::FileIdentity now;
        return platform::file_identity(f.first, now) && now == f.second && platform::read_holds(now, seen_ns_);
    });
}

std::string import_mark(const Database& db, AssetId id) {
    const AssetId named = db.resolve_id(id);
    std::shared_ptr<const AssetRecord> r = db.find(named);
    if (r == nullptr) r = db.find_subasset_owner(named);
    return r == nullptr || !r->imported || r->in_flight ? std::string() : r->path + "\n" + r->content_hash.hex() + "\n" + r->intermediate_dir;
}

}  // namespace jage::assets
