// The built-in tentacle simulator sends what examples/tentacle_sim.py sends: the expected payloads
// below are the script's own frames() output at the same times.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "test_env.h"
#include "ui/tentacle_sim.h"

namespace
{

std::vector<std::string> frames_hex(double t, unsigned tick)
{
    std::vector<std::string> out;
    for (const auto& [id, data] : tentacle_sim_frames(t, tick))
    {
        std::string s = std::to_string(id) + ":";
        for (const uint8_t b : data)
        {
            char hex[3];
            std::snprintf(hex, sizeof hex, "%02x", b);
            s += hex;
        }
        out.push_back(s);
    }
    return out;
}

} // namespace

TEST_CASE("the frames match tentacle_sim.py, KrakenStatus every 4th tick")
{
    CHECK(frames_hex(0.0, 0) == std::vector<std::string>{
        "273:0000640000640000", "274:6f29ab4908aa0200", "275:983ac8b80bc80200", "276:6f29ab4908aa0200",
        "277:0000640000640100", "278:91d61d00001d0000", "279:68c5000000000000", "280:91d61d00001d0000",
        "256:102714c800000000"});
    CHECK(frames_hex(12.34, 5) == std::vector<std::string>{
        "273:62f9390000380000", "274:7d24060000050000", "275:383a0a0000090000", "276:d92d430000420000",
        "277:9e068f3b068f0100", "278:83dbc26c0bc20200", "279:c8c5beed09be0200", "280:27d2859d02850100"});
    CHECK(frames_hex(47.5, 8) == std::vector<std::string>{
        "273:70c682a50b810200", "274:0bdfbc4d07bc0100", "275:f40ac40000c30000", "276:7230930000920000",
        "277:9039460000460000", "278:f5200c00000b0000", "279:0cf5045201040100", "280:8ecf352b09350200",
        "256:bd3c136924000000"});
}

TEST_CASE("the embedded database is examples/tentacle.dbc, written to the config directory")
{
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "kraken_tentacle_sim_test";
    test_setenv("XDG_CONFIG_HOME", dir);
    const std::string path = tentacle_sim_dbc();
    REQUIRE_FALSE(path.empty());
    const auto read = [](const std::filesystem::path& p)
    {
        std::ifstream in(p, std::ios::binary);
        std::ostringstream s;
        s << in.rdbuf();
        return s.str();
    };
    CHECK(read(path) == read(std::filesystem::path(TENTACLE_DBC)));
    std::filesystem::remove_all(dir);
}

#ifdef __linux__
TEST_CASE("a missing interface is refused with its name, nothing left running")
{
    TentacleSim sim;
    const std::string err = tentacle_sim_start(sim, "nosuchcan9");
    CHECK(err.find("nosuchcan9") != std::string::npos);
    CHECK_FALSE(sim.thread.joinable());
}
#endif
