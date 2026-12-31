#pragma once
#include <cstdint>
#include <memory>

#include "jage/csg/body.hpp"

namespace jage::replication { class Session; }

// Server-authoritative CsgBody replication (manual 34, "Networked games"): the server's operation log travels to every client.
namespace jage::csg {

// One logged operation on the wire: the ghost it carves, never a world-local entity, so a client holds it until the ghost arrives.
struct CsgNetOperation { std::int32_t ghost = 0; std::uint32_t sequence = 0; CsgOp op = CsgOp::Subtract; CsgShape shape{}; CsgPose pose{}; };

// Every Simulation sends or applies the log when its world is a session's: registered sessions (C#, bootstrap, hosting) by themselves,
// an in-process host's (LocalHost) once named here, for as long as the returned pointer lives.
[[nodiscard]] std::shared_ptr<void> install_net(replication::Session& session);
// Whether install_net names a session for the world at this address (only the address is compared; a destroyed world leaves no name).
[[nodiscard]] bool net_installed(const ecs::World* world) noexcept;

}  // namespace jage::csg

JAGE_SCHEMA_TRAITS_NAMED(jage::csg::CsgNetOperation, "CsgNetOperation");
