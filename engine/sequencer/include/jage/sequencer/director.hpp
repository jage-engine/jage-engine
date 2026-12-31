#pragma once
#include "jage/schema/schema.hpp"
#include "jage/sequencer/document.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::sequencer {

enum class Clock : std::uint8_t { Presentation, Simulation };
enum class Wrap : std::uint8_t { Once, Loop, Hold };

struct SequenceBinding {
    schema::StringId name{};
    schema::EntityRef entity{};
};

struct SequenceDirector {
    SequenceRef sequence{};
    schema::Buffer<SequenceBinding> bindings{};
    bool play_on_start = false;
    Clock clock = Clock::Presentation;
    Wrap wrap = Wrap::Once;
    double rate = 1;
};

}  // namespace jage::sequencer

JAGE_SCHEMA_TRAITS_NAMED(jage::sequencer::SequenceBinding, "SequenceBinding");
JAGE_SCHEMA_TRAITS_NAMED(jage::sequencer::SequenceDirector, "SequenceDirector");
JAGE_FP_STRICT_END
