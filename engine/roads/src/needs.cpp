#include "jage/roads/needs.hpp"

using RoadNeeds = jage::roads::RoadNeeds;
using RoadAnswer = jage::roads::RoadAnswer;

JAGE_ENUM(RoadAnswer, {"Auto",0}, {"Round",1}, {"Island",2}, {"Split",3}, {"Narrow",4}, {"StepBack",5}, {"Stand",6});

JAGE_COMPONENT_IMPL(RoadNeeds, 1) {
    b.doc("Space reserved by a tagged object in a road network (manual 60)");
    JAGE_FIELD(tag).doc("The tag of the matching thing in the network");
    JAGE_FIELD(clear).range(0,10000).doc("Clear space around the object in metres");
    JAGE_FIELD(lane).range(0.001,10000).doc("Minimum usable lane width in metres");
    JAGE_FIELD(answer).doc("How the road passes the object");
}
