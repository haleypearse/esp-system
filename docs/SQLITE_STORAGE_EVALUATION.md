# SQLite storage evaluation

**Status:** Preferred first storage prototype; not yet an approved production dependency or frozen schema.

## Recommendation

Prototype SQLite behind a backend-neutral telemetry storage interface. Keep the application-facing API typed and bounded; do not make application code issue SQL directly. SQLite is attractive because its relational model, indexes, transactions, and familiar query language fit the intended time-range navigation and diagnostics use cases. It is also a standard, independently inspectable database format.

This is a preference for the first database experiment, not a commitment to put every device on SQLite. The schema and device integration remain subject to footprint, filesystem, power-loss, and framework-compatibility measurements.

## Proposed logical tables

The accompanying `docs/sqlite/telemetry_schema_prototype.sql` is an illustrative first schema. It is deliberately small and provisional.

| Table | Role |
|---|---|
| `series` | Stable series IDs, machine keys, labels, units, type, semantic kind, aggregation policy, descriptor version, optional metadata |
| `numeric_observations` | Floating-point gauge readings and other real-valued observations |
| `integer_observations` | Integer-valued readings and cumulative counters |
| `state_transitions` | Boolean/enum values recorded when a state changes, rather than repeatedly writing an unchanged state |
| `events` | Structured system/application events with severity, code, source and optional payload |
| `log_entries` | Operational diagnostic messages, separately rate-limited and retained from domain events |
| `clock_anchors` | Monotonic-to-UTC clock mappings, including uncertainty, for samples acquired before UTC was valid |
| `schema_migrations` | Applied schema version and migration history |

This is one table per generic storage shape, not one table per sensor or application. A cold-storage temperature and a solar-lamp panel temperature use the same numeric table, distinguished by `series_id`.

A later implementation can add type-specific aggregate tables, such as numeric buckets with count/quality counts, first/last, min/max and timestamps, mean, M2, coverage and maximum gap. The portable aggregation core remains independent of SQLite; it should not be replaced with SQL `AVG()` over raw data when that would lose mergeable statistics or acquisition-quality semantics.

## JSON extensibility

Use nullable JSON text columns as an extension mechanism, not as the primary value model:

- `series.metadata_json` for infrequently changed calibration, provenance, configuration and display metadata;
- `extensions_json` on typed observations for uncommon acquisition-specific fields;
- `events.payload_json` and `log_entries.context_json` for event/log-specific context.

The high-frequency value, timestamp, quality, sequence, severity and source fields remain typed SQL columns. Most extension columns should be NULL. SQLite stores NULL with no value payload, although each column still has a small record-header cost. JSON text is preferable initially to depending on JSONB or SQLite JSON functions, because older embedded SQLite builds may omit JSON extensions. The application validates and interprets these JSON values.

Do not use JSON keys for ordinary time-range filtering, series selection, quality filtering or ordering; those should use indexed columns.

## Time and duplicate handling

Every observation carries `monotonic_ms` and `boot_id`; `utc_ms` is nullable. Monotonic time is only comparable within a boot/session. A later clock synchronization can be recorded in `clock_anchors` without rewriting the original observation. When UTC is known at acquisition, store it directly and retain the monotonic value as well.

A source sequence is optional. A partial unique index on `(series_id, boot_id, source_sequence)` rejects duplicate acquisitions when the source supplies a sequence; a row without a sequence is not deduplicated on that basis. Cached values must not be appended as new samples.

## Access and query boundary

The intended layering is:

```text
Application acquisition / System diagnostics
                |
        typed telemetry API
                |
        query specification
                |
      TelemetryStore interface
                |
        SQLiteStore backend
                |
        LittleFS database file
```

Applications submit typed observations and descriptors. The viewer/API turns bounded request parameters into a query specification and uses prepared statements with bound parameters. Never accept arbitrary SQL from an HTTP request or expose the database connection to an application page. This preserves a stable storage-independent API and avoids turning the management page into a SQL console.

The first device implementation should have one serialized database owner (or one mutex-protected connection), short prepared-statement transactions, and bounded result sets. Batch ordinary samples to reduce commit frequency; allow selected important events to request an immediate commit.

## Journaling, recovery and write policy

Start by testing SQLite's rollback-journal mode on the actual LittleFS VFS. Do not enable WAL merely because it is often faster on desktop/server systems: WAL depends on working shared-memory and locking operations in the VFS and introduces a separate WAL lifecycle/checkpoint concern. Enable it only after those operations are explicitly supported and power-failure-tested.

Start with conservative cache limits and short transactions. Benchmark `synchronous=FULL` against `NORMAL` with the actual filesystem, power supply and write cadence. Verify that SQLite's sync calls have the intended durability through the ESP32 VFS/LittleFS stack. A successful SQL commit is not a substitute for a deliberate recovery test.

Schema migrations must be versioned and transactional. An invalid/corrupt database must trigger diagnostics and a recovery/export path, not automatic LittleFS formatting. Keep a free-space reserve; do not allow the database or rollback journal to consume the space needed for filesystem recovery.

## Flash allocation

The repository's current partition tables already provide two very different storage budgets:

- **4 MiB profile:** 128 KiB filesystem, with 1.875 MiB OTA slots. Treat this as suitable for configuration, small logs or a short ring buffer—not as the initial target for a useful SQLite telemetry history.
- **8 MiB profile:** 1.5 MiB filesystem, with approximately 3.19 MiB per OTA slot. This is the sensible first target for an on-device SQLite benchmark, provided the physical flash is actually 8 MiB and the complete firmware remains within each OTA slot.

Do not resize the 4 MiB profile just to make SQLite fit. A larger flash part or external storage is preferable to silently sacrificing OTA rollback headroom. The 8 MiB layout should still reserve roughly 15–20% of the filesystem for journals, compaction/recovery and ordinary filesystem overhead; validate this from measured database growth rather than treating the nominal partition size as usable database capacity.

## Framework and component compatibility

There is a concrete compatibility boundary in the current application configuration. The Wi-Fi application template uses PlatformIO `espressif32 ^6.12.0` with `framework = arduino`; that build uses Arduino-ESP32 2.0.17 based on ESP-IDF 4.4.7. The newer `chunlinboss/esp_sqlite3` Component Registry package (currently 0.3.3) requires ESP-IDF 5.5 or later, so it is not a drop-in dependency for the current build. It is a third-party component hosted in the Espressif Component Registry, not a core ESP-IDF component.

A viable framework-upgrade route is now available. The community-maintained Pioarduino platform release `55.03.313` pairs Arduino-ESP32 3.3.13 with ESP-IDF 5.5.6, satisfying the SQLite component's declared minimum. The current isolated PlatformIO probe first tests the SQLite component on a classic ESP32 under ESP-IDF 5.5.6, using the managed `joltwallet/littlefs` VFS component. This isolates database and filesystem compatibility before testing Arduino integration. A separate Arduino 3.x mixed-framework build will follow if the ESP-IDF-only probe succeeds. Both remain separate from production application configuration. Pioarduino is a community-maintained PlatformIO platform rather than the official PlatformIO Espressif32 platform, so adopting it is a framework/toolchain decision that must be validated across the complete System and application codebase.

The official PlatformIO Espressif32 8.0.0 release also ships Arduino-ESP32 3.3.12 based on ESP-IDF 5.5.5, but its default ESP-IDF framework package is IDF 6.1. In our first mixed-framework probe, the advertised optional IDF 5.5.5 package coordinate did not resolve from the PlatformIO registry. The Pioarduino release currently provides the more explicit matched Arduino/IDF combination for this experiment.

Its published measurements are useful as a warning about scale, not as a prediction for our boards: the SQLite component maintainer reports a MINIMAL static-library footprint of roughly 432 KiB and an example firmware around 648 KiB on an ESP32-C5 / ESP-IDF 6.1 configuration, and recommends 8 MiB or more for an integrated application. Those figures need to be reproduced on our actual classic ESP32, C6 and S3 targets before drawing conclusions.

The older Arduino SQLite library is easier to add through `lib_deps`, but its own documentation says file locking is not implemented. That makes it a poor choice for the persistent telemetry database, where rollback-journal correctness and recovery matter. Older ESP-IDF ports also exist, but their SQLite versions and locking/recovery implementations are less attractive than validating the newer component on a supported IDF.

The preferred sequence is:
1. build and inspect the isolated matched Pioarduino + SQLite + LittleFS probe;
2. if it builds, flash a non-production test device and exercise database creation, reopen, transactions, low-space behaviour and reset recovery;
3. assess the changes required to migrate ESP System and the cold-storage app from Arduino 2.x/IDF 4.4 to Arduino 3.x/IDF 5.5;
4. only then decide whether to adopt the new toolchain, carry a backport of the component, or retain a custom append-only backend behind the same storage interface.

Do not silently upgrade the framework as part of the telemetry change. Arduino-core and ESP-IDF changes affect the entire device project and deserve their own build/hardware validation.

## First validation sequence

1. Run the prototype schema and representative parameterized queries against a host SQLite build.
2. Generate synthetic cold-storage-like and solar-lamp-like histories. Measure database pages, indexes, JSON extension cost, retention/compaction cost, and point-query latency.
3. Build a minimal target smoke test against the current toolchain and at least one newer-toolchain candidate. Record firmware size, peak heap/stack, cache use, transaction latency and flash writes.
4. Test LittleFS recovery after reset/power removal during inserts, journal rollback, retention deletion and migration. Run `PRAGMA integrity_check` after recovery.
5. Only then decide whether SQLite is the default device backend, whether WAL is safe, and what retention profile fits the 8 MiB partition.

## Decision boundary

The preferred direction is now **SQLite as the first database prototype**, behind a storage-independent API. The following remain open until measured: exact schema and indexes, selected SQLite port/version, supported framework version, journal mode, cache size, write batching, production retention profile, and whether small-flash devices should use a reduced ring logger or a different backend.

## References

- [SQLite database file format](https://www.sqlite.org/fileformat2.html) — row records use a compact serial-type header; a `NULL` column has no value-body bytes, although its serial type still appears in the row header.
- [SQLite write-ahead logging](https://www.sqlite.org/wal.html) — WAL's concurrency and sequential-I/O benefits, plus its shared-memory and same-host requirements.
- [ESP-IDF filesystem considerations](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-guides/file-system-considerations.html) — LittleFS power-failure resilience and wear-levelling characteristics.
- [Espressif Component Registry: chunlinboss/esp_sqlite3](https://components.espressif.com/components/chunlinboss/esp_sqlite3) — the third-party component's declared IDF compatibility and maintainer-published footprint measurements.
- [PlatformIO espressif32 6.12.0 release](https://github.com/platformio/platform-espressif32/releases/tag/v6.12.0) — framework versions associated with the current template's pinned platform series.
- [ESP-IDF SQLite port by nopnop2002](https://github.com/nopnop2002/esp32-idf-sqlite3) — an older community port whose target compatibility and omitted SQLite features require review.
