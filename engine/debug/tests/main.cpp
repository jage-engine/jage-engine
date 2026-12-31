#include "jage/test/test.hpp"

#if !defined(_WIN32)
#include <csignal>
#endif

int main(int argc, char** argv) {
#if !defined(_WIN32)
    (void)std::signal(SIGPIPE, SIG_IGN);  // a child that ended early fails a check instead of ending the run
#endif
    return jage::test::run(argc, argv);
}
