#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <vector>

#include "core/stats.h"

// Hand-computed values.
TEST_CASE("odd count: middle element")
{
    std::vector<double> samples{9.0, 1.0, 5.0, 3.0, 7.0};
    const Stats stats = StatsOf(samples);
    CHECK(stats.min == 1.0);
    CHECK(stats.max == 9.0);
    CHECK(stats.mean == doctest::Approx(5.0));
    CHECK(stats.median == 5.0);
    CHECK(stats.stddev == doctest::Approx(2.8284271)); // sqrt((16 + 16 + 0 + 4 + 4) / 5)
    std::vector<double> flat{2.0, 2.0, 2.0};
    CHECK(StatsOf(flat).stddev == 0.0);
}

TEST_CASE("even count: mean of the two middle elements")
{
    std::vector<double> samples{10.0, 2.0, 4.0, 100.0};
    const Stats stats = StatsOf(samples);
    CHECK(stats.median == doctest::Approx(7.0));
    CHECK(stats.mean == doctest::Approx(29.0));
    std::vector<double> two{1.0, 2.0};
    CHECK(StatsOf(two).median == doctest::Approx(1.5));
    std::vector<double> one{4.5};
    CHECK(StatsOf(one).median == 4.5);
    CHECK(StatsOf({}).median == 0.0);
}
