# ESP System SQLite storage probe

This is an isolated PlatformIO experiment, not yet the production ESP System
storage backend. It evaluates a current SQLite VFS and LittleFS combination
without changing the Arduino application template, release dependencies, or
Cold Storage firmware.

## Why a separate project

The production ESP System library currently builds as an Arduino library.
The candidate `chunlinboss/esp_sqlite3` component requires ESP-IDF 5.5 or
newer. PlatformIO's `espressif32@8.0.0` provides an ESP-IDF 6.1 environment,
so this probe uses PlatformIO with the native ESP-IDF framework. This preserves
PlatformIO as the build/deployment tool while allowing the database component
to be evaluated against its supported SDK range.

This is deliberately not an immediate migration of the existing application to
Arduino-ESP32 3.x or 4.x. Once the component and VFS are validated, we can
decide whether to use Arduino as an ESP-IDF component, move selected services
to native IDF, or use another backend.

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
not yet a replacement for any installed device partition table. Changing an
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
4. Inserts four test series and a repeatable batch of numeric observations.
5. Queries an indexed time interval and verifies the exact row count.
6. Stores one observation with NULL UTC to exercise pre-clock-sync semantics.
7. Closes and reopens the database, runs `integrity_check`, then repeats the
   range query.
8. Reports database size and LittleFS usage over the serial console.

The test batch is recreated on each boot; this keeps the probe deterministic.
It is not a retention or power-interruption benchmark.

## What this does and does not prove

A successful PlatformIO CI build verifies compilation and linking for the
classic ESP32 and C3 architecture targets. It does not prove runtime behaviour
on those chips. The SQLite component's own published hardware tests are on
ESP32-C5; classic ESP32 and C3 still need physical board testing.

After the build succeeds, the next validation is to run the probe on the
classic ESP32 board and, ideally, one C3. Then extend it with sustained writes,
reset-during-transaction, database-full, repeated reopen, and power-removal
tests. Do not adopt the component for production based solely on this smoke
test.

The production storage layer should remain behind a backend-neutral interface.
The portable telemetry types in `src/telemetry` remain the semantic contract;
this experiment is only evaluating one persistence implementation.
