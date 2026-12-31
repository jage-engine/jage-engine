// astcenc from several threads: cmake/JageAstcEncoder.cmake renames the two entry points of astcenc_entry.cpp that write globals.
#include <mutex>

#include "astcenc_internal.h"

extern "C" astcenc_error jage_astcenc_config_init_unlocked(astcenc_profile profile, unsigned int block_x, unsigned int block_y, unsigned int block_z,
                                                           float quality, unsigned int flags, astcenc_config* config);

// the preset table it picks by block size is a function static
extern "C" astcenc_error astcenc_config_init(astcenc_profile profile, unsigned int block_x, unsigned int block_y, unsigned int block_z, float quality,
                                             unsigned int flags, astcenc_config* config) {
    static std::mutex mutex;
    const std::lock_guard lock(mutex);
    return jage_astcenc_config_init_unlocked(profile, block_x, block_y, block_z, quality, flags, config);
}

// every context allocation wrote the sin and cos tables that other threads' compressions read
void jage_astcenc_prepare_angular_tables_once() {
    static const bool filled = (prepare_angular_tables(), true);
    (void)filled;
}
