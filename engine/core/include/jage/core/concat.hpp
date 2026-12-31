#pragma once

// Token pasting after expansion, for names made from __LINE__ (manual 02, "Static registries").
#define JAGE_CONCAT2(a, b) a##b
#define JAGE_CONCAT(a, b) JAGE_CONCAT2(a, b)
