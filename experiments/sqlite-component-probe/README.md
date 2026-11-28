# SQLite component probe

This is an isolated build and runtime smoke-test project. It does not change the
normal ESP System, cold-storage, or application-template PlatformIO environments.

The probe combines:

- Pioarduino Espressif 32 platform 55.03.313;
- Arduino-ESP32 3.3.13 as an ESP-IDF component;
- ESP-IDF 5.5.6, selected and matched by that platform release;
- `chunlinboss/esp_sqlite3` 0.3.3 with the MINIMAL profile;
- the `joltwallet/littlefs` VFS component mounted on the existing ESP System 8 MiB filesystem partition.

The smoke test mounts LittleFS without formatting, opens a SQLite database using
the rollback-journal DELETE mode and FULL synchronous setting, creates a typed
table, inserts a record containing a JSON extension, exercises JSON validity,
runs `PRAGMA integrity_check`, and closes the database.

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
partition. It only establishes that the selected component, framework, Arduino
LittleFS VFS mount, and basic SQLite operations can be built and exercised together.
