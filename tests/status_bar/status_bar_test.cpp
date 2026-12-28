#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>

#include "ui/status_bar.h"

using namespace std::chrono_literals;

// 50 frames/s from cangen, counted as Trace::end; values worked out by hand.
TEST_CASE("frame rate covers only the measurement's own frames")
{
    StatusBarState status_bar;
    const auto start_time = std::chrono::steady_clock::time_point{} + 100s;

    // Idle with frames already in the trace (earlier measurement, replay): no rate, no base yet.
    StatusBarSample(status_bar, false, 48713, start_time - 5s);
    CHECK(status_bar.rate == 0.0);

    // Start: the first measuring sample re-bases instead of counting the 48713 earlier frames.
    StatusBarSample(status_bar, true, 48713, start_time);
    CHECK(status_bar.rate == 0.0);
    StatusBarSample(status_bar, true, 48738, start_time + 500ms); // less than a second: keep the last rate
    CHECK(status_bar.rate == 0.0);
    StatusBarSample(status_bar, true, 48763, start_time + 1s);
    CHECK(status_bar.rate == doctest::Approx(50.0)); // 50 frames in 1 s
    StatusBarSample(status_bar, true, 48838, start_time + 2500ms);
    CHECK(status_bar.rate == doctest::Approx(50.0)); // 75 frames in 1.5 s

    // Stop: 0 at once, not the last rate for up to a second.
    StatusBarSample(status_bar, false, 48850, start_time + 2700ms);
    CHECK(status_bar.rate == 0.0);

    // Frames appended while idle (replay) do not count towards the next measurement.
    StatusBarSample(status_bar, false, 60000, start_time + 9s);
    StatusBarSample(status_bar, true, 60000, start_time + 10s);
    StatusBarSample(status_bar, true, 60100, start_time + 12s);
    CHECK(status_bar.rate == doctest::Approx(50.0)); // 100 frames in 2 s
}

TEST_CASE("a notice survives the frame rate sampling")
{
    StatusBarState status_bar;
    StatusBarNotice(status_bar, "x.blf changed on disk: reloaded");
    StatusBarSample(status_bar, false, 0, std::chrono::steady_clock::now());
    StatusBarSample(status_bar, true, 10, std::chrono::steady_clock::now() + std::chrono::seconds(2));
    CHECK(status_bar.notice == "x.blf changed on disk: reloaded");
    CHECK(status_bar.notice_until > std::chrono::steady_clock::now());
}
