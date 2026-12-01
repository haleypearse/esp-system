#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_sqlite3.h"
#include "esp_sqlite3_vfs.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "sqlite3.h"

static const char *TAG = "sqlite_probe";

static const int64_t kUtcBaseMs = INT64_C(1764000000000);
static const int64_t kRangeStartMs = INT64_C(1764000064000);
static const int64_t kRangeEndMs = INT64_C(1764000128000);
static const int64_t kExpectedRangeRows = 64;
static const uint32_t kSeedBootId = UINT32_C(0x51A7E001);
static const uint16_t kInvalidValueFlag = (uint16_t)(1u << 0);
static const uint16_t kTimeUncertainFlag = (uint16_t)(1u << 6);

static const esp_sqlite3_migration_t kMigrations[] = {
    {
        1,
        "CREATE TABLE series ("
        "  id INTEGER PRIMARY KEY,"
        "  key TEXT NOT NULL UNIQUE,"
        "  name TEXT NOT NULL,"
        "  unit TEXT NOT NULL,"
        "  value_type INTEGER NOT NULL,"
        "  kind INTEGER NOT NULL,"
        "  aggregation INTEGER NOT NULL,"
        "  metadata_json TEXT CHECK (metadata_json IS NULL OR json_valid(metadata_json))"
        ");"
        "CREATE TABLE numeric_observations ("
        "  id INTEGER PRIMARY KEY,"
        "  series_id INTEGER NOT NULL REFERENCES series(id),"
        "  utc_ms INTEGER,"
        "  monotonic_ms INTEGER NOT NULL,"
        "  boot_id INTEGER NOT NULL,"
        "  sequence INTEGER,"
        "  value REAL,"
        "  quality_flags INTEGER NOT NULL DEFAULT 0,"
        "  CHECK (utc_ms IS NULL OR utc_ms >= 0),"
        "  CHECK (value IS NOT NULL OR (quality_flags & 1) != 0)"
        ");"
        "CREATE INDEX idx_numeric_utc "
        "  ON numeric_observations(series_id, utc_ms, id);"
        "CREATE INDEX idx_numeric_monotonic "
        "  ON numeric_observations(series_id, boot_id, monotonic_ms);"
    },
    {
        2,
        "ALTER TABLE numeric_observations ADD COLUMN extensions_json TEXT "
        "  CHECK (extensions_json IS NULL OR json_valid(extensions_json));"
        "CREATE UNIQUE INDEX uq_numeric_sequence "
        "  ON numeric_observations(series_id, boot_id, sequence) "
        "  WHERE sequence IS NOT NULL;"
        "CREATE TABLE boot_sessions ("
        "  boot_id INTEGER PRIMARY KEY,"
        "  started_utc_ms INTEGER,"
        "  started_monotonic_ms INTEGER NOT NULL,"
        "  reset_reason INTEGER NOT NULL,"
        "  firmware_build TEXT NOT NULL,"
        "  extensions_json TEXT CHECK (extensions_json IS NULL OR json_valid(extensions_json))"
        ");"
        "CREATE TABLE integer_observations ("
        "  id INTEGER PRIMARY KEY,"
        "  series_id INTEGER NOT NULL REFERENCES series(id),"
        "  utc_ms INTEGER,"
        "  monotonic_ms INTEGER NOT NULL,"
        "  boot_id INTEGER NOT NULL,"
        "  sequence INTEGER,"
        "  value INTEGER,"
        "  quality_flags INTEGER NOT NULL DEFAULT 0,"
        "  extensions_json TEXT CHECK (extensions_json IS NULL OR json_valid(extensions_json)),"
        "  CHECK (value IS NOT NULL OR (quality_flags & 1) != 0)"
        ");"
        "CREATE UNIQUE INDEX uq_integer_sequence "
        "  ON integer_observations(series_id, boot_id, sequence) "
        "  WHERE sequence IS NOT NULL;"
        "CREATE INDEX idx_integer_utc "
        "  ON integer_observations(series_id, utc_ms, id);"
        "CREATE TABLE state_transitions ("
        "  id INTEGER PRIMARY KEY,"
        "  series_id INTEGER NOT NULL REFERENCES series(id),"
        "  utc_ms INTEGER,"
        "  monotonic_ms INTEGER NOT NULL,"
        "  boot_id INTEGER NOT NULL,"
        "  sequence INTEGER,"
        "  value INTEGER,"
        "  quality_flags INTEGER NOT NULL DEFAULT 0,"
        "  extensions_json TEXT CHECK (extensions_json IS NULL OR json_valid(extensions_json)),"
        "  CHECK (value IS NOT NULL OR (quality_flags & 1) != 0)"
        ");"
        "CREATE UNIQUE INDEX uq_state_sequence "
        "  ON state_transitions(series_id, boot_id, sequence) "
        "  WHERE sequence IS NOT NULL;"
        "CREATE INDEX idx_state_time "
        "  ON state_transitions(series_id, utc_ms, id);"
        "CREATE TABLE events ("
        "  id INTEGER PRIMARY KEY,"
        "  event_id INTEGER NOT NULL,"
        "  code INTEGER NOT NULL,"
        "  severity INTEGER NOT NULL,"
        "  utc_ms INTEGER,"
        "  monotonic_ms INTEGER NOT NULL,"
        "  boot_id INTEGER NOT NULL,"
        "  source_id INTEGER NOT NULL,"
        "  sequence INTEGER,"
        "  payload_json TEXT CHECK (payload_json IS NULL OR json_valid(payload_json))"
        ");"
        "CREATE INDEX idx_events_utc "
        "  ON events(utc_ms, id);"
        "CREATE INDEX idx_events_boot "
        "  ON events(boot_id, monotonic_ms);"
        "CREATE UNIQUE INDEX uq_event_sequence "
        "  ON events(source_id, boot_id, sequence) "
        "  WHERE sequence IS NOT NULL;"
        "CREATE TABLE clock_anchors ("
        "  id INTEGER PRIMARY KEY,"
        "  boot_id INTEGER NOT NULL REFERENCES boot_sessions(boot_id),"
        "  monotonic_ms INTEGER NOT NULL,"
        "  utc_ms INTEGER NOT NULL,"
        "  uncertainty_ms INTEGER NOT NULL,"
        "  source_id INTEGER NOT NULL,"
        "  quality_flags INTEGER NOT NULL DEFAULT 0,"
        "  UNIQUE(boot_id, monotonic_ms)"
        ");"
    }
};

#define RETURN_IF_ERROR(expr)                          \
    do {                                                \
        const esp_err_t _err = (expr);                  \
        if (_err != ESP_OK) {                           \
            ESP_LOGE(TAG, "%s failed: %s", #expr,      \
                     esp_err_to_name(_err));             \
            return _err;                                \
        }                                               \
    } while (0)

static esp_err_t step_done(esp_sqlite3_t *db, sqlite3_stmt *stmt)
{
    const int rc = esp_sqlite3_step(stmt);
    if (rc == SQLITE_DONE) return ESP_OK;

    ESP_LOGE(TAG, "SQL step failed: %s (%d)",
             sqlite3_errmsg(esp_sqlite3_handle(db)), rc);
    return esp_sqlite3_rc_to_esp_err(rc);
}

static esp_err_t finish_statement(sqlite3_stmt *stmt, esp_err_t prior_error)
{
    const esp_err_t close_error = esp_sqlite3_finalize(stmt);
    return prior_error == ESP_OK ? close_error : prior_error;
}

static esp_err_t mount_storage(void)
{
    const esp_vfs_littlefs_conf_t fs_config = {
        .base_path = "/db",
        .partition_label = "storage",
        // Disposable, separately partitioned laboratory filesystem only.
        // Production storage must never format itself after a mount error.
        .format_if_mount_failed = true,
        .read_only = false,
        .dont_mount = false,
        .grow_on_mount = true
    };

    esp_err_t err = esp_vfs_littlefs_register(&fs_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LittleFS mount failed: %s", esp_err_to_name(err));
        return err;
    }

    size_t total_bytes = 0;
    size_t used_bytes = 0;
    RETURN_IF_ERROR(esp_littlefs_info("storage", &total_bytes, &used_bytes));

    ESP_LOGI(TAG, "LittleFS mounted: total=%u used=%u free=%u bytes",
             (unsigned)total_bytes,
             (unsigned)used_bytes,
             (unsigned)(total_bytes - used_bytes));
    return ESP_OK;
}

static esp_err_t open_database(esp_sqlite3_t **out_db)
{
    RETURN_IF_ERROR(esp_sqlite3_init());

    esp_sqlite3_config_t config;
    esp_sqlite3_config_init(&config);
    config.path = "/db/telemetry.db";
    config.create = true;
    config.page_size = 4096;
    config.cache_size_kib = 8;
    config.journal_mode = ESP_SQLITE3_JOURNAL_DELETE;
    config.synchronous = ESP_SQLITE3_SYNC_FULL;
    config.foreign_keys = true;
    config.temp_store_memory = true;
    config.auto_optimize = false;

    const esp_err_t err = esp_sqlite3_open(&config, out_db);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SQLite open failed: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t apply_schema(esp_sqlite3_t *db)
{
    RETURN_IF_ERROR(esp_sqlite3_migrate(
        db, kMigrations, sizeof(kMigrations) / sizeof(kMigrations[0])));

    RETURN_IF_ERROR(esp_sqlite3_exec(
        db,
        "INSERT OR IGNORE INTO series "
        "(id,key,name,unit,value_type,kind,aggregation,metadata_json) VALUES"
        "(1,'probe.temperature.a','Probe temperature A','degC',0,0,0,"
        " '{\"source\":\"sqlite-platformio-probe\"}'),"
        "(2,'probe.temperature.b','Probe temperature B','degC',0,0,0,"
        " '{\"source\":\"sqlite-platformio-probe\"}'),"
        "(3,'probe.temperature.c','Probe temperature C','degC',0,0,0,"
        " '{\"source\":\"sqlite-platformio-probe\"}'),"
        "(4,'probe.temperature.d','Probe temperature D','degC',0,0,0,"
        " '{\"source\":\"sqlite-platformio-probe\"}'),"
        "(5,'probe.compressor.state','Compressor state','bool',3,1,1,"
        " '{\"semantics\":\"state-transition\"}'),"
        "(6,'probe.controller.mode','Controller mode','enum',4,1,3,"
        " '{\"semantics\":\"integer-observation\"}');"));

    int version = 0;
    RETURN_IF_ERROR(esp_sqlite3_get_user_version(db, &version));
    ESP_LOGI(TAG, "schema user_version=%d", version);
    if (version != 2) {
        ESP_LOGE(TAG, "unexpected schema version");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t bind_sample(sqlite3_stmt *stmt,
                             int series_id,
                             bool utc_valid,
                             int64_t utc_ms,
                             int64_t monotonic_ms,
                             uint32_t boot_id,
                             int64_t sequence,
                             double value,
                             uint16_t quality_flags)
{
    esp_err_t err = esp_sqlite3_bind_int(stmt, 1, series_id);
    if (err != ESP_OK) return err;

    err = utc_valid
        ? esp_sqlite3_bind_int64(stmt, 2, utc_ms)
        : esp_sqlite3_bind_null(stmt, 2);
    if (err != ESP_OK) return err;

    err = esp_sqlite3_bind_int64(stmt, 3, monotonic_ms);
    if (err != ESP_OK) return err;

    err = esp_sqlite3_bind_int64(stmt, 4, (int64_t)boot_id);
    if (err != ESP_OK) return err;

    err = esp_sqlite3_bind_int64(stmt, 5, sequence);
    if (err != ESP_OK) return err;

    err = esp_sqlite3_bind_double(stmt, 6, value);
    if (err != ESP_OK) return err;

    return esp_sqlite3_bind_int(stmt, 7, (int)quality_flags);
}

static esp_err_t insert_seed_batch(esp_sqlite3_t *db)
{
    static const char *kInsertSql =
        "INSERT OR IGNORE INTO numeric_observations "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags) "
        "VALUES(?,?,?,?,?,?,?)";

    esp_err_t err = esp_sqlite3_begin(db);
    if (err != ESP_OK) return err;

    sqlite3_stmt *stmt = NULL;
    err = esp_sqlite3_prepare(db, kInsertSql, &stmt);
    if (err != ESP_OK) {
        (void)esp_sqlite3_rollback(db);
        return err;
    }

    const int64_t start_us = esp_timer_get_time();
    uint32_t inserted_rows = 0;
    uint32_t already_present_rows = 0;
    for (int series_id = 1; series_id <= 4; ++series_id) {
        for (int i = 0; i < 256; ++i) {
            err = bind_sample(
                stmt,
                series_id,
                true,
                kUtcBaseMs + (int64_t)i * 1000,
                (int64_t)i * 1000,
                kSeedBootId,
                i,
                18.0 + (double)series_id * 0.5 + (double)i * 0.01,
                0);
            if (err != ESP_OK) goto finalize_rollback;

            err = step_done(db, stmt);
            if (err != ESP_OK) goto finalize_rollback;
            if (sqlite3_changes(esp_sqlite3_handle(db)) == 1) {
                ++inserted_rows;
            } else {
                ++already_present_rows;
            }

            err = esp_sqlite3_reset(stmt);
            if (err != ESP_OK) goto finalize_rollback;
            err = esp_sqlite3_clear_bindings(stmt);
            if (err != ESP_OK) goto finalize_rollback;
        }
    }

    // This is a stable fixture row representing a valid monotonic observation
    // captured before wall-clock synchronization.
    err = bind_sample(stmt, 1, false, 0, 999000,
                      kSeedBootId, 999, 22.5, kTimeUncertainFlag);
    if (err != ESP_OK) goto finalize_rollback;
    err = step_done(db, stmt);
    if (err != ESP_OK) goto finalize_rollback;
    if (sqlite3_changes(esp_sqlite3_handle(db)) == 1) {
        ++inserted_rows;
    } else {
        ++already_present_rows;
    }

    err = finish_statement(stmt, ESP_OK);
    stmt = NULL;
    if (err != ESP_OK) goto rollback;

    err = esp_sqlite3_commit(db);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "seed commit failed: %s", esp_sqlite3_errmsg(db));
        (void)esp_sqlite3_rollback(db);
        return err;
    }

    ESP_LOGI(TAG, "seed fixture: inserted=%" PRIu32 " already_present=%" PRIu32
                   " elapsed=%" PRId64 " ms (idempotent; no rows deleted)",
             inserted_rows, already_present_rows,
             (esp_timer_get_time() - start_us) / 1000);
    return ESP_OK;

finalize_rollback:
    if (stmt != NULL) {
        (void)finish_statement(stmt, ESP_OK);
        stmt = NULL;
    }
rollback:
    (void)esp_sqlite3_rollback(db);
    return err;
}

static esp_err_t make_boot_id(esp_sqlite3_t *db, uint32_t *out_boot_id)
{
    static const char *sql =
        "SELECT 1 FROM boot_sessions WHERE boot_id=? LIMIT 1";

    // A 32-bit boot ID is sufficient for the current portable telemetry type,
    // but check the retained ledger so a random collision cannot merge two
    // monotonic clock domains.
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        const uint32_t candidate = esp_random();
        if (candidate == 0 || candidate == kSeedBootId) continue;

        sqlite3_stmt *stmt = NULL;
        esp_err_t err = esp_sqlite3_prepare(db, sql, &stmt);
        if (err != ESP_OK) return err;

        err = esp_sqlite3_bind_int64(stmt, 1, (int64_t)candidate);
        if (err != ESP_OK) return finish_statement(stmt, err);

        const int rc = esp_sqlite3_step(stmt);
        const bool already_used = (rc == SQLITE_ROW);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
            return finish_statement(stmt, esp_sqlite3_rc_to_esp_err(rc));
        }

        err = finish_statement(stmt, ESP_OK);
        if (err != ESP_OK) return err;

        if (!already_used) {
            *out_boot_id = candidate;
            return ESP_OK;
        }
    }

    ESP_LOGE(TAG, "could not allocate a unique 32-bit boot ID");
    return ESP_ERR_INVALID_STATE;
}

static esp_err_t insert_boot_session(esp_sqlite3_t *db,
                                     uint32_t boot_id,
                                     int64_t monotonic_ms)
{
    static const char *sql =
        "INSERT INTO boot_sessions "
        "(boot_id,started_utc_ms,started_monotonic_ms,reset_reason,firmware_build,extensions_json) "
        "VALUES(?,NULL,?,?,?,?)";

    sqlite3_stmt *stmt = NULL;
    esp_err_t err = esp_sqlite3_prepare(db, sql, &stmt);
    if (err != ESP_OK) return err;

    err = esp_sqlite3_bind_int64(stmt, 1, (int64_t)boot_id);
    if (err == ESP_OK) err = esp_sqlite3_bind_int64(stmt, 2, monotonic_ms);
    if (err == ESP_OK) err = esp_sqlite3_bind_int(stmt, 3, (int)esp_reset_reason());
    if (err == ESP_OK) err = esp_sqlite3_bind_text(stmt, 4, "sqlite-probe-v2");
    if (err == ESP_OK) {
        err = esp_sqlite3_bind_text(
            stmt, 5, "{\"clock\":\"unsynchronized\",\"profile\":\"minimal\"}");
    }
    if (err == ESP_OK) err = step_done(db, stmt);
    return finish_statement(stmt, err);
}

static esp_err_t insert_boot_numeric_samples(esp_sqlite3_t *db,
                                             uint32_t boot_id,
                                             int64_t monotonic_ms)
{
    static const char *sql =
        "INSERT INTO numeric_observations "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags,extensions_json) "
        "VALUES(?,NULL,?,?,?,?,?,?)";

    sqlite3_stmt *stmt = NULL;
    esp_err_t err = esp_sqlite3_prepare(db, sql, &stmt);
    if (err != ESP_OK) return err;

    for (int series_id = 1; series_id <= 4; ++series_id) {
        err = esp_sqlite3_bind_int(stmt, 1, series_id);
        if (err == ESP_OK) err = esp_sqlite3_bind_int64(stmt, 2, monotonic_ms);
        if (err == ESP_OK) err = esp_sqlite3_bind_int64(stmt, 3, (int64_t)boot_id);
        if (err == ESP_OK) err = esp_sqlite3_bind_int(stmt, 4, 0);
        if (err == ESP_OK) {
            err = (series_id == 4)
                ? esp_sqlite3_bind_null(stmt, 5)
                : esp_sqlite3_bind_double(stmt, 5, 20.0 + (double)series_id * 0.25);
        }
        const uint16_t quality_flags = kTimeUncertainFlag |
            ((series_id == 4) ? kInvalidValueFlag : 0);
        if (err == ESP_OK) err = esp_sqlite3_bind_int(stmt, 6, quality_flags);
        if (err == ESP_OK) {
            err = esp_sqlite3_bind_text(
                stmt, 7, (series_id == 4)
                    ? "{\"sample\":\"boot-marker\",\"wall_clock\":false,\"valid\":false}"
                    : "{\"sample\":\"boot-marker\",\"wall_clock\":false,\"valid\":true}");
        }
        if (err == ESP_OK) err = step_done(db, stmt);
        if (err != ESP_OK) break;

        err = esp_sqlite3_reset(stmt);
        if (err == ESP_OK) err = esp_sqlite3_clear_bindings(stmt);
        if (err != ESP_OK) break;
    }
    return finish_statement(stmt, err);
}

static esp_err_t insert_boot_integer_observation(esp_sqlite3_t *db,
                                                 uint32_t boot_id,
                                                 int64_t monotonic_ms)
{
    static const char *sql =
        "INSERT INTO integer_observations "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags,extensions_json) "
        "VALUES(6,NULL,?,?,0,1,?,?)";

    sqlite3_stmt *stmt = NULL;
    esp_err_t err = esp_sqlite3_prepare(db, sql, &stmt);
    if (err != ESP_OK) return err;

    err = esp_sqlite3_bind_int64(stmt, 1, monotonic_ms);
    if (err == ESP_OK) err = esp_sqlite3_bind_int64(stmt, 2, (int64_t)boot_id);
    if (err == ESP_OK) err = esp_sqlite3_bind_int(stmt, 3, kTimeUncertainFlag);
    if (err == ESP_OK) {
        err = esp_sqlite3_bind_text(stmt, 4, "{\"encoding\":\"integer-enum\"}");
    }
    if (err == ESP_OK) err = step_done(db, stmt);
    return finish_statement(stmt, err);
}

static esp_err_t insert_boot_state_transition(esp_sqlite3_t *db,
                                              uint32_t boot_id,
                                              int64_t monotonic_ms)
{
    static const char *sql =
        "INSERT INTO state_transitions "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags,extensions_json) "
        "VALUES(5,NULL,?,?,0,0,?,?)";

    sqlite3_stmt *stmt = NULL;
    esp_err_t err = esp_sqlite3_prepare(db, sql, &stmt);
    if (err != ESP_OK) return err;

    err = esp_sqlite3_bind_int64(stmt, 1, monotonic_ms);
    if (err == ESP_OK) err = esp_sqlite3_bind_int64(stmt, 2, (int64_t)boot_id);
    if (err == ESP_OK) err = esp_sqlite3_bind_int(stmt, 3, kTimeUncertainFlag);
    if (err == ESP_OK) {
        err = esp_sqlite3_bind_text(stmt, 4, "{\"transition\":\"initial-state\"}");
    }
    if (err == ESP_OK) err = step_done(db, stmt);
    return finish_statement(stmt, err);
}

static esp_err_t insert_boot_event(esp_sqlite3_t *db,
                                   uint32_t boot_id,
                                   int64_t monotonic_ms)
{
    static const char *sql =
        "INSERT INTO events "
        "(event_id,code,severity,utc_ms,monotonic_ms,boot_id,source_id,sequence,payload_json) "
        "VALUES(1,100,1,NULL,?,?,1,0,?)";

    sqlite3_stmt *stmt = NULL;
    esp_err_t err = esp_sqlite3_prepare(db, sql, &stmt);
    if (err != ESP_OK) return err;

    err = esp_sqlite3_bind_int64(stmt, 1, monotonic_ms);
    if (err == ESP_OK) err = esp_sqlite3_bind_int64(stmt, 2, (int64_t)boot_id);
    if (err == ESP_OK) {
        err = esp_sqlite3_bind_text(
            stmt, 3, "{\"name\":\"probe_boot\",\"message\":\"database opened\"}");
    }
    if (err == ESP_OK) err = step_done(db, stmt);
    return finish_statement(stmt, err);
}

static esp_err_t record_current_boot(esp_sqlite3_t *db, uint32_t *out_boot_id)
{
    uint32_t boot_id = 0;
    esp_err_t err = make_boot_id(db, &boot_id);
    if (err != ESP_OK) return err;
    const int64_t monotonic_ms = esp_timer_get_time() / 1000;

    err = esp_sqlite3_begin(db);
    if (err != ESP_OK) return err;

    err = insert_boot_session(db, boot_id, monotonic_ms);
    if (err == ESP_OK) err = insert_boot_numeric_samples(db, boot_id, monotonic_ms);
    if (err == ESP_OK) err = insert_boot_integer_observation(db, boot_id, monotonic_ms);
    if (err == ESP_OK) err = insert_boot_state_transition(db, boot_id, monotonic_ms);
    if (err == ESP_OK) err = insert_boot_event(db, boot_id, monotonic_ms);

    if (err != ESP_OK) {
        (void)esp_sqlite3_rollback(db);
        ESP_LOGE(TAG, "boot activity transaction rolled back: %s",
                 esp_sqlite3_errmsg(db));
        return err;
    }

    err = esp_sqlite3_commit(db);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "boot activity commit failed: %s", esp_sqlite3_errmsg(db));
        (void)esp_sqlite3_rollback(db);
        return err;
    }

    *out_boot_id = boot_id;
    ESP_LOGI(TAG, "recorded current boot_id=%" PRIu32
                   " monotonic_ms=%" PRId64,
             boot_id, monotonic_ms);
    return ESP_OK;
}

static esp_err_t verify_range_query(esp_sqlite3_t *db)
{
    static const char *sql =
        "SELECT COUNT(*), MIN(value), MAX(value) "
        "FROM numeric_observations "
        "WHERE series_id=? AND boot_id=? AND utc_ms>=? AND utc_ms<?";

    sqlite3_stmt *stmt = NULL;
    RETURN_IF_ERROR(esp_sqlite3_prepare(db, sql, &stmt));

    esp_err_t err = esp_sqlite3_bind_int(stmt, 1, 2);
    if (err == ESP_OK) err = esp_sqlite3_bind_int64(stmt, 2, (int64_t)kSeedBootId);
    if (err == ESP_OK) err = esp_sqlite3_bind_int64(stmt, 3, kRangeStartMs);
    if (err == ESP_OK) err = esp_sqlite3_bind_int64(stmt, 4, kRangeEndMs);
    if (err != ESP_OK) return finish_statement(stmt, err);

    const int rc = esp_sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        ESP_LOGE(TAG, "range query failed: %s (%d)",
                 sqlite3_errmsg(esp_sqlite3_handle(db)), rc);
        return finish_statement(stmt, esp_sqlite3_rc_to_esp_err(rc));
    }

    const int64_t row_count = sqlite3_column_int64(stmt, 0);
    const double minimum = sqlite3_column_double(stmt, 1);
    const double maximum = sqlite3_column_double(stmt, 2);
    err = finish_statement(stmt, ESP_OK);
    if (err != ESP_OK) return err;

    ESP_LOGI(TAG,
             "seed series 2 range [%" PRId64 ", %" PRId64 "): rows=%" PRId64
             " min=%.3f max=%.3f",
             kRangeStartMs, kRangeEndMs, row_count, minimum, maximum);

    if (row_count != kExpectedRangeRows) {
        ESP_LOGE(TAG, "range result mismatch: expected %" PRId64,
                 kExpectedRangeRows);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t verify_current_boot(esp_sqlite3_t *db, uint32_t boot_id)
{
    sqlite3_stmt *stmt = NULL;
    static const char *sql =
        "SELECT "
        " (SELECT COUNT(*) FROM boot_sessions WHERE boot_id=?),"
        " (SELECT COUNT(*) FROM numeric_observations WHERE boot_id=?),"
        " (SELECT COUNT(*) FROM integer_observations WHERE boot_id=?),"
        " (SELECT COUNT(*) FROM state_transitions WHERE boot_id=?),"
        " (SELECT COUNT(*) FROM events WHERE boot_id=?),"
        " (SELECT COUNT(*) FROM numeric_observations WHERE boot_id=? AND utc_ms IS NOT NULL),"
        " (SELECT COUNT(*) FROM numeric_observations "
        "  WHERE boot_id=? AND value IS NULL AND (quality_flags & 1) != 0)";

    RETURN_IF_ERROR(esp_sqlite3_prepare(db, sql, &stmt));

    esp_err_t err = ESP_OK;
    for (int i = 1; i <= 7 && err == ESP_OK; ++i) {
        err = esp_sqlite3_bind_int64(stmt, i, (int64_t)boot_id);
    }
    if (err != ESP_OK) return finish_statement(stmt, err);

    const int rc = esp_sqlite3_step(stmt);
    if (rc != SQLITE_ROW) return finish_statement(stmt, esp_sqlite3_rc_to_esp_err(rc));

    const int64_t sessions = sqlite3_column_int64(stmt, 0);
    const int64_t numeric = sqlite3_column_int64(stmt, 1);
    const int64_t integer = sqlite3_column_int64(stmt, 2);
    const int64_t states = sqlite3_column_int64(stmt, 3);
    const int64_t events = sqlite3_column_int64(stmt, 4);
    const int64_t utc_rows = sqlite3_column_int64(stmt, 5);
    const int64_t explicitly_invalid = sqlite3_column_int64(stmt, 6);

    err = finish_statement(stmt, ESP_OK);
    if (err != ESP_OK) return err;

    ESP_LOGI(TAG, "current boot records: sessions=%" PRId64
                   " numeric=%" PRId64 " integer=%" PRId64
                   " states=%" PRId64 " events=%" PRId64
                   " utc-backed=%" PRId64 " invalid-null-values=%" PRId64,
             sessions, numeric, integer, states, events, utc_rows, explicitly_invalid);

    if (sessions != 1 || numeric != 4 || integer != 1 ||
        states != 1 || events != 1 || utc_rows != 0 || explicitly_invalid != 1) {
        ESP_LOGE(TAG, "current-boot record verification failed");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t verify_persistence_counters(esp_sqlite3_t *db)
{
    int64_t seed_rows = 0;
    int64_t boot_count = 0;
    int64_t typed_rows = 0;

    RETURN_IF_ERROR(esp_sqlite3_query_int64(
        db,
        "SELECT COUNT(*) FROM numeric_observations "
        "WHERE series_id=2 AND boot_id=1369956353",
        &seed_rows));
    RETURN_IF_ERROR(esp_sqlite3_query_int64(
        db, "SELECT COUNT(*) FROM boot_sessions", &boot_count));
    RETURN_IF_ERROR(esp_sqlite3_query_int64(
        db,
        "SELECT (SELECT COUNT(*) FROM integer_observations) + "
        "(SELECT COUNT(*) FROM state_transitions) + "
        "(SELECT COUNT(*) FROM events)",
        &typed_rows));

    ESP_LOGI(TAG, "persisted counters: seed-series-2=%" PRId64
                   " prior/current boots=%" PRId64
                   " integer/state/event records=%" PRId64,
             seed_rows, boot_count, typed_rows);

    if (seed_rows != 256 || boot_count < 1 || typed_rows < 3) {
        ESP_LOGE(TAG, "persistent database counters are inconsistent");
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t verify_json_and_null_semantics(esp_sqlite3_t *db)
{
    int64_t invalid_json_rows = 0;
    int64_t pre_clock_rows = 0;

    RETURN_IF_ERROR(esp_sqlite3_query_int64(
        db,
        "SELECT "
        " (SELECT COUNT(*) FROM numeric_observations "
        "  WHERE extensions_json IS NOT NULL AND NOT json_valid(extensions_json)) + "
        " (SELECT COUNT(*) FROM events "
        "  WHERE payload_json IS NOT NULL AND NOT json_valid(payload_json))",
        &invalid_json_rows));
    RETURN_IF_ERROR(esp_sqlite3_query_int64(
        db,
        "SELECT COUNT(*) FROM numeric_observations "
        "WHERE boot_id=1369956353 AND utc_ms IS NULL",
        &pre_clock_rows));

    ESP_LOGI(TAG, "JSON validation errors=%" PRId64
                   " pre-clock observations=%" PRId64,
             invalid_json_rows, pre_clock_rows);
    if (invalid_json_rows != 0 || pre_clock_rows < 1) return ESP_FAIL;
    return ESP_OK;
}

static esp_err_t test_duplicate_sequence_rejection(esp_sqlite3_t *db)
{
    static const char *sql =
        "INSERT INTO numeric_observations "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags) "
        "VALUES(2,1764000000000,0,1369956353,0,99.0,0)";

    const esp_err_t begin_error = esp_sqlite3_begin(db);
    if (begin_error != ESP_OK) return begin_error;

    sqlite3_stmt *stmt = NULL;
    esp_err_t err = esp_sqlite3_prepare(db, sql, &stmt);
    if (err != ESP_OK) {
        (void)esp_sqlite3_rollback(db);
        return err;
    }

    const int rc = esp_sqlite3_step(stmt);
    (void)esp_sqlite3_finalize(stmt);
    (void)esp_sqlite3_rollback(db);

    if ((rc & 0xff) != SQLITE_CONSTRAINT) {
        ESP_LOGE(TAG, "duplicate sequence was not rejected (SQLite rc=%d)", rc);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "duplicate sequence correctly rejected (SQLite rc=%d)", rc);
    return ESP_OK;
}

static esp_err_t log_query_plan_row(void *context,
                                    sqlite3_stmt *stmt,
                                    int row_index)
{
    (void)context;
    const unsigned char *detail = sqlite3_column_text(stmt, 3);
    ESP_LOGI(TAG, "query plan row %d: %s",
             row_index, detail ? (const char *)detail : "(null)");
    return ESP_OK;
}

static esp_err_t inspect_storage(esp_sqlite3_t *db)
{
    int64_t database_bytes = 0;
    size_t total_bytes = 0;
    size_t used_bytes = 0;

    RETURN_IF_ERROR(esp_sqlite3_get_size(db, &database_bytes));
    RETURN_IF_ERROR(esp_littlefs_info("storage", &total_bytes, &used_bytes));

    ESP_LOGI(TAG,
             "database=%" PRId64 " bytes; LittleFS=%u/%u bytes used",
             database_bytes, (unsigned)used_bytes, (unsigned)total_bytes);

    int64_t synchronous = -1;
    int64_t page_size = -1;
    char journal_mode[16] = {0};
    RETURN_IF_ERROR(esp_sqlite3_query_int64(db, "PRAGMA synchronous", &synchronous));
    RETURN_IF_ERROR(esp_sqlite3_query_int64(db, "PRAGMA page_size", &page_size));
    RETURN_IF_ERROR(esp_sqlite3_query_text(
        db, "PRAGMA journal_mode", journal_mode, sizeof(journal_mode)));

    ESP_LOGI(TAG, "SQLite pragmas: journal_mode=%s synchronous=%" PRId64
                   " page_size=%" PRId64,
             journal_mode, synchronous, page_size);
    if (strcmp(journal_mode, "delete") != 0 || synchronous != 2 || page_size != 4096) {
        ESP_LOGE(TAG, "requested SQLite durability/storage pragmas were not applied");
        return ESP_FAIL;
    }

    esp_sqlite3_mem_stats_t memory = {0};
    RETURN_IF_ERROR(esp_sqlite3_get_mem_stats(&memory));
    ESP_LOGI(TAG,
             "SQLite memory: used=%" PRId64 " highwater=%" PRId64
             " pagecache_slots=%" PRId64 " pagecache_highwater=%" PRId64
             " pagecache_overflow=%" PRId64 " malloc_count=%" PRId64,
             memory.memory_used, memory.memory_highwater,
             memory.pagecache_used, memory.pagecache_highwater,
             memory.pagecache_overflow, memory.malloc_count);
    ESP_LOGI(TAG,
             "heap: free=%u minimum_free=%u internal_free=%u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)esp_get_minimum_free_heap_size(),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    esp_sqlite3_vfs_stats_t vfs = {0};
    esp_sqlite3_vfs_get_stats(&vfs);
    ESP_LOGI(TAG,
             "VFS: open_files=%" PRIu32 " opens=%" PRIu32
             " reads=%" PRIu32 " writes=%" PRIu32 " fsyncs=%" PRIu32
             " ftruncates=%" PRIu32 " lock_busy=%" PRIu32,
             vfs.open_files, vfs.total_opens, vfs.read_ops, vfs.write_ops,
             vfs.sync_ops, vfs.truncate_ops, vfs.lock_busy);
    ESP_LOGI(TAG,
             "VFS bytes: read=%" PRIu64 " written=%" PRIu64,
             vfs.bytes_read, vfs.bytes_written);
    if (vfs.sync_ops == 0 || vfs.truncate_ops == 0) {
        ESP_LOGE(TAG, "expected LittleFS fsync and ftruncate calls were not observed");
        return ESP_FAIL;
    }

    static const char *explain_sql =
        "EXPLAIN QUERY PLAN "
        "SELECT id FROM numeric_observations "
        "WHERE series_id=2 AND boot_id=1369956353 "
        "AND utc_ms>=1764000064000 AND utc_ms<1764000128000";
    RETURN_IF_ERROR(esp_sqlite3_query(db, explain_sql, log_query_plan_row, NULL));
    return ESP_OK;
}

static esp_err_t close_database(esp_sqlite3_t **db, esp_err_t status)
{
    if (*db != NULL) {
        const esp_err_t close_error = esp_sqlite3_close(*db);
        *db = NULL;
        if (status == ESP_OK) status = close_error;
    }
    return status;
}

static esp_err_t run_probe(void)
{
    RETURN_IF_ERROR(mount_storage());

    ESP_LOGI(TAG, "ESP-IDF %s; SQLite %s",
             esp_get_idf_version(), ESP_SQLITE3_VERSION_STRING);

    esp_sqlite3_t *db = NULL;
    esp_err_t err = open_database(&db);
    if (err != ESP_OK) return err;

    err = apply_schema(db);
    if (err == ESP_OK) err = insert_seed_batch(db);

    uint32_t current_boot_id = 0;
    if (err == ESP_OK) err = record_current_boot(db, &current_boot_id);
    if (err == ESP_OK) err = verify_range_query(db);
    if (err == ESP_OK) err = verify_current_boot(db, current_boot_id);
    if (err == ESP_OK) err = verify_persistence_counters(db);
    if (err == ESP_OK) err = verify_json_and_null_semantics(db);
    if (err == ESP_OK) err = test_duplicate_sequence_rejection(db);
    if (err == ESP_OK) {
        const int64_t vacuum_start_us = esp_timer_get_time();
        err = esp_sqlite3_vacuum(db);
        ESP_LOGI(TAG, "VACUUM: result=%s elapsed=%" PRId64 " ms",
                 esp_err_to_name(err),
                 (esp_timer_get_time() - vacuum_start_us) / 1000);
    }
    if (err == ESP_OK) err = inspect_storage(db);

    err = close_database(&db, err);
    if (err != ESP_OK) return err;

    // A new SQLite connection verifies that committed data remains available.
    err = open_database(&db);
    if (err != ESP_OK) return err;

    char integrity_result[128] = {0};
    err = esp_sqlite3_integrity_check(db, false,
                                     integrity_result, sizeof(integrity_result));
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "integrity_check: %s", integrity_result);
        if (strcmp(integrity_result, "ok") != 0) err = ESP_FAIL;
    }

    if (err == ESP_OK) err = verify_range_query(db);
    if (err == ESP_OK) err = verify_current_boot(db, current_boot_id);
    if (err == ESP_OK) err = verify_persistence_counters(db);
    if (err == ESP_OK) err = verify_json_and_null_semantics(db);

    err = close_database(&db, err);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "SQLITE STORAGE PROBE: PASS");
        ESP_LOGI(TAG, "Power-cycle the board without erasing flash, then confirm "
                       "boot_sessions and historical observations continue to accumulate.");
    } else {
        ESP_LOGE(TAG, "SQLITE STORAGE PROBE: FAIL (%s)",
                 esp_err_to_name(err));
    }
    return err;
}

void app_main(void)
{
    ESP_LOGI(TAG, "Starting persistent SQLite/LittleFS storage probe");
    const esp_err_t err = run_probe();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Probe stopped; inspect the first error above");
    }
}
