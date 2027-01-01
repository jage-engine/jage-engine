#pragma once
#include "detail.hpp"
#include "jage/roads/railway.hpp"
#include <memory>
#include <mutex>
#include <charconv>
#include <type_traits>
#include "jage/scripting/text_output.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::detail {
struct RailFields {
    Text text;
    template<class T> bool take(T& value, char delimiter) {
        const auto n = text.find(delimiter);
        if (n == Text::npos) return false;
        const auto token = text.substr(0,n);
        if constexpr (std::is_same_v<T,double>) {
            if (!core::json::read_number(token,value)) return false;
        } else {
            const auto result = std::from_chars(token.data(),token.data()+token.size(),value);
            if (result.ec != std::errc{} || result.ptr != token.data()+token.size()) return false;
        }
        text.remove_prefix(n+1);
        return true;
    }
};
struct RailControls {
    struct Blade {
        double start, initial;
        bool target;
        double at(double seconds) const {
            return std::clamp(initial+(target ? 1 : -1)*std::max(0.,seconds-start)/0.8,0.,1.);
        }
    };
    std::vector<Blade> blades;
    std::vector<double> closures;
};

struct Departure {
    mutable std::mutex mutex;
    mutable std::shared_ptr<const RailControls> settings;
    std::shared_ptr<const RailControls> controls() const {
        std::lock_guard lock(mutex);
        return settings;
    }
    Railway railway;
    std::vector<RailRoute> routes;
    Document network;
    std::vector<Kind> kinds;
    std::string layout;
    double ground = 0;
};
std::shared_ptr<const Departure> rail_departure(std::uint64_t id);
Value rail_control(std::uint64_t id, Text way, Text field, bool on, double seconds, Problems& problems);
Value rail_report(const Document& d, Kinds kinds, Problems& problems, double ground, double seconds, bool keep);
std::uint32_t rail_sample(scripting::TextOutput out, Text request);
bool rail_release(std::uint64_t id);
}  // namespace jage::roads::detail
JAGE_FP_STRICT_END
