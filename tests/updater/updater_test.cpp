// Update check (ui/updater): the GitHub release JSON, version order, the asset per install kind.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "ui/updater.h"

namespace
{

// The shape of the GitHub API's releases/latest answer, cut to the keys that matter.
constexpr const char* kReleaseJson = R"({
  "url": "https://api.github.com/repos/stoffej/kraken-explorer/releases/1",
  "html_url": "https://github.com/stoffej/kraken-explorer/releases/tag/0.0.7",
  "tag_name": "0.0.7",
  "name": "Kraken Explorer 0.0.7",
  "draft": false,
  "assets": [
    {"url": "a", "name": "kraken-explorer-0.0.7-win64-setup.exe", "size": 13783111,
     "browser_download_url": "https://github.com/stoffej/kraken-explorer/releases/download/0.0.7/kraken-explorer-0.0.7-win64-setup.exe"},
    {"url": "b", "name": "kraken-explorer_0.0.7_amd64.deb", "size": 2876540,
     "browser_download_url": "https://github.com/stoffej/kraken-explorer/releases/download/0.0.7/kraken-explorer_0.0.7_amd64.deb"},
    {"url": "c", "name": "Kraken_Explorer-0.0.7-x86_64.AppImage", "size": 21305848,
     "browser_download_url": "https://github.com/stoffej/kraken-explorer/releases/download/0.0.7/Kraken_Explorer-0.0.7-x86_64.AppImage"}
  ],
  "body": "notes with a \"tag_name\": \"9.9.9\" inside"
})";

} // namespace

TEST_CASE("release JSON: tag, page, assets with their sizes")
{
    const UpdateRelease update_release = UpdaterParseRelease(kReleaseJson);
    CHECK(update_release.version == "0.0.7");
    CHECK(update_release.tag == "0.0.7");
    CHECK(update_release.page == "https://github.com/stoffej/kraken-explorer/releases/tag/0.0.7");
    REQUIRE(update_release.assets.size() == 3);
    CHECK(update_release.assets[2].name == "Kraken_Explorer-0.0.7-x86_64.AppImage");
    CHECK(update_release.assets[2].size == 21305848);
    CHECK(update_release.assets[0].size == 13783111);
    CHECK(update_release.assets[2].url.ends_with("/0.0.7/Kraken_Explorer-0.0.7-x86_64.AppImage"));

    CHECK(UpdaterPickAsset(update_release, InstallKind::kAppImage)->name == update_release.assets[2].name);
    CHECK(UpdaterPickAsset(update_release, InstallKind::kInstaller)->name == update_release.assets[0].name);
    CHECK(UpdaterPickAsset(update_release, InstallKind::kManual) == nullptr);
}

TEST_CASE("a 'v' prefix is skipped, garbage and rate-limit answers give no version")
{
    CHECK(UpdaterParseRelease(R"({"tag_name": "v1.2.3", "assets": []})").version == "1.2.3");
    CHECK(UpdaterParseRelease(R"({"tag_name": "v1.2.3", "assets": []})").tag == "v1.2.3");
    CHECK(UpdaterParseRelease(R"({"message": "API rate limit exceeded", "tag_name": "latest"})").version.empty());
    CHECK(UpdaterParseRelease("").version.empty());
    CHECK(UpdaterParseRelease("not json").version.empty());
}

TEST_CASE("version order is numeric per part")
{
    CHECK(UpdaterNewer("0.0.7", "0.0.6"));
    CHECK(UpdaterNewer("0.0.10", "0.0.9"));
    CHECK(UpdaterNewer("1.0.0", "0.9.9"));
    CHECK(UpdaterNewer("v0.1.0", "0.0.6"));
    CHECK(!UpdaterNewer("0.0.6", "0.0.6"));
    CHECK(!UpdaterNewer("0.0.5", "0.0.6"));
    CHECK(!UpdaterNewer("", "0.0.6"));
}
