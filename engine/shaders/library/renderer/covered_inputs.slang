// Included, never imported. A pass of several samples a pixel reads its inputs inside the part the triangle covers (manual 07).
#ifdef JAGE_COVERED_INPUTS
#define COVERED_INPUT centroid
#define IF_COVERED(text) text
#define WORLD_CENTRE world_centre
#define COVERED_POSITION covered_position
#define FINITE_SAMPLE(light) finite_sample(light_within(light, kMostLight))
#else
#define COVERED_INPUT
#define IF_COVERED(text)
#define WORLD_CENTRE world_position
#define COVERED_POSITION world_position
#define FINITE_SAMPLE(light) light_within(light, kMostLight)
#endif
