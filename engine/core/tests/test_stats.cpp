#include <cstdint>
#include <limits>
#include <vector>

#include "jage/core/stats.hpp"
#include "jage/test/test.hpp"

namespace core = jage::core;

JAGE_TEST(stats, the_nearest_rank_takes_the_index_max_1_ceil_q_n_less_one) {
    // the values 0 to n - 1 shuffled: the quantile is its own 0-based index into the sorted values
    struct Row { double q; int n; double index; };
    const Row rows[] = {{0.5, 20, 9}, {0.95, 20, 18}, {0.5, 100, 49}, {0.95, 100, 94}, {0.99, 100, 98}, {0.95, 600, 569}, {0.99, 600, 593}};
    for (const Row& r : rows) {
        std::vector<double> v;
        std::vector<std::int64_t> w;
        for (int i = 0; i < r.n; ++i) {
            const int x = (i * 7 + 3) % r.n;  // 7 is prime to 20, 100 and 600
            v.push_back(x);
            w.push_back(x);
        }
        JAGE_CHECK(core::quantile_nearest_rank(v, r.q) == r.index);
        JAGE_CHECK(core::quantile_nearest_rank(w, r.q) == static_cast<std::int64_t>(r.index));
    }
}

JAGE_TEST(stats, equal_values_give_one_value_and_an_empty_span_gives_0) {
    std::vector<double> same(9, 2.5);
    JAGE_CHECK(core::quantile_nearest_rank(same, 0.5) == 2.5 && core::quantile_nearest_rank(same, 0.99) == 2.5);
    std::vector<double> none;
    std::vector<std::int64_t> no_ints;
    JAGE_CHECK(core::quantile_nearest_rank(none, 0.5) == 0.0 && core::quantile_nearest_rank(no_ints, 0.95) == 0);
    std::vector<double> two{1.0, 3.0};
    JAGE_CHECK(core::quantile_nearest_rank(two, 0.0) == 1.0 && core::quantile_nearest_rank(two, std::numeric_limits<double>::quiet_NaN()) == 1.0 && core::quantile_nearest_rank(two, 7.0) == 3.0);
}
