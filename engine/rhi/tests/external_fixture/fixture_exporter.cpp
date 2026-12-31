// The fixture platform's exporter: registered through the plug-in point, it lays a build out below package/content and packs fixture.pkg.
#include "jage/build/build.hpp"
#include "jage/build/exporter.hpp"
#include "jage/platform/file.hpp"

namespace {

class FixtureJob final : public jage::build::ExportJob {
public:
    std::string layout_folder() const override { return "package/content"; }
    bool earlier_in_layout() const override { return true; }
    void owned(std::set<std::string>& listed) const override { listed.insert("fixture.pkg"); }
    bool package(jage::build::BuildResult& result, std::string& stage, std::string& error) override {
        std::string manifest;
        if (!jage::platform::read_text(jage::platform::join(result.layout, "manifest.json"), manifest)) { error = "the fixture package finds no manifest"; return false; }
        result.app = jage::platform::join(in_.out, "fixture.pkg");
        if (!jage::platform::write_text(result.app, "fixture package of build " + result.build_id + "\n")) { error = "cannot write " + result.app; return false; }
        result.report_lines.push_back("  fixture package " + result.app);
        stage = "package";
        return true;
    }
};

class FixtureExporter final : public jage::build::Exporter {
public:
    std::string_view name() const override { return "fixture"; }
    std::string_view display_name() const override { return "Fixture"; }
    std::string_view family() const override { return "console"; }
    bool server() const override { return false; }

protected:
    std::unique_ptr<jage::build::ExportJob> make_job() const override { return std::make_unique<FixtureJob>(); }
};

const FixtureExporter kFixture;
JAGE_EXPORTER(kFixture);

}  // namespace
