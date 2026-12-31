#include "jage/framework/pause.hpp"
#include "jage/sim/sim.hpp"

namespace jage::framework {

PauseRequests::Token PauseRequests::acquire(std::string_view reason, bool allow_remote) {
    const auto token = next_++;
    requests_.emplace(token, Request{std::string(reason), allow_remote, false});
    return token;
}

bool PauseRequests::release(Token token) { return requests_.erase(token) != 0; }

bool PauseRequests::honoured(Token token) const {
    const auto it = requests_.find(token);
    return it != requests_.end() && it->second.granted;
}

void PauseRequests::apply(jage::sim::Simulation& simulation, bool remote_peers) {
    bool wanted = false;
    for (auto& pair : requests_) {
        auto& request = pair.second;
        request.granted = !remote_peers || request.allow_remote;
        wanted |= request.granted;
    }
    if (wanted && !held_) previous_ = simulation.paused();
    if (wanted || held_) simulation.pause(wanted || previous_);
    held_ = wanted;
}

void PauseRequests::detach(jage::sim::Simulation& simulation) {
    if (held_) simulation.pause(previous_);
    held_ = false;
    for (auto& pair : requests_) pair.second.granted = false;
}

bool PauseRequests::paused_beside(const jage::sim::Simulation& simulation) const { return held_ ? previous_ : simulation.paused(); }

void PauseRequests::pause_beside(jage::sim::Simulation& simulation, bool paused) {
    if (held_) previous_ = paused;
    else simulation.pause(paused);
}

}  // namespace jage::framework
