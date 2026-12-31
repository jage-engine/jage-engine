#pragma once
#include "jage/core/diagnostics.hpp"

namespace jage::telemetry {

class Session {
public:
    // `crash`: a verified server's previous native crash record, sent once as the restart's crash event in place of the marker's notice
    Session(bool server, std::string_view build, std::string_view crash = {}, std::string_view crash_build = {});
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
};

void record(const core::Diagnostic& diagnostic);
void heartbeat();

}  // namespace jage::telemetry
