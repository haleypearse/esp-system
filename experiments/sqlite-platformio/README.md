# ESP System SQLite storage probe

This is an isolated PlatformIO experiment, not yet the production ESP System
storage backend. It evaluates a current SQLite VFS and LittleFS combination
without changing the Arduino application template, release dependencies, or
Cold Storage firmware.

## Why a separate project

The production ESP System library currently builds as an Arduino library.
The candidate `chunlinboss/esp_sqlite3` component declares ESP-IDF 5.5+ and
publishes validation on ESP-IDF 5.5.4 and 6.1. PlatformIO's
`espressif32@8.0.0` provides an ESP-IDF 6.1 environment, so this probe uses
PlatformIO with the native ESP-IDF framework. The project manifest requires
the tested baseline of IDF 5.5.4 rather than unnecessarily pinning the
component to IDF 6.1.

This is deliberately not an immediate migration of the existing application to
a newer Arduino core. A promising follow-up is a PlatformIO hybrid environment
with `framework = arduino, espidf`, using Arduino as an ESP-IDF component. That
could retain the Arduino application API while making ESP-IDF Component Manager
dependencies available. It is a framework migration and is not validated by
this native-IDF probe; it should be a separate compile/test gate before
modifying Cold Storage.

## Targets

| Environment | Target | Flash profile | Purpose |
|---|---|---:|---|
| `esp32_sqlite_8mb` | Classic ESP32 DevKit | 8 MB | Dual-OTA layout, 2.5 MB per app slot, about 2.875 MB LittleFS |
| `esp32c3_sqlite_8mb` | ESP32-C3 DevKitM-1 | 8 MB | Same partition geometry, checks RISC-V target build |
| `esp32c3_sqlite_4mb` | ESP32-C3 DevKitM-1 | 4 MB | Single-app laboratory layout, checks a small-flash target |

The 4 MB C3 profile is a laboratory layout with one factory app partition;
it is **not** an OTA deployment layout and does not establish that a complete
Wi-Fi/OTA application plus SQLite fits in a 4 MB dual-slot design. Many C3
SuperMini boards have 4 MB flash, but module variants differ. Verify the
physical flash size before selecting an environment.

The 8 MB partition layout deliberately allocates 2.5 MB to each OTA app slot,
about 2.875 MB to LittleFS, and 64 KB to core dumps. It is a candidate profile,
not yet a replacement for any installed device partition table.

The PlatformIO environments also layer in target-specific ESP-IDF defaults:
`CONFIG_ESPTOOLPY_FLASHSIZE_8MB` for both 8 MiB environments and
`CONFIG_ESPTOOLPY_FLASHSIZE_4MB` for the 4 MiB C3 environment. This is distinct
from selecting a partition CSV or setting the PlatformIO upload flash size:
the ESP-IDF image header must agree with the actual device flash. CI checks the
generated per-environment sdkconfig so a mismatch cannot silently pass.

The shared sdkconfig defaults explicitly enable `CONFIG_VFS_SUPPORT_DIR`.
The LittleFS component exposes its POSIX `ftruncate()` adapter only when this
option is enabled; SQLite's VFS uses `ftruncate()` for database and journal
file truncation. The same CI check verifies this option so the filesystem
adapter cannot accidentally be built without that operation. The runtime
probe runs `VACUUM` and checks the SQLite VFS counters for successful
`fsync()` and `ftruncate()` calls. Changing an
installed partition table requires a wired/full-flash migration and a recovery
path; an ordinary app OTA does not change it.

## Build

Install PlatformIO Core, then from the repository root:

```sh
pio run -d experiments/sqlite-platformio -e esp32_sqlite_8mb
pio run -d experiments/sqlite-platformio -e esp32c3_sqlite_8mb
pio run -d experiments/sqlite-platformio -e esp32c3_sqlite_4mb
```

The ESP-IDF Component Manager resolves the pinned SQLite and LittleFS
dependencies from `src/idf_component.yml`. The SQLite component is pinned
rather than tracking a moving branch.

## Flash and run

**This experiment has its own partition tables and a disposable LittleFS
partition labelled `storage`. Do not flash it onto a device containing data
that must be retained.** The probe formats only that labelled partition when
it cannot be mounted. Use a board with a verified flash size and retain a
known-good USB recovery setup.

For example:

```sh
pio run -d experiments/sqlite-platformio -e esp32_sqlite_8mb -t upload
pio device monitor -b 115200
```

On boot the probe:

1. Mounts the dedicated LittleFS partition at `/db`.
2. Initializes SQLite with a 4 KiB page size, 8 KiB page cache,
   rollback-journal (`DELETE`) mode and `synchronous=FULL`.
3. Applies schema version 1 using `PRAGMA user_version` migrations.
4. Applies schema version 2, adding boot sessions, integer observations,
   state transitions, discrete events, clock anchors and sparse JSON extension
   fields. The schema is split by observation semantics rather than putting
   unlike data into one wide table.
5. Inserts a deterministic fixture using prepared statements in one
   transaction. A partial unique index on (series, boot, sequence) makes the
   fixture idempotent: rows are never deleted or duplicated on later boots.
6. Records a new boot session, four numeric observations, one integer
   observation, one state transition and one event in a single transaction.
   These have monotonic time and a boot ID but NULL UTC because this isolated
   probe does not synchronize a wall clock.
7. Verifies the indexed time-range query, typed record counts, valid JSON,
   NULL timestamp behaviour, explicitly invalid NULL values and rejection of
   duplicate numeric and event sequence numbers.
8. Runs `VACUUM` to exercise SQLite file truncation; records the VFS read/write,
   `fsync`, `ftruncate` and lock counters.
9. Closes and reopens the database, runs `integrity_check`, then repeats the
   queries and reports SQLite pragmas, database size, LittleFS usage, SQLite
   allocator statistics and free heap.

Do not erase flash between runs. Each new boot should append one boot-session
record and its associated observations while preserving the original fixture.
This gives a straightforward manual persistence test: upload once, note the
boot count, power-cycle the board without erasing flash, and verify that the
boot count increments while the fixture count remains 256 for each numeric
series. This still does not emulate abrupt power removal during a write.

## What this does and does not prove

A successful PlatformIO CI build verifies compilation and linking for the
classic ESP32 and C3 architecture targets. It does not prove runtime behaviour
on those chips. The SQLite component's own published hardware tests are on
ESP32-C5; classic ESP32 and C3 still need physical board testing.

An earlier compile matrix built all three profiles before the image-header
flash-size check was added. It measured application images of about 686 KB for
the classic ESP32 and 754 KB for the C3; the 4 MB C3 laboratory app partition
is 2 MiB. Those builds emitted ESP-IDF warnings that the configured image
header still selected 2 MB, so their size figures are preliminary and do not
constitute final 4/8 MiB validation. The corrected per-environment sdkconfig
selection and host schema contract test pass in CI. The firmware probe checks
VFS sync and truncate counters when actually run on a board; that physical
runtime validation remains outstanding.

The next validation is physical execution on the classic ESP32 and a C3, then
repeated power cycles without erase. After that, add a controlled reset during
an open transaction, database-full behaviour, longer sustained writes and
actual power-removal tests. Do not adopt the component for production based
solely on CI compilation or this functional smoke test.

The production storage layer should remain behind a backend-neutral interface.
The portable telemetry types in `src/telemetry` remain the semantic contract;
this experiment is only evaluating one persistence implementation.
