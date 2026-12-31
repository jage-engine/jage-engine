#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// The Mac's clipboard and front application, for the tests that read them.
namespace jage::editor::tests {
// What the person had copied, put back at the end.
class KeptPasteboard {
public:
    KeptPasteboard();
    ~KeptPasteboard();
    KeptPasteboard(const KeptPasteboard&) = delete;
    KeptPasteboard& operator=(const KeptPasteboard&) = delete;
private:
    struct Items;
    std::unique_ptr<Items> items_;
};
[[nodiscard]] std::vector<std::uint8_t> pasted_png();
[[nodiscard]] bool pasted_image_size(double& width, double& height);  // as another program reads the picture
[[nodiscard]] std::string front_application();
}  // namespace jage::editor::tests
