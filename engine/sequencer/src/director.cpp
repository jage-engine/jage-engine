#include "jage/sequencer/director.hpp"

using SequenceClock = jage::sequencer::Clock;
using SequenceWrap = jage::sequencer::Wrap;
using SequenceBinding = jage::sequencer::SequenceBinding;
using SequenceDirector = jage::sequencer::SequenceDirector;

JAGE_ENUM(SequenceClock, {"Presentation", 0}, {"Simulation", 1});
JAGE_ENUM(SequenceWrap, {"Once", 0}, {"Loop", 1}, {"Hold", 2});

JAGE_SCHEMA_IMPL(SequenceBinding, 1, false) {
    JAGE_FIELD(name).doc("binding name in the sequence document");
    JAGE_FIELD(entity).doc("scene entity supplying this binding");
}

JAGE_SCHEMA_IMPL(SequenceDirector, 1, true) {
    JAGE_FIELD(sequence).doc("sequence document to play");
    JAGE_FIELD(bindings).doc("named scene references resolved when play begins");
    JAGE_FIELD(play_on_start).doc("start once when the director becomes active");
    JAGE_FIELD(clock).doc("advance on presented frames or fixed steps");
    JAGE_FIELD(wrap).doc("finish, restart or hold at the end");
    JAGE_FIELD(rate).doc("signed playback speed");
}
