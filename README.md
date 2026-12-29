# <img src="packaging/kraken-explorer.png" width="48" height="48"> Kraken Explorer: Day of the N2K Tentacle

_"Deeper than a Peak. Wireshark is stuck in shallow waters."_

Open-source CAN / CAN FD / LIN / NMEA 2000 bus analyzer for Linux, Windows and macOS: live traffic
and multi-gigabyte logs, DBC / LDF decoding, graphs, replay, UDS diagnostics, Python scripting, a
REST API and an MCP server so an AI assistant can drive it. Every table row and text field has a
right-click copy menu. Dear ImGui GUI in a deep-sea dark theme, GPL-2.0, fork of
[CANgaroo](https://github.com/Schildkroet/CANgaroo).

[![Kraken Explorer demo](docs/demo.gif)](docs/demo.mp4)

▶ [Demo video (0:45)](docs/demo.mp4): the first start, Meet the Kraken's tentacle simulator, live
DBC-decoded frames, a time graph and an XY graph.

## Install

Packages are on the [latest release](https://github.com/stoffej/kraken-explorer/releases/latest)
page; every install checks for a new release at start (**Up to date** / **Update x.y.z** in the menu bar).

**Linux** — one line installs the AppImage in `~/.local/bin` with a menu entry (on Ubuntu / Debian
also the SocketCAN polkit rule and the `netdev` group; sudo asks once):

```bash
TAG=$(curl -fsSL https://api.github.com/repos/stoffej/kraken-explorer/releases/latest | sed -n 's/^[[:space:]]*"tag_name": "\([^"]*\)",/\1/p')
curl -fsSL "https://raw.githubusercontent.com/stoffej/kraken-explorer/$TAG/scripts/get.sh" | sh
```

The AppImage updates itself; the `.deb` (`sudo apt install ./kraken-explorer_*_amd64.deb`) updates by hand.

**Windows** — run `...-win64-setup.exe` (self-updating) or unzip `...-win64.zip`. Not code-signed:
SmartScreen asks once, **More info → Run anyway**.

**macOS** (Apple silicon) — open `...-macos-arm64.dmg`, drag the app to Applications. Not notarized:
**System Settings › Privacy & Security › Open Anyway**. PEAK adapters need MacCAN's
[PCBUSB library](https://mac-can.github.io/drivers/libPCBUSB.html).

Privacy: nothing leaves the machine except the update check (off with Settings > Updates or
`KRAKEN_UPDATE_CHECK=0`); the REST API listens on 127.0.0.1 and only with `--api`.
Building from source, interfaces, permissions and every feature: [docs/manual.md](docs/manual.md).

## Drive it from outside: REST API

Start with `kraken-explorer --api 8321` (the desktop shortcut does) and talk JSON to `127.0.0.1:8321`:

```bash
curl -s localhost:8321/status
curl -s -X POST localhost:8321/measurement/start
curl -s -X POST localhost:8321/send -d '{"iface":"vcan0","id":291,"data":"DE AD BE EF"}'
```

UDS, trace, replay and more: [manual, REST API](docs/manual.md#rest-api).

## Let an AI drive it: MCP server

`scripts/kraken_mcp.py` is an [MCP](https://modelcontextprotocol.io) server over the REST API
(needs [uv](https://docs.astral.sh/uv/); the app must run with `--api 8321`):

```bash
claude mcp add kraken -- uv run ~/.local/share/kraken-explorer/kraken_mcp.py                        # Linux (AppImage)
claude mcp add kraken -- uv run /usr/share/kraken-explorer/kraken_mcp.py                            # Linux (.deb)
claude mcp add kraken -- uv run "/Applications/Kraken Explorer.app/Contents/Resources/kraken_mcp.py"  # macOS
claude mcp add kraken -- uv run "$env:LOCALAPPDATA\Programs\Kraken Explorer\kraken_mcp.py"         # Windows (PowerShell; unzipped: next to the exe)
```

```json
{"mcpServers": {"kraken": {"command": "uv", "args": ["run", "/usr/share/kraken-explorer/kraken_mcp.py"]}}}
```

## DTC texts per product

Load a plain-text file per product in the UDS window (**DTC > DTC text > Load**) and every code read
gets its description:

```
# PCU
F00016 Engine oil pressure too low
C12300 Lost communication with HCU
```

`F00016 status 0x2F  Engine oil pressure too low`. DID names, extended and snapshot records work the
same way; see the [manual](docs/manual.md).
