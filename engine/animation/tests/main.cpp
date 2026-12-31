#include "jage/scene/components.hpp"
#include "jage/test/test.hpp"

int main(int argc, char** argv) {
    // Transform and LocalToWorld register only where the link keeps the scene's components
    jage::scene::link_builtin_components();
    return jage::test::run(argc, argv);
}
