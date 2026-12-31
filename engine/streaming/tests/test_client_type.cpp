// A type as a library the server profile leaves out declares it: what the server package's rule leaves out (manual 41).
#define JAGE_SCHEMA_CLIENT true
#include "jage/schema/schema.hpp"

struct StreamingTestClientOnly {
    float glow = 1;
};
JAGE_COMPONENT(StreamingTestClientOnly, 1) { b.internal(); JAGE_FIELD(glow); }
