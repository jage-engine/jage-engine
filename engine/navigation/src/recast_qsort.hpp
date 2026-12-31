// Force-included into RecastContour.cpp and DetourNavMeshBuilder.cpp: their qsort calls reach a stable sort (manual 47).
#pragma once
#include <stdlib.h>
#include <cstdlib>
void jage_recast_qsort(void* base, size_t count, size_t size, int (*compare)(const void*, const void*));
#define qsort jage_recast_qsort
