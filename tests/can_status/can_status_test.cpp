#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <format>
#include <span>
#include <string>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include "app.h"
#include "ui/can_status.h"
#include "ui/theme.h"

namespace
{

const DriverOps kFakeDriver{.name = "Fake"};

struct Context
{
    Context()
    {
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = {1600, 800};
        io.DeltaTime = 1.0f / 60.0f;
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        ThemeLoadFonts(15.0f);
    }
    ~Context() { ImGui::DestroyContext(); }
};

void AddIface(App& app, const char* name, const char* details = "")
{
    Iface& iface = app.ifaces.emplace_back();
    iface.ops = &kFakeDriver;
    iface.index = static_cast<uint16_t>(app.ifaces.size() - 1);
    iface.info.name = name;
    iface.info.details = details;
}

CanStatusRow Row(IfaceState state, uint64_t rx, uint64_t rx_err, uint64_t tx, uint64_t tx_err)
{
    return {.stats = {.state = state, .rx_frames = rx, .rx_errors = rx_err, .tx_frames = tx, .tx_errors = tx_err}, .seen = true};
}

// can0 FD 500k/2M, can1 83.333k, vcan0, can2 not in the setup; made-up counters (not measuring).
void Fill(App& app)
{
    AddIface(app, "can0");
    AddIface(app, "vcan0", "vcan");
    AddIface(app, "can1");
    AddIface(app, "can2");
    SetupNetwork net;
    net.interfaces.push_back({.driver = "Fake", .name = "can0", .can_fd = true});
    net.interfaces.push_back({.driver = "Fake", .name = "can1", .bitrate = 83333});
    app.setup.networks.push_back(std::move(net));
    app.can_status.rows = {Row(IfaceState::kPassive, 10, 1, 7, 0), Row(IfaceState::kOk, 300, 0, 2, 5),
                           Row(IfaceState::kBusOff, 20, 9, 0, 1), Row(IfaceState::kWarning, 5, 3, 40, 2)};
}

void Frame(App& app, const WorkspaceTab& tab)
{
    ImGui::NewFrame();
    ImGui::SetNextWindowPos({0, 0});
    ImGui::SetNextWindowSize({1600, 400});
    DrawCanStatus(app, app.can_status, tab);
    ImGui::EndFrame();
}

ImGuiTable* Table(const WorkspaceTab& tab)
{
    ImGuiWindow* window = ImGui::FindWindowByName(WorkspaceWindowName(tab, "CAN Status").c_str());
    REQUIRE(window != nullptr);
    return ImGui::TableFindByID(window->GetID("##can_status"));
}

std::vector<uint16_t> Order(const CanStatusState& can_status)
{
    return can_status.order;
}

} // namespace

TEST_CASE("rows render with a Bitrate column: setup bitrate, FD data bitrate, dash for vcan / unknown")
{
    Context ctx;
    App app;
    Fill(app);
    const WorkspaceTab tab{.uid = 3};
    Frame(app, tab);
    ImGuiTable* table = Table(tab);
    REQUIRE(table != nullptr);
    CHECK(std::string(ImGui::TableGetColumnName(table, 3)) == "Bitrate");
    CHECK(std::string(ImGui::TableGetColumnName(table, 4)) == "State");
    const std::vector<std::string> expected = {"500k / 2M", "—", "83.333k", "—"};
    CHECK(app.can_status.bitrate == expected);
}

TEST_CASE("the driver's actual bitrate overrides the setup's; vcan and unknown stay a dash")
{
    Context ctx;
    App app;
    Fill(app);
    app.can_status.rows[0].stats.bitrate = 250000; // setup says 500k / 2M, FD off in the controller
    app.can_status.rows[1].stats.bitrate = 500000; // vcan never has one; ignored anyway
    app.can_status.rows[3].stats.bitrate = 1000000; // not in the setup
    app.can_status.rows[3].stats.data_bitrate = 5000000;
    const WorkspaceTab tab{.uid = 3};
    Frame(app, tab);
    const std::vector<std::string> expected = {"250k", "\u2014", "83.333k", "1M / 5M"};
    CHECK(app.can_status.bitrate == expected);
}

TEST_CASE("sort by interface, state, rx/tx frames and errors, both directions")
{
    std::deque<Iface> ifaces;
    for (const char* name : {"can0", "vcan0", "can1", "can2"})
    {
        ifaces.emplace_back().info.name = name;
    }
    CanStatusState can_status;
    can_status.rows = {Row(IfaceState::kPassive, 10, 1, 7, 0), Row(IfaceState::kOk, 300, 0, 2, 5),
              Row(IfaceState::kBusOff, 20, 9, 0, 1), Row(IfaceState::kWarning, 5, 3, 40, 2)};
    const auto sorted = [&](CanStatusSort key, bool desc)
    {
        can_status.sort_key = key;
        can_status.sort_desc = desc;
        SortCanStatus(can_status, ifaces);
        return can_status.order;
    };
    using V = std::vector<uint16_t>;
    CHECK(sorted(CanStatusSort::kInterface, false) == V{0, 2, 3, 1}); // can0 can1 can2 vcan0
    CHECK(sorted(CanStatusSort::kInterface, true) == V{1, 3, 2, 0});
    CHECK(sorted(CanStatusSort::kState, false) == V{1, 3, 0, 2});     // ok warning passive bus-off
    CHECK(sorted(CanStatusSort::kRxFrames, false) == V{3, 0, 2, 1});  // 5 10 20 300
    CHECK(sorted(CanStatusSort::kRxFrames, true) == V{1, 2, 0, 3});
    CHECK(sorted(CanStatusSort::kRxErrors, false) == V{1, 0, 3, 2});  // 0 1 3 9
    CHECK(sorted(CanStatusSort::kTxFrames, false) == V{2, 1, 0, 3});  // 0 2 7 40
    CHECK(sorted(CanStatusSort::kTxErrors, true) == V{1, 3, 2, 0});   // 5 2 1 0
    CHECK_FALSE(can_status.sort_dirty);
    // Not yet polled: zero counters, ties keep the interface order.
    can_status.rows.resize(2);
    CHECK(sorted(CanStatusSort::kRxFrames, false) == V{2, 3, 0, 1}); // 0 0 10 300
}

TEST_CASE("clicking the Rx Frames header sorts ascending, again descending")
{
    Context ctx;
    App app;
    Fill(app);
    const WorkspaceTab tab{.uid = 4};
    Frame(app, tab);
    CHECK(Order(app.can_status) == std::vector<uint16_t>{0, 2, 3, 1}); // default: Interface ascending
    ImGuiTable* table = Table(tab);
    REQUIRE(table != nullptr);
    const ImGuiTableColumn& col = table->Columns[5];
    REQUIRE(std::string(ImGui::TableGetColumnName(table, 5)) == "Rx Frames");
    const ImVec2 header_center{(col.MinX + col.MaxX) * 0.5f, table->OuterRect.Min.y + ImGui::GetFrameHeight() * 0.5f};
    ImGuiIO& io = ImGui::GetIO();
    const auto click = [&]
    {
        io.AddMousePosEvent(header_center.x, header_center.y);
        Frame(app, tab);
        io.AddMouseButtonEvent(0, true);
        Frame(app, tab);
        io.AddMouseButtonEvent(0, false);
        Frame(app, tab);
        Frame(app, tab);
    };
    click();
    CHECK(app.can_status.sort_key == CanStatusSort::kRxFrames);
    CHECK(Order(app.can_status) == std::vector<uint16_t>{3, 0, 2, 1});
    click();
    CHECK(app.can_status.sort_desc);
    CHECK(Order(app.can_status) == std::vector<uint16_t>{1, 2, 0, 3});
}

TEST_CASE("j / k / G / gg move the selection along the display order")
{
    Context ctx;
    App app;
    Fill(app);
    const WorkspaceTab tab{.uid = 5};
    Frame(app, tab); // the new window takes focus; order can0 can1 can2 vcan0 = 0 2 3 1
    CHECK(app.can_status.selected == -1);
    const auto type = [&](ImWchar character)
    {
        ImGui::GetIO().AddInputCharacter(character);
        Frame(app, tab);
    };
    type('j');
    CHECK(app.can_status.selected == 0);
    type('j');
    CHECK(app.can_status.selected == 2);
    type('j');
    CHECK(app.can_status.selected == 3);
    type('k');
    CHECK(app.can_status.selected == 2);
    type('G');
    CHECK(app.can_status.selected == 1);
    type('g');
    type('g');
    CHECK(app.can_status.selected == 0);
}

TEST_CASE("error frames are counted per interface from the trace, only the rows appended since the last call")
{
    Context ctx;
    App app;
    Fill(app);
    const WorkspaceTab tab{.uid = 3};
    const auto add = [&](BusMessage message) { TraceAppend(app.trace, std::span(&message, 1)); };
    add(BusMessage{.id = 1, .errors = bus_error::kGeneric, .iface = 0});
    add(BusMessage{.id = 2, .iface = 0});
    add(BusMessage{.id = 3, .errors = bus_error::kGeneric, .iface = 2});
    Frame(app, tab);
    CHECK(app.can_status.rows[0].error_frames == 1);
    CHECK(app.can_status.rows[1].error_frames == 0);
    CHECK(app.can_status.rows[2].error_frames == 1);
    ImGuiTable* table = Table(tab);
    REQUIRE(table != nullptr);
    CHECK(std::string(ImGui::TableGetColumnName(table, 8)) == "Error Frames");
    Frame(app, tab); // nothing new: counts stay
    CHECK(app.can_status.rows[0].error_frames == 1);
    add(BusMessage{.id = 4, .errors = bus_error::kGeneric, .iface = 0});
    Frame(app, tab);
    CHECK(app.can_status.rows[0].error_frames == 2);
}

TEST_CASE("an interface whose listener lost the link shows stopped with counters from zero (T87b a2 F9)")
{
    Context ctx;
    App app;
    Fill(app);
    app.ifaces[1].open = true;
    app.ifaces[1].failed = true;
    app.measuring = true;
    app.can_status.was_measuring = true; // mid-measurement: no re-base of the rows
    const WorkspaceTab tab{.uid = 3};
    Frame(app, tab);
    CHECK(app.can_status.rows[1].stats.state == IfaceState::kStopped);
    CHECK(app.can_status.rows[1].stats.rx_frames == 0); // reset: they count from zero once it is back
    CHECK(app.can_status.rows[0].stats.state == IfaceState::kPassive); // closed, not failed: unchanged
    app.measuring = false;
    app.ifaces[1].open = false;
}

TEST_CASE("Delete on a vcan link asks first; Cancel deletes nothing (T87c)")
{
    Context ctx;
    App app;
    static const DriverOps kSocketcan{.name = "SocketCAN"};
    Iface& vcan = app.ifaces.emplace_back();
    vcan.ops = &kSocketcan;
    vcan.info.name = "vcan9";
    vcan.info.details = "vcan";
    ImGuiID delete_id = 0;
    ImGuiID popup_id = 0;
    const auto draw = [&]
    {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::Begin("links");
        DrawLinkButtons(app, vcan);
        ImGui::PushID(vcan.index); // the ids DrawLinkButtons uses
        delete_id = ImGui::GetID("Delete");
        popup_id = ImGui::GetID("confirm_delete");
        ImGui::PopID();
        ImGui::End();
        ImGui::EndFrame();
    };
    draw();
    ImGui::ActivateItemByID(delete_id);
    for (int i = 0; i < 3; ++i)
    {
        draw();
    }
    CHECK(ImGui::IsPopupOpen(popup_id, ImGuiPopupFlags_None));
    CHECK_FALSE(app.can_status.link_busy); // no ip command started yet

    ImGuiWindow* popup = ImGui::FindWindowByName(std::format("##Popup_{:08x}", popup_id).c_str());
    REQUIRE(popup != nullptr);
    ImGui::ActivateItemByID(ImHashStr("Cancel", 0, popup->ID));
    for (int i = 0; i < 3; ++i)
    {
        draw();
    }
    CHECK_FALSE(ImGui::IsPopupOpen(popup_id, ImGuiPopupFlags_None));
    CHECK_FALSE(app.can_status.link_busy);
}

TEST_CASE("no polkit agent: the error ends in the command that installs the polkit rule")
{
    const std::string text = IpErrorText(IpResult::kNoAgent, "vcan0");
    const std::size_t command_at = text.find(": sudo "); // what DrawNewVcanButton splits on
    REQUIRE(command_at != std::string::npos);
    CHECK(text.find("/usr/share/polkit-1/rules.d/10-kraken-explorer-socketcan.rules", command_at) != std::string::npos);
    CHECK(text.find("usermod -aG netdev", command_at) != std::string::npos);
    CHECK(IpErrorText(IpResult::kOk, "vcan0").empty());
}
