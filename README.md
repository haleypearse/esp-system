# ESP System

A reusable Arduino/PlatformIO system layer for ESP32 projects.

The goal is to let individual projects concentrate on their application while a common
system layer provides the boring-but-important infrastructure:

- Wi-Fi station connection with persistent credentials in NVS
- local HTTP management page
- authenticated browser firmware upload
- PlatformIO/Arduino OTA-compatible flash layout
- device-pull HTTP update discovery
- SHA-256 verification for manifest-driven updates
- boot health confirmation and rollback support
- firmware/hardware/build/config metadata
- a small, stable application-facing interface

The current release is intentionally **not** a cloud OTA platform. The firmware can pull from an ordinary
HTTP/HTTPS server, a home computer, a Raspberry Pi, NAS, or later a hosted service. The current System
profile itself is Wi-Fi-based; Zigbee-only operation is not implemented. The ESP native OTA mechanism
remains responsible for writing the inactive application partition and selecting it on reboot.

## Wi-Fi motion sensing

[The two-board XIAO ESP32C6 example](examples/wifi-sensing/) measures a direct
ESP-NOW link without a router. One image serves both roles. It includes a live
CSI dashboard, raw CSV recording, a RAM history store and the management console.

## Design boundary

```text
Application
    |
    v
EspSystem
    +-- WifiService
    +-- SystemWeb
    +-- OtaManager
    |     +-- local browser upload
    |     +-- UpdateSource interface
    |           +-- HttpUpdateSource (implemented)
    |           +-- future ZigbeeUpdateSource
    +-- FirmwareInfo
```

For a Wi-Fi-first application, System manages the station connection by default. Set `config.manageWifi = false` when the application already owns Arduino Wi-Fi setup/reconnection; the HTTP update source then reuses that connection. Applications normally need only:

```cpp
espSystem.begin(config);

void loop() {
    espSystem.loop();
    app.loop();
}
```

The application can optionally supply a health check and a pre-update safety check.

## Shared telemetry viewer and storage interface

ESP System exposes a backend-neutral read interface in `src/telemetry/TelemetryStore.h`.
An application can register a store before or after `espSystem.begin()`:

```cpp
EspSystem::Telemetry::Store& telemetryStore = /* application-owned backend */;
espSystem.setTelemetryStore(&telemetryStore); // authentication enabled by default
```

The store must outlive `System`. ESP System then adds a shared read-only viewer at
`http://<device-hostname>.local:8080/telemetry`, with JSON endpoints for series and
paged samples and a streamed CSV download at `/api/telemetry/export.csv`. The browser
page displays one value series at a time, offers older/newer navigation, preserves
quality flags, and distinguishes UTC timestamps from monotonic timestamps tied to a boot.
CSV export streams from the backend rather than constructing a complete in-memory file.

The viewer uses the existing management username/password by default. On a trusted
isolated LAN, an application may explicitly disable viewer authentication:

```cpp
espSystem.setTelemetryStore(&telemetryStore, false);
```

An application dashboard can embed the same interface instead of reimplementing charts:

```html
<iframe title="Storage temperature history"
        src="http://my-device.local:8080/telemetry?series=cold.storage.temperature&limit=250&compact=1">
</iframe>
```

The `series` parameter accepts a stable series key or numeric ID. The page and its API
remain served by port 8080, so the embedded viewer's data requests are same-origin with
the frame; the containing application does not need a duplicate telemetry API or chart
implementation. The application can still provide its own controls and layout around
the frame.

### SQLite recording

The Arduino/IDF hybrid build can enable the recorder with the global build flag
`-DESP_SYSTEM_SQLITE`, the `chunlinboss/esp_sqlite3` 0.3.3 and
`joltwallet/littlefs` 1.23.3 IDF components, and a LittleFS partition labelled
`filesystem`. The cold storage SQLite profiles provide a working configuration.
With these present, `System::begin` and `System::loop` record free heap and Wi-Fi
RSSI at startup and every five minutes. Disconnected RSSI is NULL. Boot ID and
64-bit monotonic time accompany each snapshot, with UTC added when available.
Set `config.enableSqliteTelemetry = false` to opt out. A custom store supplied
before startup takes precedence.

Applications may register additional series before startup and append up to 32
typed observations per transaction from the application loop. IDs 65000 and
65001 belong to the system. Give each series a stable ID, key, unit and type.

```cpp
using namespace EspSystem::Telemetry;
static const SeriesDescriptor channels[] = {
    {1, "room.temperature", "Room temperature", "degC", ValueType::Float64}
};
// Before espSystem.begin(config)
config.telemetrySeries = channels;
config.telemetrySeriesCount = 1;

// At the application's sampling interval
StoredSample reading;
reading.seriesId = 1;
reading.floatingValue = temperatureC;
reading.hasValue = sensorValid;
if (!espSystem.telemetry().append(espSystem.telemetryTimestamp(), &reading, 1))
    Serial.println(espSystem.telemetry().lastError());
```

The viewer pages through indexed SQL queries. Its **SQL reports** control
submits a selected read-only statement to `POST /api/telemetry/sql` using the
form field `sql`. The accepted statements are advertised by the series endpoint.
They show the latest 20 observations, up to 32 series, and the highest record ID
pruned. The endpoint requires management credentials. Values are strings or NULL
in these reports so 64-bit integers survive browser JSON parsing.

The recorder opens `/littlefs/telemetry.db` without formatting. Schema version 1
uses 4 KiB pages, a 64-page maximum, and FULL synchronous rollback journaling.
Above 2,048 samples it removes the oldest 128 and advances the pruning cursor in
the same transaction. Record IDs survive pruning and reboot. Physical journal
headroom and power-loss behavior still require verification on the target.

## Temporary Wi-Fi radio suspension

Some hardware peripherals share resources with the Wi-Fi driver. On the classic ESP32,
ADC2 is one example: a single-read ADC2 operation can fail while the Wi-Fi driver is
running. Applications that only need an occasional sample can use the managed
suspend/resume API rather than taking ownership of Wi-Fi themselves:

```cpp
if (espSystem.suspendWifi()) {
    // The Wi-Fi radio is stopped here. Do the short ADC2 acquisition.
    const bool sampled = sensors.sampleAdc2WhileWifiOff(settings);

    // Always request reconnection, even if the sensor read failed.
    const bool reconnectRequested = espSystem.resumeWifi();
}
```

`suspendWifi()` is available only when `manageWifi=true`, the station is connected,
and the interface is in STA-only mode. AP and AP+STA modes are refused because
disabling STA alone would leave the access point radio active. It returns false during
OTA checks, while an update is available or being installed, or while the new image
awaits boot-health confirmation. The Wi-Fi credentials
are retained; the normal reconnect service is held while suspended and resumes using
the stored credentials. A successful `resumeWifi()` means reconnection was requested,
not that an IP address has already been assigned.

When System owns mDNS (`manageMdns=true`), the responder is stopped during suspension
and started again after station reconnection. If the application owns mDNS
(`manageMdns=false`), that application remains responsible for its responder lifecycle.
A radio pause drops active LAN connections; do not use it during an OTA upload or other
long-lived network transaction. Keep the pause short and use it for occasional sampling,
not a high-rate polling loop.


## First-boot / bootstrap workflow

1. Copy `bootstrap/wifi-ota/include/secrets.h.example` to `secrets.h`.
2. Put the Wi-Fi credentials and OTA browser credentials in `secrets.h`.
3. Build and flash `bootstrap/wifi-ota/` once over USB.
4. Open `http://esp32-ota.local:8080/` (or `http://<device-ip>:8080/`).
5. Future firmware images that retain this system layer can be uploaded over Wi-Fi at the management port (8080 by default).
6. USB remains the recovery path, but it is not part of the normal development/deployment loop.

The Wi-Fi credentials and local OTA browser credentials are persisted in NVS. A later
project can omit them and reuse the stored values. This is what allows the one-time bootstrap
image to hand off to unrelated application firmware without embedding the network password in
every project. The credentials are not encrypted by this
project; this is intended for a trusted home/workshop device, not an exposed hostile system.

## Separate management endpoint

ESP System runs its own HTTP server on `SystemConfig::managementPort` (default `8080`), independently of any web server in the application. The default URL is `http://<device-hostname>.local:8080/`; the update page is `/update`. The system advertises an `_esp-system._tcp` DNS-SD service for the management port rather than claiming the application's ordinary HTTP endpoint is on port 80. Set `enableManagement = false` to disable this server, or choose another nonzero port. If the application already calls `MDNS.begin()` for the same hostname, set `manageMdns = false` so System adds its DNS-SD service to the existing responder instead of initializing mDNS again.

The management server is intentionally separate at the HTTP-server level, not a separate security boundary. It shares the device and LAN. Basic authentication over plain HTTP is suitable only for a trusted network.

## Bootstrap versus application template

- `bootstrap/wifi-ota/` is the minimal image intended for the one-time USB flash on a virgin board.
- `templates/wifi-application/` is the starting point for new application repositories. It builds the application together with ESP System as one firmware image.

The bootstrap is replaced by the first real application OTA; it does not remain resident underneath it. Each subsequent application must retain the ESP System dependency and OTA partition layout. A new application's own HTTP server can use port 80 without merging routes with the system's management server.

## Local browser OTA

The independent management server (default port 8080) exposes the `/update` page, which accepts an ESP32 application `.bin` image. The upload writes the inactive
OTA slot using Arduino-ESP32's `Update` implementation and schedules a reboot after the HTTP
handler returns. The existing application remains
intact during the transfer.

The update page uses HTTP Basic Auth. This is **not** encryption: credentials and firmware travel unencrypted over HTTP. Do not expose the management port to the public Internet or an untrusted network. Change the example credentials before flashing. HTTPS and signed firmware are separate future security improvements; the current SHA-256 check detects accidental corruption but does not authenticate who created a firmware image.

## Trying device-pull updates locally

Build a firmware `.bin`, place it in a small release directory, and generate a manifest:

```text
python tools/make_manifest.py firmware.bin \
  --product minimal-wifi-ota \
  --version 0.2.0 \
  --hardware generic-esp32 \
  --base-url http://192.168.1.50:8000/ \
  --notes "Test OTA release"
```

Then serve that directory on the LAN:

```text
python tools/serve_updates.py . --port 8000
```

Point `UPDATE_MANIFEST_URL` at the resulting `manifest.json`. The device discovers the release periodically but does not install it automatically; installation is initiated from the authenticated management page.

## Device-pull OTA

The device can periodically request a JSON manifest such as:

```json
{
  "product": "minimal-wifi-ota",
  "version": "0.2.0",
  "hardware": "generic-esp32",
  "url": "http://192.168.1.50:8000/firmware.bin",
  "size": 1048576,
  "sha256": "...",
  "notes": "Example release"
}
```

The update source discovers the candidate; `OtaManager` checks product, hardware, and
version; the common installer writes and verifies it. Remote manifests require an explicit product and hardware identifier, a positive image size, and a valid hexadecimal SHA-256 digest. A plain HTTP hash is integrity checking, not authentication against a malicious
server; use HTTPS and later signed releases for Internet-hosted deployment.

HTTPS is supported when a root CA PEM is supplied in the system configuration. No
certificate-pinning shortcut is used.

## Rollback

Arduino-ESP32 currently has an application startup verification hook. This library overrides
the weak default so that the system can defer confirmation until after a configurable delay.
If the health check fails, the ESP marks the new image invalid and reboots to the previous
working image.

The application can provide:

```cpp
espSystem.setHealthCheck([] {
    return app.selfTestPassed();
});
```

For hardware with real safety constraints:

```cpp
espSystem.setPreUpdateCheck([] {
    return compressor.isOff() && sensors.areHealthy();
});
```

If neither callback is supplied, a successfully running boot is enough to confirm the image.

## Partition tables

`partitions/ota_4mb.csv` and `partitions/ota_8mb.csv` provide two application slots.
They do not assume that the slots consume exactly half of flash; their sizes are explicit in
the partition CSV.

Both standard layouts reserve a 64 KiB `data,coredump` partition for flash-based core dumps.
The 4 MiB layout is approximately:

```text
NVS / OTA metadata
ota_0       1.875 MiB
ota_1       1.875 MiB
filesystem  0.125 MiB
coredump    0.0625 MiB
```

The 8 MiB layout preserves the same 64 KiB coredump partition and allocates more space to the
application slots and filesystem. CI checks both root layouts and the copies included in the
standalone application template, and rejects tables without coredump storage.

An optional `ota_4mb_sqlite.csv` profile is also provided for constrained local telemetry
buffers. It keeps dual-slot OTA but reduces each application slot to 1.6875 MiB and expands
LittleFS to 512 KiB. This is an alternative profile, not the default: use it only after verifying
that the complete application image fits in **both** OTA slots with margin. A 256 KiB SQLite
database target is a design ceiling, not a guarantee of 256 KiB usable capacity; journal,
metadata, filesystem overhead and free-space reserve must be measured on the actual workload.
The existing `ota_4mb.csv` remains unchanged for applications that need the larger 1.875 MiB
slots or do not need the larger filesystem.

A partition CSV is used when flashing/building a partition table; an ordinary application `.bin`
OTA does not write a new table. If a table needs to change on an already provisioned board, schedule
a partition-table reflash with a recovery path. The new 4 MiB table allocates the final 64 KiB of
the previous filesystem region to coredump storage, so any existing filesystem data in that region
must not be assumed to survive the layout change.

## Git dependency model

A project can depend on a tagged release from GitHub:

```ini
lib_deps =
    https://github.com/haleypearse/esp-system.git#v0.2.0
```

During local development the included example uses the repository itself as a dependency.
Pin project dependencies to tags/releases for reproducible builds. Do not track `main` for
deployed firmware.

## Future transports

`UpdateSource` deliberately describes *where firmware bytes come from* separately from how
they are installed. A future Zigbee implementation can therefore become:

```text
Zigbee OTA cluster -> ZigbeeUpdateSource -> OtaManager -> ESP OTA
```

without changing application code or the flash/rollback machinery.

## AI-assisted development

The intended invariant is:

> Every deployable application retains the ESP System dependency and an OTA-capable partition table.

Future projects should begin from `templates/wifi-application/` and modify the application layer rather than copying OTA code into the application. `docs/OTA_INTEGRATION.md` is written as a compact
contract for subsequent AI-assisted modifications.

## Current scope / deliberate omissions

Not implemented yet:

- Zigbee OTA transport
- fleet/device registry
- automatic cloud release rollout
- production Secure Boot / key provisioning
- anti-rollback security version policy
- resumable multi-boot OTA downloads
- automatic configuration migration beyond exposing a schema version

Those are intentionally outside v0.2.0. The interfaces are chosen so they can be added later.

## Release process

For a tagged project release, build the application, keep the `.bin` artifact, and record the
`esp-system` dependency version in `platformio.ini`. For a device-pull release, put the image
and generated manifest in the update repository/server. Do not point deployed projects at the
`main` branch of this repository.

The included GitHub Action builds both the Wi-Fi bootstrap and the application template against the checked-out library source, then validates the update tools and partition-table bounds. Device-specific application repositories can use the same pattern.


### PlatformIO public headers

The library's public headers currently live under `src/` alongside their
implementation files. `library.json` therefore sets `build.includeDir` to
`src` and explicitly lists the public telemetry headers. When adding a public
header that an application includes directly, update the manifest's `headers`
list as well; otherwise PlatformIO may compile the System library itself while
an application cannot resolve that nested include.

The SQLite management console provides authenticated LittleFS listing, text preview, download, and explicit format at `/filesystem`. Enable `CONFIG_LITTLEFS_FLUSH_FILE_EVERY_WRITE=y` in the active IDF configuration so SQLite sees the current file size between writes. If schema initialization fails and SQLite reports corruption, the recorder preserves the original database and starts `telemetry-recovered.db`.
