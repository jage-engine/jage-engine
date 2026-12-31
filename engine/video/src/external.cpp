#include "jage/video/video.hpp"

namespace jage::video {
namespace { Factory external = nullptr; }
void register_decoder(Factory decoder) { external = decoder; }
std::unique_ptr<Decoder> platform_decoder() { return external ? external() : nullptr; }
}
