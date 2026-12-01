#!/usr/bin/env python3
"""Host-side contract test for the SQL migrations embedded in the C probe."""

from __future__ import annotations

import ast
import re
import sqlite3
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "src" / "main.c"
SEED_BOOT_ID = 0x51A7E001
UTC_BASE_MS = 1_764_000_000_000


def extract_migrations() -> list[tuple[int, str]]:
    source = SOURCE.read_text(encoding="utf-8")
    match = re.search(
        r"static const esp_sqlite3_migration_t kMigrations\[\] = \{(.*?)\n\};",
        source,
        flags=re.DOTALL,
    )
    if not match:
        raise RuntimeError("Could not locate kMigrations in main.c")

    migrations: list[tuple[int, str]] = []
    for block_match in re.finditer(
        r"\{\s*(\d+)\s*,(.*?)\n\s*\}",
        match.group(1),
        flags=re.DOTALL,
    ):
        version = int(block_match.group(1))
        block = block_match.group(2)
        literals = [
            ast.literal_eval(line.strip())
            for line in block.splitlines()
            if line.strip().startswith('"') and line.strip().endswith('"')
        ]
        sql = "".join(literals)
        if not sql.strip():
            raise RuntimeError(f"Migration {version} has no SQL")
        migrations.append((version, sql))

    if not migrations:
        raise RuntimeError("No SQL migrations were extracted")
    return migrations


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def main() -> None:
    migrations = extract_migrations()
    versions = [version for version, _ in migrations]
    require(versions == sorted(set(versions)), "Migration versions must be unique and increasing")
    require(versions == [1, 2], f"Expected schema migrations [1, 2], got {versions}")

    db = sqlite3.connect(":memory:")
    db.execute("PRAGMA foreign_keys=ON")

    # Simulate a database created under v1, containing data before migration v2.
    db.executescript(migrations[0][1])
    db.execute("PRAGMA user_version=1")
    db.execute(
        "INSERT INTO series "
        "(id,key,name,unit,value_type,kind,aggregation) "
        "VALUES(2,'probe.temperature.b','Probe temperature B','degC',0,0,0)"
    )
    db.execute(
        "INSERT INTO numeric_observations "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags) "
        "VALUES(2,?,0,?,0,20.5,0)",
        (UTC_BASE_MS, SEED_BOOT_ID),
    )

    db.executescript(migrations[1][1])
    db.execute("PRAGMA user_version=2")
    require(db.execute("PRAGMA user_version").fetchone()[0] == 2,
            "Schema version did not advance to 2")
    require(db.execute(
        "SELECT value FROM numeric_observations WHERE series_id=2"
    ).fetchone()[0] == 20.5, "v2 migration lost an existing v1 observation")

    # The seed fixture is repeatable and must not duplicate rows across boots.
    db.executemany(
        "INSERT OR IGNORE INTO series "
        "(id,key,name,unit,value_type,kind,aggregation,metadata_json) "
        "VALUES(?,?,?,?,?,?,?,?)",
        [
            (1, "probe.temperature.a", "Probe A", "degC", 0, 0, 0, '{"kind":"gauge"}'),
            (2, "probe.temperature.b", "Probe B", "degC", 0, 0, 0, '{"kind":"gauge"}'),
            (3, "probe.temperature.c", "Probe C", "degC", 0, 0, 0, '{"kind":"gauge"}'),
            (4, "probe.temperature.d", "Probe D", "degC", 0, 0, 0, '{"kind":"gauge"}'),
            (5, "probe.compressor.state", "Compressor", "bool", 3, 1, 1,
             '{"semantics":"state-transition"}'),
            (6, "probe.controller.mode", "Mode", "enum", 4, 1, 3,
             '{"semantics":"integer-observation"}'),
        ],
    )

    fixture_sql = (
        "INSERT OR IGNORE INTO numeric_observations "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags) "
        "VALUES(?,?,?,?,?,?,0)"
    )
    for series_id in range(1, 5):
        db.executemany(
            fixture_sql,
            [
                (
                    series_id,
                    UTC_BASE_MS + i * 1000,
                    i * 1000,
                    SEED_BOOT_ID,
                    i,
                    18.0 + series_id * 0.5 + i * 0.01,
                )
                for i in range(256)
            ],
        )

    # A valid monotonic observation with no wall-clock time must be representable.
    db.execute(
        "INSERT OR IGNORE INTO numeric_observations "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags) "
        "VALUES(1,NULL,999000,?,999,22.5,64)",
        (SEED_BOOT_ID,),
    )

    for _boot in range(2):
        db.executemany(
            "INSERT OR IGNORE INTO numeric_observations "
            "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags) "
            "VALUES(?,?,?,?,?,?,0)",
            [
                (series_id, UTC_BASE_MS + i * 1000, i * 1000,
                 SEED_BOOT_ID, i, 18.0 + series_id * 0.5 + i * 0.01)
                for series_id in range(1, 5)
                for i in range(256)
            ],
        )

    fixture_count = db.execute(
        "SELECT COUNT(*) FROM numeric_observations "
        "WHERE series_id=2 AND boot_id=?",
        (SEED_BOOT_ID,),
    ).fetchone()[0]
    require(fixture_count == 256,
            f"Idempotent fixture count should be 256, got {fixture_count}")

    range_count = db.execute(
        "SELECT COUNT(*) FROM numeric_observations "
        "WHERE series_id=2 AND boot_id=? AND utc_ms>=? AND utc_ms<?",
        (SEED_BOOT_ID, UTC_BASE_MS + 64_000, UTC_BASE_MS + 128_000),
    ).fetchone()[0]
    require(range_count == 64, f"Indexed time range should return 64, got {range_count}")

    # A current boot commits the boot ledger and unlike observation categories together.
    current_boot = 0x21A7E002
    mono = 12345
    db.execute(
        "INSERT INTO boot_sessions "
        "(boot_id,started_utc_ms,started_monotonic_ms,reset_reason,firmware_build,extensions_json) "
        "VALUES(?,NULL,?,?,?,?)",
        (current_boot, mono, 1, "host-schema-test",
         '{"wall_clock":"unsynchronized"}'),
    )
    db.executemany(
        "INSERT INTO numeric_observations "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags,extensions_json) "
        "VALUES(?,NULL,?,?,0,?,?,?)",
        [
            (
                series_id,
                mono,
                current_boot,
                None if series_id == 4 else 20.0 + series_id * 0.25,
                64 | (1 if series_id == 4 else 0),
                '{"sample":"boot-marker","valid":false}'
                if series_id == 4 else '{"sample":"boot-marker","valid":true}',
            )
            for series_id in range(1, 5)
        ],
    )
    db.execute(
        "INSERT INTO integer_observations "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags,extensions_json) "
        "VALUES(6,NULL,?,?,0,1,64,'{" + '"encoding":"integer-enum"' + "}')",
        (mono, current_boot),
    )
    db.execute(
        "INSERT INTO state_transitions "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags,extensions_json) "
        "VALUES(5,NULL,?,?,0,0,64,'{" + '"transition":"initial-state"' + "}')",
        (mono, current_boot),
    )
    db.execute(
        "INSERT INTO events "
        "(event_id,code,severity,utc_ms,monotonic_ms,boot_id,source_id,sequence,payload_json) "
        "VALUES(1,100,1,NULL,?,?,1,0,'{" + '"name":"probe_boot"' + "}')",
        (mono, current_boot),
    )

    counts = (
        db.execute("SELECT COUNT(*) FROM boot_sessions WHERE boot_id=?", (current_boot,)).fetchone()[0],
        db.execute("SELECT COUNT(*) FROM numeric_observations WHERE boot_id=?", (current_boot,)).fetchone()[0],
        db.execute("SELECT COUNT(*) FROM integer_observations WHERE boot_id=?", (current_boot,)).fetchone()[0],
        db.execute("SELECT COUNT(*) FROM state_transitions WHERE boot_id=?", (current_boot,)).fetchone()[0],
        db.execute("SELECT COUNT(*) FROM events WHERE boot_id=?", (current_boot,)).fetchone()[0],
    )
    require(counts == (1, 4, 1, 1, 1), f"Unexpected typed boot records: {counts}")

    invalid_values = db.execute(
        "SELECT COUNT(*) FROM numeric_observations "
        "WHERE boot_id=? AND value IS NULL AND (quality_flags & 1) != 0",
        (current_boot,),
    ).fetchone()[0]
    require(invalid_values == 1, "Expected one NULL numeric value marked Invalid")

    # A NULL numeric value without the Invalid quality bit must be rejected.
    try:
        db.execute(
            "INSERT INTO numeric_observations "
            "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags) "
            "VALUES(1,NULL,?,?,99,NULL,64)",
            (mono, current_boot),
        )
        raise AssertionError("NULL numeric value without Invalid quality was accepted")
    except sqlite3.IntegrityError:
        pass

    # Series descriptor metadata must also remain valid JSON.
    try:
        db.execute(
            "INSERT INTO series "
            "(id,key,name,unit,value_type,kind,aggregation,metadata_json) "
            "VALUES(7,'probe.bad.metadata','Bad metadata','-',0,0,0,'not-json')"
        )
        raise AssertionError("Invalid series metadata JSON was accepted")
    except sqlite3.IntegrityError:
        pass

    # Event source sequence numbers are unique within a boot.
    try:
        db.execute(
            "INSERT INTO events "
            "(event_id,code,severity,utc_ms,monotonic_ms,boot_id,source_id,sequence,payload_json) "
            "VALUES(1,101,1,NULL,?,?,1,0,'{}')",
            (mono, current_boot),
        )
        raise AssertionError("Duplicate event source sequence was accepted")
    except sqlite3.IntegrityError:
        pass

    # UTC may be absent; when present, a clock anchor maps it to monotonic time.
    db.execute(
        "INSERT INTO clock_anchors "
        "(boot_id,monotonic_ms,utc_ms,uncertainty_ms,source_id,quality_flags) "
        "VALUES(?,?,?,?,?,0)",
        (current_boot, mono + 1000, UTC_BASE_MS + 1_000_000, 250, 1),
    )

    try:
        db.execute(
            "INSERT INTO numeric_observations "
            "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags) "
            "VALUES(2,?,0,?,0,99.0,0)",
            (UTC_BASE_MS, SEED_BOOT_ID),
        )
        raise AssertionError("Duplicate (series_id, boot_id, sequence) was accepted")
    except sqlite3.IntegrityError:
        pass

    try:
        db.execute(
            "INSERT INTO events "
            "(event_id,code,severity,utc_ms,monotonic_ms,boot_id,source_id,sequence,payload_json) "
            "VALUES(1,101,1,NULL,?,?,1,1,'not-json')",
            (mono, current_boot),
        )
        raise AssertionError("Invalid JSON payload was accepted")
    except sqlite3.IntegrityError:
        pass

    db.commit()
    db.execute("BEGIN")
    db.execute(
        "INSERT INTO events "
        "(event_id,code,severity,utc_ms,monotonic_ms,boot_id,source_id,sequence,payload_json) "
        "VALUES(1,102,1,NULL,?,?,1,2,'{}')",
        (mono + 1, current_boot),
    )
    db.rollback()
    rolled_back = db.execute(
        "SELECT COUNT(*) FROM events WHERE boot_id=? AND code=102",
        (current_boot,),
    ).fetchone()[0]
    require(rolled_back == 0, "Rolled-back event unexpectedly persisted")

    integrity = db.execute("PRAGMA integrity_check").fetchone()[0]
    require(integrity == "ok", f"SQLite integrity_check returned {integrity!r}")

    print(
        "SQLite schema contract passed: migrations, v1 data preservation, "
        "idempotent fixture, time range, typed observations, JSON checks, "
        "sequence uniqueness, transaction rollback and integrity_check"
    )


if __name__ == "__main__":
    main()
