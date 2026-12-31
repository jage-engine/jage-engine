#pragma once
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/animation/graph.hpp"
#include "jage/editor/session.hpp"

// The small figure that plays what is chosen in the Animation Graph panel (manual 32, "Editor"): a world of its own with one character,
// loaded and drawn on jobs.
namespace jage::editor {

struct MotionSubject {
    int layer = 0;
    int state = -1;                              // of the layer's states; with `into` the one the transition leaves
    std::optional<animation::Transition> into{};
    std::string clip{};                          // an asset id: one take alone, in place of a state
    std::string key{};                           // what it is, by its names
};
// The transition a command names by from=, machine= and index=; false without one.
[[nodiscard]] bool subject_of_transition(const animation::Graph& graph, int layer, std::string_view from, std::string_view machine, int index, MotionSubject& out);

class MotionPreview final : public CommandState {
public:
    bool playing = true;
    double speed = 1;
    float yaw = 0.6f, pitch = 0.14f;

    MotionPreview();
    ~MotionPreview() override;
    // What it plays from now on. `figure`: a model below the assets folder to play it on; empty: the scene's character with this graph,
    // or the model the clips come from.
    void show(Session& s, const animation::Graph& graph, const std::string& path, MotionSubject subject, const std::map<std::string, double>& values, const std::string& figure);
    void advance(Session& s, double dt);         // by dt real seconds, and takes over what the jobs have done
    void seek(double at);
    [[nodiscard]] double time() const noexcept;  // within the length
    [[nodiscard]] double seconds() const noexcept { return seconds_; }  // of the state, or from before the transition to after it
    [[nodiscard]] double blend_from() const noexcept { return blend_from_; }
    [[nodiscard]] double blend_to() const noexcept { return blend_to_; }
    [[nodiscard]] bool ready() const noexcept { return world_ != nullptr; }
    [[nodiscard]] bool runs() const;             // it moves in a panel that is seen
    [[nodiscard]] const std::string& line() const noexcept JAGE_LIFETIMEBOUND { return line_; }     // what stands there without a figure
    [[nodiscard]] const std::string& figure() const noexcept JAGE_LIFETIMEBOUND { return played_on_; }  // the model it is played on
    // The picture: its size in pixels, the count of the ones drawn so far, and the newest one.
    void look(float yaw_to, float pitch_to) noexcept;
    void set_size(std::uint32_t pixels) noexcept;
    [[nodiscard]] std::uint64_t pictures() const noexcept { return pictures_; }
    [[nodiscard]] const std::vector<std::uint8_t>& pixels(std::uint32_t& size) const noexcept JAGE_LIFETIMEBOUND { size = drawn_size_; return drawn_; }
    // Loads and draws at once in place of on jobs, for a command.
    void wait_for_all(bool on) noexcept { waits_ = on; }
    [[nodiscard]] bool waits() const noexcept { return waits_; }
    void catch_up(Session& s);                   // loads and draws what is still under way
    // The states and transition under way, the parameters and the parts at work.
    [[nodiscard]] core::json::Value report() const;

private:
    struct Box;
    struct Loaded;
    void load(Session& s, const std::string& figure);
    void take(Session& s);
    void make_world();
    void refresh();
    void step();
    void draw();
    void play_graph();                           // the graph with nothing but what is shown
    [[nodiscard]] bool rounds() const noexcept;  // it goes on by itself

    animation::Graph graph_, plays_;
    std::string path_, line_, played_on_, figure_;
    MotionSubject subject_;
    std::map<std::string, double> values_;
    std::uint64_t graph_id_ = 0, graph_hash_ = 0, load_key_ = 0;
    std::shared_ptr<Box> box_;
    std::shared_ptr<const Loaded> loaded_;
    std::unique_ptr<ecs::World> world_;
    ecs::Entity root_;
    double time_ = 0, seconds_ = 0, blend_from_ = 0, blend_to_ = 0, lead_ = 0, left_ = 0;
    bool loops_ = false, waits_ = false, moved_ = false, following_ = false;
    int time_parameter_ = -1, go_ = -1;
    float middle_x_ = 0, middle_z_ = 0;
    std::uint32_t size_ = 256, drawn_size_ = 0;
    std::uint64_t pictures_ = 0;
    std::vector<std::uint8_t> drawn_;
    std::chrono::steady_clock::time_point seen_;
};

// The one of the Animation Graph panel; its picture is the image source "motion:figure".
[[nodiscard]] MotionPreview& motion_preview(Session& session);

}  // namespace jage::editor
