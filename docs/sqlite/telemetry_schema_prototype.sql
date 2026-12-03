-- PROTOTYPE ONLY: provisional schema sketch for host-side evaluation.
-- Not yet a production migration or a frozen on-flash contract.
-- SQLite connections must also execute PRAGMA foreign_keys = ON.

CREATE TABLE schema_migrations (
    version INTEGER PRIMARY KEY,
    applied_utc_ms INTEGER,
    description TEXT NOT NULL
);

CREATE TABLE series (
    series_id INTEGER PRIMARY KEY CHECK (series_id BETWEEN 1 AND 65535),
    series_key TEXT NOT NULL UNIQUE,
    descriptor_version INTEGER NOT NULL CHECK (descriptor_version > 0),
    value_type INTEGER NOT NULL CHECK (value_type BETWEEN 0 AND 4),
    series_kind INTEGER NOT NULL CHECK (series_kind BETWEEN 0 AND 3),
    aggregation_kind INTEGER NOT NULL,
    label TEXT NOT NULL,
    unit TEXT,
    source_key TEXT,
    metadata_json TEXT
);

CREATE TABLE numeric_observations (
    observation_id INTEGER PRIMARY KEY,
    series_id INTEGER NOT NULL REFERENCES series(series_id),
    utc_ms INTEGER,
    monotonic_ms INTEGER NOT NULL CHECK (monotonic_ms >= 0),
    boot_id INTEGER NOT NULL,
    source_sequence INTEGER,
    value REAL NOT NULL,
    quality_flags INTEGER NOT NULL DEFAULT 0,
    uncertainty REAL,
    uncertainty_kind INTEGER,
    extensions_json TEXT
);
CREATE INDEX idx_numeric_series_utc
    ON numeric_observations(series_id, utc_ms, observation_id);
CREATE INDEX idx_numeric_series_boot_mono
    ON numeric_observations(series_id, boot_id, monotonic_ms, observation_id);
CREATE UNIQUE INDEX idx_numeric_source_sequence
    ON numeric_observations(series_id, boot_id, source_sequence)
    WHERE source_sequence IS NOT NULL;

CREATE TABLE integer_observations (
    observation_id INTEGER PRIMARY KEY,
    series_id INTEGER NOT NULL REFERENCES series(series_id),
    utc_ms INTEGER,
    monotonic_ms INTEGER NOT NULL CHECK (monotonic_ms >= 0),
    boot_id INTEGER NOT NULL,
    source_sequence INTEGER,
    value INTEGER NOT NULL,
    quality_flags INTEGER NOT NULL DEFAULT 0,
    extensions_json TEXT
);
CREATE INDEX idx_integer_series_utc
    ON integer_observations(series_id, utc_ms, observation_id);
CREATE INDEX idx_integer_series_boot_mono
    ON integer_observations(series_id, boot_id, monotonic_ms, observation_id);
CREATE UNIQUE INDEX idx_integer_source_sequence
    ON integer_observations(series_id, boot_id, source_sequence)
    WHERE source_sequence IS NOT NULL;

CREATE TABLE state_transitions (
    transition_id INTEGER PRIMARY KEY,
    series_id INTEGER NOT NULL REFERENCES series(series_id),
    utc_ms INTEGER,
    monotonic_ms INTEGER NOT NULL CHECK (monotonic_ms >= 0),
    boot_id INTEGER NOT NULL,
    source_sequence INTEGER,
    state_value INTEGER NOT NULL,
    quality_flags INTEGER NOT NULL DEFAULT 0,
    extensions_json TEXT
);
CREATE INDEX idx_state_series_utc
    ON state_transitions(series_id, utc_ms, transition_id);
CREATE INDEX idx_state_series_boot_mono
    ON state_transitions(series_id, boot_id, monotonic_ms, transition_id);
CREATE UNIQUE INDEX idx_state_source_sequence
    ON state_transitions(series_id, boot_id, source_sequence)
    WHERE source_sequence IS NOT NULL;

CREATE TABLE events (
    event_id INTEGER PRIMARY KEY,
    series_id INTEGER NOT NULL REFERENCES series(series_id),
    utc_ms INTEGER,
    monotonic_ms INTEGER NOT NULL CHECK (monotonic_ms >= 0),
    boot_id INTEGER NOT NULL,
    source_key TEXT,
    event_code INTEGER NOT NULL,
    severity INTEGER NOT NULL,
    payload_json TEXT
);
CREATE INDEX idx_events_series_utc
    ON events(series_id, utc_ms, event_id);
CREATE INDEX idx_events_boot_mono
    ON events(boot_id, monotonic_ms, event_id);

CREATE TABLE log_entries (
    log_id INTEGER PRIMARY KEY,
    utc_ms INTEGER,
    monotonic_ms INTEGER NOT NULL CHECK (monotonic_ms >= 0),
    boot_id INTEGER NOT NULL,
    level INTEGER NOT NULL,
    component TEXT NOT NULL,
    message_code INTEGER,
    message TEXT,
    context_json TEXT
);
CREATE INDEX idx_logs_utc ON log_entries(utc_ms, log_id);
CREATE INDEX idx_logs_boot_mono
    ON log_entries(boot_id, monotonic_ms, log_id);

CREATE TABLE clock_anchors (
    boot_id INTEGER NOT NULL,
    monotonic_ms INTEGER NOT NULL CHECK (monotonic_ms >= 0),
    utc_ms INTEGER NOT NULL,
    uncertainty_ms INTEGER,
    source INTEGER,
    PRIMARY KEY (boot_id, monotonic_ms)
);
