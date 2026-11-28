# SQLite component probe

This is an isolated ESP-IDF build and runtime smoke-test project. It does not
change the normal ESP System, cold-storage, or application-template PlatformIO
environments.

The probe combines:

- Pioarduino Espressif 32 platform 55.03.313;
- ESP-IDF 5.5.6 on a classic ESP32 target;
- `chunlinboss/esp_sqlite3` 0.3.3 with the MINIMAL profile;
- `joltwallet/littlefs` 1.23.3, mounted through its ESP-IDF POSIX VFS;
- the existing ESP System 8 MiB partition table.

The smoke test mounts LittleFS without formatting, opens a SQLite database using
rollback-journal DELETE mode and FULL synchronous setting, creates a typed table,
inserts a record containing a JSON extension, exercises SQLite JSON validity,
runs `PRAGMA integrity_check`, and closes the database.

This first pass deliberately omits Arduino. Its purpose is to establish the
SQLite + LittleFS combination on the classic ESP32 before testing the separate
Arduino 3.x integration path. Pioarduino's Arduino 3.3.13 / IDF 5.5.6 pairing
remains the candidate for that later integration test.

## Build

From the repository root:

```sh
pio run -d experiments/sqlite-component-probe
```

After building, flash only a board with verified 8 MiB flash:

```sh
pio run -d experiments/sqlite-component-probe -t upload
pio device monitor -b 115200
```

Expected serial marker:

```
SQLITE_LITTLEFS_PROBE_PASS
```

This smoke test does not establish performance, long-term flash wear, physical
power-loss durability, or compatibility with the current 4 MiB production
partition. It only establishes that the selected SQLite component, ESP-IDF,
LittleFS POSIX VFS and basic SQLite operations can be built and exercised
together.
