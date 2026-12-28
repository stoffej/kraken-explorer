// Setup dialog (ui/setup_dialog): page logic plus a headless draw of every page.

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <string_view>

#include <imgui.h>
#include <imgui_internal.h> // ClosePopupToLevel

#include "app.h"
#include "ui/setup_dialog.h"
#include "ui/theme.h"
#include "ui_test.h"

TEST_CASE("custom bitrate fields clamp Div+Seg1+Seg2 like the Qt page")
{
    CHECK(CustomBitrateClamp(0x023407) == 0x023407);
    CHECK(CustomBitrateClamp(0x000000) == 0x010202); // div >= 1, seg1/seg2 >= 2
    CHECK(CustomBitrateClamp(0x0501FF) == 0x050280); // seg2 <= 128
    CHECK(CustomFdBitrateClamp(0x011508) == 0x011508);
    CHECK(CustomFdBitrateClamp(0x000000) == 0x010101);
    CHECK(CustomFdBitrateClamp(0xFFFFFF) == 0x202010); // 32 / 32 / 16
}

TEST_CASE("CAN page snaps to offered bitrates")
{
    IfaceInfo info{.capabilities = iface_cap::kCanfd,
                   .bitrates = {{.bitrate = 250000, .sample_point = 875},
                                {.bitrate = 500000, .sample_point = 750},
                                {.bitrate = 500000, .sample_point = 875},
                                {.bitrate = 500000, .bitrate_fd = 2000000, .sample_point = 875, .sample_point_fd = 750}}};
    SetupInterface intf{.bitrate = 123, .sample_point = 1, .fd_bitrate = 5000000};
    CanSetupSnap(info, intf);
    CHECK(intf.bitrate == 250000);
    CHECK(intf.sample_point == 875);
    CHECK(intf.fd_bitrate == 0); // no FD timing at 250k
    CHECK_FALSE(intf.can_fd);

    intf.bitrate = 500000;
    intf.sample_point = 750;
    CanSetupSnap(info, intf);
    CHECK(intf.sample_point == 750);
    CHECK(intf.fd_bitrate == 2000000);
    CHECK(intf.fd_sample_point == 750);
    CHECK(intf.can_fd);

    SetupInterface untouched{.bitrate = 42};
    CanSetupSnap(IfaceInfo{}, untouched); // no list (e.g. unavailable): keep the saved value
    CHECK(untouched.bitrate == 42);
}

TEST_CASE("LIN signal raw values are written LSB first")
{
    std::vector<uint8_t> data(2, 0xFF);
    LinSignalWriteRaw(data, LinSignal{.bit_offset = 3, .bit_length = 4}, 0xA); // bits 3..6 = 0,1,0,1
    CHECK(data[0] == 0xD7); // 1101 0111
    CHECK(data[1] == 0xFF);
    LinSignalWriteRaw(data, LinSignal{.bit_offset = 6, .bit_length = 4}, 0x0);
    CHECK(data[0] == 0x17);
    CHECK(data[1] == 0xFC);
    LinSignalWriteRaw(data, LinSignal{.bit_offset = 12, .bit_length = 8}, 0x00); // past the end: clipped
    CHECK(data[1] == 0x0C);

    LinFrame frame{.length = 3, .signals = {{.bit_offset = 0, .bit_length = 16, .init_value = 0x1234},
                                        {.bit_offset = 16, .bit_length = 8, .init_value = 0x2A}}};
    CHECK(LinFrameInitData(frame) == std::vector<uint8_t>{0x34, 0x12, 0x2A});
}

namespace
{
const char* const kLdfText = R"(LIN_description_file;
LIN_protocol_version = "2.1";
LIN_language_version = "2.1";
LIN_speed = 9.6 kbps;
Nodes {
    Master: M, 5 ms, 0.1 ms ;
    Slaves: A, B ;
}
Signals {
    Speed: 16, 0x1234, M, A;
    Flag: 1, 1, A, M;
}
Frames {
    MFrame: 0x10, M, 3 {
        Speed, 0;
    }
    AFrame: 0x20, A, 1 {
        Flag, 0;
    }
}
Schedule_tables {
    First {
        MFrame delay 10 ms;
    }
    Second {
        AFrame delay 10 ms;
    }
}
)";

void Frame(App& app)
{
    ImGui::NewFrame();
    DrawSetupDialog(app, app.setup_dialog);
    ImGui::EndFrame();
}
} // namespace

TEST_CASE("LDF settings are applied to a LIN interface")
{
    const auto path = std::filesystem::temp_directory_path() / "kraken_setup_dialog_test.ldf";
    std::ofstream(path) << kLdfText;
    LinDb db;
    REQUIRE(LinDbLoad(db, path.string()));
    SetupInterface intf{.bus_type = BusType::kLin, .lin_protocol = LinProtocolVersion::kV13};
    LinSetupApplyLdf(db, intf);
    CHECK(intf.lin_ldf_path == path.string());
    CHECK(intf.lin_baudrate == 9600);
    CHECK(intf.lin_timebase_ms == 5);
    CHECK(intf.lin_jitter_us == 100);
    CHECK(intf.lin_protocol == LinProtocolVersion::kV21);
}

TEST_CASE("Add Interfaces hides interfaces already in any network")
{
    Setup setup;
    setup.networks.push_back({.name = "A", .interfaces = {{.driver = "SocketCAN", .name = "can0"}}});
    setup.networks.push_back({.name = "B", .interfaces = {{.driver = "SLCAN", .name = "ttyACM0"}}});
    CHECK(SetupInterfaceUsed(setup, "SocketCAN", "can0"));
    CHECK(SetupInterfaceUsed(setup, "SLCAN", "ttyACM0")); // other network than the selected one
    CHECK_FALSE(SetupInterfaceUsed(setup, "SocketCAN", "can1"));
    CHECK_FALSE(SetupInterfaceUsed(setup, "SLCAN", "can0")); // same name, other driver
}

TEST_CASE("every page draws headless and edits only the copy")
{
    const auto path = std::filesystem::temp_directory_path() / "kraken_setup_dialog_draw.ldf";
    std::ofstream(path) << kLdfText;
    auto db = std::make_shared<LinDb>();
    REQUIRE(LinDbLoad(*db, path.string()));

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {1280, 800};
    io.DeltaTime = 1.0f / 60.0f;
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    ThemeLoadFonts(15.0f);
    {
        App app;
        app.setup.networks.push_back({.name = "CAN net", .interfaces = {{.driver = "X", .name = "can9"}}});
        app.setup.networks.push_back({.name = "LIN net",
                                      .interfaces = {{.driver = "Y", .name = "lin9", .bus_type = BusType::kLin}},
                                      .lin_dbs = {db}});
        auto& dialog = app.setup_dialog;
        SetupDialogOpen(app, dialog);
        Frame(app);
        Frame(app);
        const ImGuiContext& context = *ImGui::GetCurrentContext(); // outside a frame: no window for IsPopupOpen(str)
        REQUIRE(context.OpenPopupStack.Size == 1);
        CHECK(std::string_view(context.OpenPopupStack[0].Window->Name) == "Measurement Setup");

        const struct { SetupSel sel; int net; int item; } pages[] = {
            {SetupSel::kNetwork, 0, -1},   {SetupSel::kInterfaces, 0, -1}, {SetupSel::kInterface, 0, 0},
            {SetupSel::kDatabases, 1, -1}, {SetupSel::kLinDb, 1, 0},       {SetupSel::kInterface, 1, 0},
        };
        for (const auto& page : pages)
        {
            dialog.sel = page.sel;
            dialog.net = page.net;
            dialog.item = page.item;
            Frame(app);
            Frame(app);
        }
        // LIN page on an unavailable interface took the LDF settings and the first table.
        const SetupInterface& lin = dialog.work.networks[1].interfaces[0];
        CHECK(lin.lin_ldf_path == path.string());
        CHECK(lin.lin_schedule_table == "First");
        CHECK(lin.lin_baudrate == 9600);

        dialog.frame_defaults = {.open_request = true, .node = "M"};
        for (int i = 0; i < 3; ++i)
        {
            Frame(app);
        }
        CHECK(dialog.work.networks[1].interfaces[0].lin_frame_defaults.at(0x10).size() == 3);

        dialog.add_request = true; // Add Interfaces popup on the interfaces page
        dialog.sel = SetupSel::kInterfaces;
        dialog.net = 0;
        Frame(app);
        Frame(app);
        ImGui::ClosePopupToLevel(1, false); // back to the setup dialog
        Frame(app);

        CHECK(app.setup.networks[1].interfaces[0].lin_ldf_path.empty()); // not applied before OK
    }
    ImGui::DestroyContext();
}

TEST_CASE("a network name still being edited is not written into the next network selected")
{
    const UiTest ui;
    App app;
    app.setup.networks.push_back({.name = "engine"});
    app.setup.networks.push_back({.name = "nav"});
    auto& dialog = app.setup_dialog;
    SetupDialogOpen(app, dialog);
    dialog.sel = SetupSel::kNetwork;
    dialog.net = 0;
    Frame(app);
    Frame(app);
    ImGuiWindow* window = ImGui::FindWindowByName("Measurement Setup");
    REQUIRE(window != nullptr);
    ImGuiIO& io = ImGui::GetIO();
    bool found = false; // the name field: the mouse shows the text cursor over it
    for (float y = window->Pos.y + 4.0f; y < window->Pos.y + window->Size.y && !found; y += 4.0f)
    {
        io.AddMousePosEvent(window->Pos.x + window->Size.x - 40.0f, y);
        Frame(app);
        found = ImGui::GetMouseCursor() == ImGuiMouseCursor_TextInput;
    }
    REQUIRE(found);
    io.AddMouseButtonEvent(0, true);
    Frame(app);
    io.AddMouseButtonEvent(0, false);
    Frame(app);
    io.AddInputCharacter('X');
    Frame(app);
    CHECK(dialog.work.networks[0].name == "engineX");

    ImGui::ClearActiveID(); // what a click on "nav" in the tree does, in the frame it selects it
    dialog.net = 1;
    Frame(app);
    Frame(app);
    CHECK(dialog.work.networks[0].name == "engineX");
    CHECK(dialog.work.networks[1].name == "nav");
}
