#pragma once
#include <functional>
#include <map>
#include <numbers>
#include <set>

#include "detail.hpp"
#include "jage/core/detmath.hpp"
#include "jage/roads/line.hpp"
#include "jage/roads/survey.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::survey {
using namespace detail;
namespace dm = core::detmath;

inline XZ operator+(XZ a, XZ b) { return {a.x+b.x,a.z+b.z}; }
inline XZ operator-(XZ a, XZ b) { return {a.x-b.x,a.z-b.z}; }
inline XZ operator*(XZ a, double s) { return {a.x*s,a.z*s}; }
inline double dot(XZ a, XZ b) { return a.x*b.x+a.z*b.z; }
inline double cross(XZ a, XZ b) { return a.x*b.z-a.z*b.x; }
inline XZ left(XZ a) { return {a.z,-a.x}; }
inline double length(XZ a) { return dm::hypot(a.x,a.z); }
inline XZ unit(XZ a) { const double n = length(a); return n > 0 ? a*(1/n) : XZ{}; }
inline double mm(double d) { return std::round(d*1000)/1000; }
inline XZ snap(XZ a) { return {mm(a.x),mm(a.z)}; }
inline Value pair(XZ a) { return Array{mm(a.x),mm(a.z)}; }
inline XZ xz(const Value& v) { return {v.as_array()[0].as_double(),v.as_array()[1].as_double()}; }
inline double angle(XZ d) { return dm::atan2(d.x,d.z)*(180/std::numbers::pi); }
inline XZ direction(double degrees) {
    XZ d;
    dm::sincos(degrees*(std::numbers::pi/180),d.x,d.z);
    return d;
}
inline const Value& field(const Object& o, Text key) {
    for (const auto& [name,v] : o) if (name == key) return v;
    static const Value empty;
    return empty;
}
inline bool bounded(Text s, std::size_t n = 128) {
    return !s.empty() && s.size() <= n && s.find_first_not_of(" \t\r\n") != Text::npos &&
           std::none_of(s.begin(),s.end(),[](char c) { return static_cast<unsigned char>(c) < 32; });
}
inline std::string label(const Value& v) {
    if (v.type() != Type::Int) return v.as_string();
    return v.is_unsigned_int() ? std::to_string(v.as_uint()) : std::to_string(v.as_int());
}
inline bool numeric(const Value& v, double& out, double lo, double hi) {
    if (v.is_number()) out = v.as_double();
    else if (!read_number(v.as_string(),out)) return false;
    return out >= lo && out <= hi;
}
inline bool integer(const Value& v, int& out, int lo, int hi) {
    double n = 0;
    if (!numeric(v,n,lo,hi) || std::floor(n) != n) return false;
    out = static_cast<int>(n);
    return true;
}

struct Frame {
    XZ origin;
    double scale = 1;
    int crs = 0;
};

struct Source {
    std::string name;
    int year = 0, priority = 0;
    Value columns, defaults;
    const Value& attribute(const Value& row, Text key) const {
        const auto* column = columns.find(key);
        if (const auto* v = row.find(column ? Text(column->as_string()) : key); v && !v->is_null() &&
            (!string(*v) || !v->as_string().empty())) return *v;
        return get(defaults,key);
    }
};

struct Feature {
    const Source* source = nullptr;
    Value properties;
    std::vector<XZ> path;
    const Value& attr(Text key) const { return source->attribute(properties,key); }
    std::string id() const { return label(attr("id")); }
    Text role() const { return attr("role").as_string().empty() ? "way" : Text(attr("role").as_string()); }
};

struct Data {
    Frame frame;
    double tolerance = 0.1, join = 0.1;
    std::vector<Source> sources;
    std::vector<Feature> features;
    std::size_t places = 0;
    std::size_t budget = 30000000;
    bool spend(std::size_t cost) {
        if (cost > budget) return false;
        budget -= cost;
        return true;
    }
};

struct Width {
    double from = 0, to = 0, a = 0, b = 0;
    const Source* source = nullptr;
    int year = 0;
    bool measured = false;
    Text stream = {};
    double at(double m) const { return a+(b-a)*std::clamp((m-from)/(to-from),0.,1.); }
};

struct Road {
    const Feature* feature = nullptr;
    Way way;
    Line line;
    int layer = 0;
    std::string structure;
    double half = 0;
    std::vector<Width> sides[2];
    Array conflicts;
    std::map<double,std::string> cuts;
    std::vector<std::pair<double,std::size_t>> parts;
};

struct Network {
    Data data;
    std::map<std::string,Road> roads;
    Document base;
    Array joins;
    Problems& problems;
    explicit Network(Problems& p) : problems(p) {}
    bool fail(Text id, Text message) {
        problems.push_back({std::string(id),"survey",std::string(id)+" "+std::string(message)+"."});
        return false;
    }
};

inline std::string key(const Feature& f) {
    return f.source->name + "/" + f.id();
}
Road* target(Network& net, const Feature& row);
using LoadKind = std::function<bool(const std::string&,Kinds&)>;
bool import_with_kinds(const SurveyInput& input, SurveyResult& out, Problems& problems, const LoadKind& load_kind);
bool widths(Network& net);
bool connect(Network& net, const Document* base, const Document* hand);
bool observations(Network& net, const Document* previous);
std::string stable(Text source, Text id, std::uint32_t part = 0);
bool read_source(Data& data, const Source& source, Text path, Text body, Problems& problems);
bool fit(std::span<const XZ> path, Way& way, Data& data);
}  // namespace jage::roads::survey
JAGE_FP_STRICT_END
