// Mesh queries and probes request cells with JAGE_TERRAIN_SAMPLE_CELLS; terrain stages use JAGE_TERRAIN_CELLS.
#if defined(JAGE_TERRAIN_CELLS) || (defined(JAGE_TERRAIN_SAMPLE_CELLS) && !JAGE_PROFILE_LOW && !defined(JAGE_TERRAIN_NO_MASKS))
#define JAGE_TERRAIN_HAS_CELLS 1
#endif
