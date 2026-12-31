#include <cstddef>
#include <vector>

int stl_element_cxx14(const std::vector<int>& from, std::size_t at);

int stl_element_cxx14(const std::vector<int>& from, std::size_t at) { return from[at]; }
