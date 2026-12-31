#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace jage::sim { class Simulation; }

namespace jage::framework {

class PauseRequests {
public:
    using Token = std::uint64_t;
    Token acquire(std::string_view reason, bool allow_remote = false);
    bool release(Token token);
    void apply(jage::sim::Simulation& simulation, bool remote_peers);
    void detach(jage::sim::Simulation& simulation);
    // The pause beside the requests: what the simulation goes back to when none is left.
    [[nodiscard]] bool paused_beside(const jage::sim::Simulation& simulation) const;
    void pause_beside(jage::sim::Simulation& simulation, bool paused);
    [[nodiscard]] bool honoured() const { return held_; }
    [[nodiscard]] bool honoured(Token token) const;
    [[nodiscard]] std::size_t depth() const { return requests_.size(); }
private:
    struct Request { std::string reason; bool allow_remote; bool granted; };
    std::map<Token, Request> requests_;
    Token next_ = 1;
    bool held_ = false, previous_ = false;
};

}  // namespace jage::framework
