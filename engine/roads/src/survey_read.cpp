#include "survey_data.hpp"

#include "jage/core/diagnostics.hpp"

namespace jage::roads::survey {
namespace {
struct Reader {
    Data& data;
    const Source& source;
    Text path;
    Problems& problems;
    std::size_t row = 0;

    bool fail(Text reason) const {
        const auto id = std::string(path);
        problems.push_back({id,"lines",id + " at record " + std::to_string(row) + " " + std::string(reason) + "."});
        return false;
    }

    bool add(Feature& f, XZ p) {
        const Frame& frame = data.frame;
        if (frame.crs) p = {(p.x-frame.origin.x)*frame.scale,(frame.origin.z-p.z)*frame.scale};
        if (!(std::abs(p.x) <= 1e8 && std::abs(p.z) <= 1e8) || ++data.places > 200000 || f.path.size() >= 65536)
            return fail("exceeds coordinate or point limits");
        p = snap(p);
        if (!f.path.empty() && length(p-f.path.back()) == 0) return fail("repeats a position");
        f.path.push_back(p);
        return true;
    }

    bool save(Feature f) {
        if (data.features.size() >= 65536 || !one(f.role(),{"way","kerb","width","thing","corner","check"}))
            return fail("exceeds the feature limit or has an unknown role");
        if (!f.attr("role").is_null() && !string(f.attr("role"))) return fail("needs a text role");
        if (one(f.role(),{"way","thing"}) && !bounded(f.id())) return fail("needs a stable id");
        if (one(f.role(),{"way","kerb","corner"}) && f.path.size() < 2) return fail("needs a line");
        if (f.role() == "thing" && f.path.empty()) return fail("needs a position or polygon");
        data.features.push_back(std::move(f));
        return true;
    }

    bool geo(Text body) {
        Value root;
        ParseError error;
        if (std::count(body.begin(),body.end(),',') > 400000 || !parse(body,root,error) ||
            str(root,"type") != "FeatureCollection" || !array(get(root,"features")))
            return fail("needs a GeoJSON FeatureCollection");
        if (const auto* crs = root.find("crs")) {
            const Text name = str(get(*crs,"properties"),"name");
            int code = 0;
            if (!name.contains("EPSG") || !integer(name.substr(name.rfind(':')+1),code,1,1000000) || code != data.frame.crs)
                return fail("does not match the survey projection");
        }
        for (auto& item : root.find("features")->as_array()) {
            ++row;
            const auto& g = get(item,"geometry");
            const auto& type = str(g,"type");
            const auto& c = get(g,"coordinates");
            if (str(item,"type") != "Feature" || !object(get(item,"properties")) || !array(c)) return fail("needs a feature");
            Feature f{&source,std::move(*item.find("properties")),{}};
            const auto& attributes = f.properties.as_object();
            if (attributes.size() > 64) return fail("has more than 64 attributes");
            for (const auto& [key,v] : attributes)
                if (!bounded(key,128) || &v != f.properties.find(key)) return fail("needs distinct attribute names");
            if (item.find("id") && !f.properties.find("id")) f.properties.set("id",get(item,"id"));
            const auto point = [&](const Value& v) {
                const auto& a = v.as_array();
                if (a.size() < 2 || a.size() > 3 || !std::all_of(a.begin(),a.end(),[](const Value& x){ return number(x); }))
                    return fail("needs a coordinate pair");
                return add(f,xz(v));
            };
            if (type == "Point") {
                if (!point(c)) return false;
            } else {
                const bool polygon = type == "Polygon";
                if (polygon && (c.as_array().size() != 1 || f.role() != "thing")) return fail("needs one outline");
                if (!polygon && type != "LineString") return fail("needs Point, LineString or Polygon geometry");
                for (const auto& v : (polygon ? c.as_array().front() : c).as_array()) if (!point(v)) return false;
                if (polygon && (f.path.size() < 4 || length(f.path.front()-f.path.back()) != 0)) return fail("needs a closed outline");
            }
            if (!save(std::move(f))) return false;
        }
        return true;
    }

    static Text line(Text& body) {
        Text s = body.substr(0,body.find('\n'));
        body.remove_prefix(std::min(s.size()+1,body.size()));
        if (s.ends_with('\r')) s.remove_suffix(1);
        return s;
    }

    static bool cells(Text s, std::vector<std::string>& values) {
        for (;;) {
            if (values.size() == 64) return false;
            auto& cell = values.emplace_back();
            if (s.starts_with('"')) {
                s.remove_prefix(1);
                for (;;) {
                    const auto end = s.find('"');
                    if (end == Text::npos) return false;
                    cell += s.substr(0,end);
                    s.remove_prefix(end+1);
                    if (!s.starts_with('"')) break;
                    cell += '"';
                    s.remove_prefix(1);
                }
            } else {
                cell = s.substr(0,s.find(','));
                if (cell.contains('"')) return false;
                s.remove_prefix(cell.size());
            }
            if (s.empty()) return true;
            if (!s.starts_with(',')) return false;
            s.remove_prefix(1);
        }
    }

    bool csv(Text body) {
        std::vector<std::string> keys;
        if (!cells(line(body),keys) || std::set<std::string>(keys.begin(),keys.end()).size() != keys.size() ||
            !std::all_of(keys.begin(),keys.end(),[](Text s){ return bounded(s,64); })) return fail("needs distinct column names");
        Feature pending;
        while (!body.empty()) {
            ++row;
            const auto record = line(body);
            if (record.empty()) continue;
            std::vector<std::string> values;
            if (!cells(record,values) || values.size() != keys.size()) return fail("does not match the header");
            Object fields;
            for (std::size_t i = 0; i < keys.size(); ++i)
                if (!values[i].empty()) fields.emplace_back(keys[i],std::move(values[i]));
            Feature f{&source,std::move(fields),{}};
            const bool grouped = one(f.role(),{"way","kerb","corner"});
            if (pending.source && (!grouped || pending.role() != f.role() || pending.id() != f.id())) {
                if (!save(std::move(pending))) return false;
                pending = {};
            }
            if (f.role() != "width" && (f.role() != "check" || !f.attr("x").is_null())) {
                XZ p;
                if (!numeric(f.attr("x"),p.x,-1e8,1e8) || !numeric(f.attr("z"),p.z,-1e8,1e8))
                    return fail("needs x and z coordinates");
                if (grouped && !pending.source) pending = std::move(f);
                if (!add(grouped ? pending : f,p)) return false;
            }
            if (!grouped && !save(std::move(f))) return false;
        }
        return !pending.source || save(std::move(pending));
    }

    bool dxf(Text body) {
        Feature f;
        bool entities = false, section = false, finished = false, want_z = false;
        std::string type;
        double x = 0;
        int count = 0;
        const auto finish = [&]() {
            if (!f.source) return true;
            if (want_z || (type == "LINE" ? f.path.size() != 2 : count < 2 || static_cast<std::size_t>(count) != f.path.size()))
                return fail("has incomplete vertices");
            if (!save(std::move(f))) return false;
            f = {};
            return true;
        };
        const auto trim = [](Text s) {
            while (s.starts_with(' ') || s.starts_with('\t')) s.remove_prefix(1);
            while (s.ends_with(' ') || s.ends_with('\t')) s.remove_suffix(1);
            return s;
        };
        while (!body.empty()) {
            ++row;
            const Text code = trim(line(body));
            if (body.empty() || finished) return fail("needs code and value pairs");
            const Text v = trim(line(body));
            if (code == "0") {
                if (!finish()) return false;
                if (v == "EOF") { if (entities) return fail("needs ENDSEC"); finished = true; }
                else if (v == "SECTION") section = true;
                else if (v == "ENDSEC") entities = false;
                else if (entities) {
                    if (!one(v,{"LINE","LWPOLYLINE"})) return fail("needs straight DXF lines or polylines");
                    type = v;
                    count = 0;
                    f = Feature{&source,Object{},{}};
                }
            } else if (section) {
                if (code != "2") return fail("needs a section name");
                entities = v == "ENTITIES";
                section = false;
            } else if (f.source) {
                if (code == "5" || code == "8") f.properties.set(code == "5" ? "id" : "layerName",v);
                else if (type == "LWPOLYLINE" && code == "70") {
                    int flags = 0;
                    if (!integer(v,flags,0,65535) || (flags & 1) != 0) return fail("needs an open polyline");
                } else if (code == "90") {
                    if (!integer(v,count,2,65536)) return fail("has an invalid vertex count");
                } else if (code == "10" || code == "11") {
                    if (want_z || !read_number(v,x) || (type == "LINE" && (code == "10") != f.path.empty()))
                        return fail("has an invalid first coordinate");
                    want_z = true;
                } else if (code == "20" || code == "21") {
                    double z = 0;
                    if (!want_z || !read_number(v,z) || (type == "LINE" && (code == "20") != f.path.empty()))
                        return fail("has an invalid second coordinate");
                    if (!add(f,{x,z})) return false;
                    want_z = false;
                } else if (code == "42") {
                    double bulge = 0;
                    if (!read_number(v,bulge) || bulge != 0) return fail("needs straight polyline segments");
                }
            }
        }
        return finished || fail("needs EOF");
    }
};
}  // namespace

bool read_source(Data& data, const Source& source, Text path, Text body, Problems& problems) {
    Reader reader{data,source,path,problems};
    if (body.size() > max_bytes || body.contains('\0') || !core::valid_utf8(body)) return reader.fail("needs bounded UTF-8");
    if (body.starts_with("\xef\xbb\xbf")) body.remove_prefix(3);
    const auto before = data.features.size();
    if (path.ends_with(".csv")) { if (!reader.csv(body)) return false; }
    else if (path.ends_with(".dxf")) { if (!reader.dxf(body)) return false; }
    else if (path.ends_with(".geojson") || path.ends_with(".json")) { if (!reader.geo(body)) return false; }
    else return reader.fail("needs .geojson, .dxf or .csv");
    return data.features.size() != before || reader.fail("holds no features");
}
}  // namespace jage::roads::survey
