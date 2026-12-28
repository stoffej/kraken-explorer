# <img src="packaging/kraken-explorer.png" width="48" height="48"> Kraken Explorer: Day of the N2K Tentacle

_"Deeper than a Peak. Wireshark is stuck in shallow waters."_

Open-source CAN / CAN FD / LIN / NMEA 2000 bus analyzer for Linux, Windows and macOS. Live traffic
and multi-gigabyte logs, DBC / LDF decoding, graphs, replay, UDS diagnostics, Python scripting, and a
REST API and MCP server so an AI assistant can drive it. GPL-2.0, fork of
[CANgaroo](https://github.com/Schildkroet/CANgaroo).

[![Kraken Explorer demo](docs/demo.gif)](docs/demo.mp4)

▶ [Demo video (1:36)](docs/demo.mp4): an 8 GB log (183 million frames) opens in 4 s.

## Quick start

**1. Install** from the [latest release](https://github.com/stoffej/kraken-explorer/releases/latest).

- **Linux**: paste this in a terminal. It installs the self-updating AppImage with a menu entry
  (sudo asks once, for CAN access). Or install the `.deb` with `sudo apt install ./kraken-explorer_*_amd64.deb`.

  ```bash
  TAG=$(curl -fsSL https://api.github.com/repos/stoffej/kraken-explorer/releases/latest | sed -n 's/^[[:space:]]*"tag_name": "\([^"]*\)",/\1/p')
  curl -fsSL "https://raw.githubusercontent.com/stoffej/kraken-explorer/$TAG/scripts/get.sh" | sh
  ```

- **Windows**: run `...-win64-setup.exe`. It is not code-signed: click **More info → Run anyway**.
- **macOS** (Apple silicon): open `...-macos-arm64.dmg` and drag the app to Applications. It is not
  notarized: **System Settings › Privacy & Security › Open Anyway**.

**2. Start it** and click **Get Started** in the toolbar.

**3. See frames.** No CAN hardware? On Linux, click **New vcan**, then the **tentacle_sim.py** example. It
simulates a bus, decodes it with its DBC and graphs a signal. With hardware, check that your
interface is listed, press **Release the Kraken**, and drop a `.dbc` file on the Trace window.

## Drive it from a script or an AI

Start with `kraken-explorer --api 8321` and talk JSON to `127.0.0.1:8321`:

```bash
curl -s -X POST localhost:8321/measurement/start
curl -s -X POST localhost:8321/send -d '{"iface":"vcan0","id":291,"data":"DE AD BE EF"}'
curl -s -X POST localhost:8321/uds -d '{"iface":"vcan0","tx":"0x7E0","rx":"0x7E8","data":"22 F1 90"}'
```

For an AI assistant, register the bundled MCP server (needs [uv](https://docs.astral.sh/uv/)), then
just ask: *"scan vcan0 for ECUs and read their DTCs"*.

```bash
claude mcp add kraken -- uv run ~/.local/share/kraken-explorer/kraken_mcp.py
```

## More

[docs/manual.md](docs/manual.md) has everything else: features, interfaces and permissions,
building from source, [all REST routes](docs/manual.md#rest-api), [the MCP server](docs/manual.md#mcp-server)
on every platform, and UDS with DTC / DID text files.

Privacy: nothing leaves the machine except the update check (Settings > Updates, or
`KRAKEN_UPDATE_CHECK=0`). The REST API listens on 127.0.0.1, and only with `--api`.
