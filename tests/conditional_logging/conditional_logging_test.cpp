// ui/conditional_logging: operators, AND/OR evaluation, and the CSV written from decoded
// frames (header, 5 s pre-buffer, falling edge closes, stale values, setup changes).

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include <unistd.h>

#include "core/setup.h"
#include "db/dbc/dbc_parser.h"
#include "ui/conditional_logging.h"

namespace
{

constexpr const char* kDbc = R"(VERSION "1"

NS_:

BS_:

BU_: ECU

BO_ 256 Msg1: 8 ECU
 SG_ Speed : 0|16@1+ (0.1,0) [0|6553.5] "km/h" Vector__XXX
 SG_ Temp : 16|8@1+ (1,-40) [-40|215] "degC" Vector__XXX
)";

Setup MakeSetup()
{
    auto db = std::make_shared<CanDb>();
    REQUIRE(DbcParse(kDbc, *db));
    Setup setup;
    setup.networks.push_back({.name = "Net", .can_dbs = {db}});
    SetupRebuildCache(setup);
    return setup;
}

const CanDbSignal* Signal(const Setup& setup, const char* name)
{
    CanDbMessage& msg = setup.networks[0].can_dbs[0]->messages.at(256);
    return CanDbFindSignal(msg, name);
}

BusMessage Frame(double speed, double seconds)
{
    BusMessage m{.id = 0x100, .ts_ns = static_cast<int64_t>(seconds * 1e9)};
    SetLength(m, 8);
    const auto raw = static_cast<uint16_t>(speed / 0.1 + 0.5);
    m.data[0] = static_cast<uint8_t>(raw);
    m.data[1] = static_cast<uint8_t>(raw >> 8);
    m.data[2] = 65; // Temp = 25
    return m;
}

std::string ReadFile(const std::filesystem::path& p)
{
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("condition_holds: every operator")
{
    CHECK(ConditionHolds(ConditionOp::kGreater, 2, 1));
    CHECK_FALSE(ConditionHolds(ConditionOp::kGreater, 1, 1));
    CHECK(ConditionHolds(ConditionOp::kLess, 0, 1));
    CHECK(ConditionHolds(ConditionOp::kEqual, 1, 1));
    CHECK(ConditionHolds(ConditionOp::kGreaterEqual, 1, 1));
    CHECK(ConditionHolds(ConditionOp::kLessEqual, 1, 1));
    CHECK_FALSE(ConditionHolds(ConditionOp::kLessEqual, 2, 1));
    CHECK(ConditionHolds(ConditionOp::kNotEqual, 2, 1));
    CHECK_FALSE(ConditionHolds(ConditionOp::kNotEqual, 1, 1));
}

TEST_CASE("state: off when disabled, armed while waiting, triggered while the conditions hold")
{
    const Setup setup = MakeSetup();
    ConditionalLogging cl;
    CHECK(ConditionalLoggingState(cl) == TriggerState::kOff);
    CHECK(std::string(TriggerStateLabel(TriggerState::kOff)).empty());
    ConditionalLoggingConfig cfg{.enabled = true};
    cfg.conditions.push_back({.signal = Signal(setup, "Speed"), .op = ConditionOp::kGreater, .threshold = 50.0});
    ConditionalLoggingApply(cl, cfg);
    CHECK(ConditionalLoggingState(cl) == TriggerState::kArmed);
    CHECK(TriggerStateLabel(TriggerState::kArmed) == std::string("Armed: waiting for trigger"));
    const auto now = std::chrono::steady_clock::now();
    ConditionalLoggingProcess(cl, setup, Frame(60.0, 1.0), now);
    CHECK(ConditionalLoggingState(cl) == TriggerState::kTriggered);
    CHECK(TriggerStateLabel(TriggerState::kTriggered) == std::string("Triggered: logging"));
    ConditionalLoggingProcess(cl, setup, Frame(10.0, 2.0), now);
    CHECK(ConditionalLoggingState(cl) == TriggerState::kArmed);
}

TEST_CASE("conditions_met: AND needs every value, OR any; no conditions never")
{
    const Setup setup = MakeSetup();
    const CanDbSignal* speed = Signal(setup, "Speed");
    const CanDbSignal* temp = Signal(setup, "Temp");
    const std::vector<LogCondition> conds = {{speed, ConditionOp::kGreater, 10.0}, {temp, ConditionOp::kLess, 0.0}};
    CHECK_FALSE(ConditionsMet({}, true, {{speed, 100.0}}));
    CHECK_FALSE(ConditionsMet(conds, true, {{speed, 20.0}}));            // temp missing
    CHECK(ConditionsMet(conds, false, {{speed, 20.0}}));                 // OR: speed suffices
    CHECK_FALSE(ConditionsMet(conds, false, {{speed, 5.0}}));
    CHECK(ConditionsMet(conds, true, {{speed, 20.0}, {temp, -5.0}}));
    CHECK_FALSE(ConditionsMet(conds, true, {{speed, 20.0}, {temp, 5.0}}));
}

TEST_CASE("CSV: opened on the rising edge with header + pre-buffer, closed on the falling edge")
{
    const Setup setup = MakeSetup();
    const CanDbSignal* speed = Signal(setup, "Speed");
    const auto path = std::filesystem::temp_directory_path() / ("kraken_cl_" + std::to_string(getpid()) + ".csv");
    std::filesystem::remove(path);

    ConditionalLogging cl;
    ConditionalLoggingApply(cl, {.enabled = true,
                                   .conditions = {{speed, ConditionOp::kGreater, 10.0}},
                                   .log_signals = {speed},
                                   .log_file_path = path.string()});
    const auto now = std::chrono::steady_clock::now();
    ConditionalLoggingProcess(cl, setup, Frame(5.0, 1.0), now);
    CHECK_FALSE(cl.condition_met);
    CHECK(cl.values.at(speed) == doctest::Approx(5.0));
    CHECK(cl.pre_buffer.size() == 1);
    CHECK_FALSE(std::filesystem::exists(path));

    ConditionalLoggingProcess(cl, setup, Frame(20.0, 2.0), now);
    CHECK(cl.condition_met);
    ConditionalLoggingProcess(cl, setup, Frame(30.0, 2.5), now);
    ConditionalLoggingProcess(cl, setup, Frame(5.0, 3.0), now); // falling edge: this row is not logged
    CHECK_FALSE(cl.condition_met);
    CHECK_FALSE(cl.file.is_open());
    CHECK(ReadFile(path) == "Timestamp,Speed [km/h]\n1.000000,5\n2.000000,20\n2.500000,30\n");

    // Pre-buffer keeps 5 s: the 3.0 s sample is older than 9.0 - 5 and dropped.
    ConditionalLoggingProcess(cl, setup, Frame(40.0, 9.0), now);
    CHECK(cl.condition_met);
    ConditionalLoggingApply(cl, {}); // disable closes and flushes
    CHECK(ReadFile(path) == "Timestamp,Speed [km/h]\n1.000000,5\n2.000000,20\n2.500000,30\n9.000000,40\n");
    std::filesystem::remove(path);
}

TEST_CASE("stale values drop after 1.5 s and re-evaluate; unknown frames are ignored")
{
    const Setup setup = MakeSetup();
    const CanDbSignal* speed = Signal(setup, "Speed");
    ConditionalLogging cl;
    ConditionalLoggingApply(cl, {.enabled = true, .conditions = {{speed, ConditionOp::kGreater, 10.0}}});
    const auto t0 = std::chrono::steady_clock::now();
    ConditionalLoggingProcess(cl, setup, BusMessage{.id = 0x7FF}, t0); // not in the DBC
    CHECK(cl.values.empty());
    ConditionalLoggingProcess(cl, setup, Frame(20.0, 1.0), t0);
    CHECK(cl.condition_met);
    CHECK_FALSE(ConditionalLoggingTimeout(cl, t0 + std::chrono::milliseconds(1000)));
    CHECK(cl.condition_met);
    CHECK(ConditionalLoggingTimeout(cl, t0 + std::chrono::milliseconds(1600)));
    CHECK_FALSE(cl.condition_met);
    CHECK(cl.values.empty());
}

TEST_CASE("prune drops conditions and columns whose signals left the setup")
{
    const Setup setup = MakeSetup();
    const CanDbSignal* speed = Signal(setup, "Speed");
    ConditionalLogging cl;
    ConditionalLoggingApply(cl, {.enabled = true, .conditions = {{speed, ConditionOp::kGreater, 10.0}}, .log_signals = {speed}});
    ConditionalLoggingProcess(cl, setup, Frame(20.0, 1.0), std::chrono::steady_clock::now());
    CHECK(cl.condition_met);
    ConditionalLoggingPrune(cl, setup); // same setup: nothing changes
    CHECK(cl.config.conditions.size() == 1);
    CHECK(cl.condition_met);
    ConditionalLoggingPrune(cl, Setup{}); // new workspace: everything gone
    CHECK(cl.config.conditions.empty());
    CHECK(cl.config.log_signals.empty());
    CHECK(cl.values.empty());
    CHECK_FALSE(cl.condition_met);
}

TEST_CASE("a condition bound to an interface only triggers on frames from it")
{
    const Setup setup = MakeSetup();
    const CanDbSignal* speed = Signal(setup, "Speed");
    ConditionalLogging cl;
    ConditionalLoggingApply(cl, {.enabled = true, .conditions = {{speed, ConditionOp::kGreater, 10.0, 2}}});
    const auto now = std::chrono::steady_clock::now();
    BusMessage m = Frame(20.0, 1.0);
    m.iface = 1;
    ConditionalLoggingProcess(cl, setup, m, now);
    CHECK_FALSE(cl.condition_met); // same message, other interface
    m.iface = 2;
    ConditionalLoggingProcess(cl, setup, m, now);
    CHECK(cl.condition_met);
    m = Frame(5.0, 2.0);
    m.iface = 1;
    ConditionalLoggingProcess(cl, setup, m, now);
    CHECK(cl.condition_met); // iface 2 still holds 20
    CHECK(cl.values.at(speed) == doctest::Approx(5.0));

    // Any (the default) takes the latest value from every interface.
    ConditionalLogging any;
    ConditionalLoggingApply(any, {.enabled = true, .conditions = {{speed, ConditionOp::kGreater, 10.0}}});
    m = Frame(20.0, 1.0);
    m.iface = 1;
    ConditionalLoggingProcess(any, setup, m, now);
    CHECK(any.condition_met);
    CHECK(ConditionalLoggingTimeout(cl, now + std::chrono::milliseconds(1600)));
    CHECK(cl.iface_values.empty());
    CHECK_FALSE(cl.condition_met);
}
