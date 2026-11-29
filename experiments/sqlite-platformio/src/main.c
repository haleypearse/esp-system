#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_idf_version.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_sqlite3.h"
#include "esp_timer.h"
#include "sqlite3.h"

static const char *TAG = "sqlite_probe";

static const int64_t kUtcBaseMs = INT64_C(1764000000000);
static const int64_t kRangeStartMs = INT64_C(1764000064000);
static const int64_t kRangeEndMs = INT64_C(1764000128000);
static const int64_t kExpectedRangeRows = 64;
static const uint32_t kTestBootId = UINT32_C(0x51A7E001);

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
        "  metadata_json TEXT"
        ");"
        "CREATE TABLE numeric_observations ("
        "  id INTEGER PRIMARY KEY,"
        "  series_id INTEGER NOT NULL REFERENCES series(id),"
        "  utc_ms INTEGER,"
        "  monotonic_ms INTEGER NOT NULL,"
        "  boot_id INTEGER NOT NULL,"
        "  sequence INTEGER,"
        "  value REAL NOT NULL,"
        "  quality_flags INTEGER NOT NULL DEFAULT 0,"
        "  CHECK (utc_ms IS NULL OR utc_ms >= 0)"
        ");"
        "CREATE INDEX idx_numeric_utc "
        "  ON numeric_observations(series_id, utc_ms, id);"
        "CREATE INDEX idx_numeric_monotonic "
        "  ON numeric_observations(series_id, boot_id, monotonic_ms);"
    }
};

#define RETURN_IF_ERROR(expr)                         \
    do {                                               \
        const esp_err_t _err = (expr);                 \
        if (_err != ESP_OK) {                          \
            ESP_LOGE(TAG, "%s failed: %s", #expr,     \
                     esp_err_to_name(_err));            \
            return _err;                               \
        }                                              \
    } while (0)

static esp_err_t mount_storage(void)
{
    const esp_vfs_littlefs_conf_t fs_config = {
        .base_path = "/db",
        .partition_label = "storage",
        // This is a disposable, separately partitioned lab filesystem only.
        // Production storage must not silently format itself on a mount error.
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
        " '{\"source\":\"sqlite-platformio-probe\"}');"));

    int version = 0;
    RETURN_IF_ERROR(esp_sqlite3_get_user_version(db, &version));
    ESP_LOGI(TAG, "schema user_version=%d", version);
    if (version != 1) {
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

static esp_err_t insert_test_batch(esp_sqlite3_t *db)
{
    static const char *kInsertSql =
        "INSERT INTO numeric_observations "
        "(series_id,utc_ms,monotonic_ms,boot_id,sequence,value,quality_flags) "
        "VALUES(?,?,?,?,?,?,?)";

    esp_err_t err = esp_sqlite3_begin(db);
    if (err != ESP_OK) return err;

    err = esp_sqlite3_exec(db, "DELETE FROM numeric_observations;");
    if (err != ESP_OK) goto rollback;

    sqlite3_stmt *stmt = NULL;
    err = esp_sqlite3_prepare(db, kInsertSql, &stmt);
    if (err != ESP_OK) goto rollback;

    const int64_t start_us = esp_timer_get_time();
    for (int series_id = 1; series_id <= 4; ++series_id) {
        for (int i = 0; i < 256; ++i) {
            err = bind_sample(
                stmt,
                series_id,
                true,
                kUtcBaseMs + (int64_t)i * 1000,
                (int64_t)i * 1000,
                kTestBootId,
                i,
                18.0 + (double)series_id * 0.5 + (double)i * 0.01,
                0);
            if (err != ESP_OK) goto finalize_rollback;

            const int rc = esp_sqlite3_step(stmt);
            if (rc != SQLITE_DONE) {
                ESP_LOGE(TAG, "insert step failed: %s (%d)",
                         sqlite3_errmsg(esp_sqlite3_handle(db)), rc);
                err = esp_sqlite3_rc_to_esp_err(rc);
                goto finalize_rollback;
            }

            err = esp_sqlite3_reset(stmt);
            if (err != ESP_OK) goto finalize_rollback;
            err = esp_sqlite3_clear_bindings(stmt);
            if (err != ESP_OK) goto finalize_rollback;
        }
    }

    // A pre-NTP observation has valid monotonic time but no UTC timestamp.
    // This is intentional: absence of wall-clock sync must not discard data.
    err = bind_sample(stmt, 1, false, 0, 999000,
                      kTestBootId, 999, 22.5, (uint16_t)(1u << 6));
    if (err != ESP_OK) goto finalize_rollback;

    {
        const int rc = esp_sqlite3_step(stmt);
        if (rc != SQLITE_DONE) {
            ESP_LOGE(TAG, "unsynchronized-time insert failed: %s (%d)",
                     sqlite3_errmsg(esp_sqlite3_handle(db)), rc);
            err = esp_sqlite3_rc_to_esp_err(rc);
            goto finalize_rollback;
        }
    }

    err = esp_sqlite3_finalize(stmt);
    stmt = NULL;
    if (err != ESP_OK) goto rollback;

    err = esp_sqlite3_commit(db);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "commit failed: %s", esp_sqlite3_errmsg(db));
        (void)esp_sqlite3_rollback(db);
        return err;
    }

    ESP_LOGI(TAG, "inserted 1025 observations in %" PRId64 " ms",
             (esp_timer_get_time() - start_us) / 1000);
    return ESP_OK;

finalize_rollback:
    if (stmt != NULL) {
        (void)esp_sqlite3_finalize(stmt);
        stmt = NULL;
    }
rollback:
    (void)esp_sqlite3_rollback(db);
    return err;
}

static esp_err_t verify_range_query(esp_sqlite3_t *db)
{
    static const char *kRangeSql =
        "SELECT COUNT(*), MIN(value), MAX(value) "
        "FROM numeric_observations "
        "WHERE series_id=? AND utc_ms>=? AND utc_ms<?";

    sqlite3_stmt *stmt = NULL;
    RETURN_IF_ERROR(esp_sqlite3_prepare(db, kRangeSql, &stmt));

    esp_err_t err = esp_sqlite3_bind_int(stmt, 1, 2);
    if (err == ESP_OK) {
        err = esp_sqlite3_bind_int64(stmt, 2, kRangeStartMs);
    }
    if (err == ESP_OK) {
        err = esp_sqlite3_bind_int64(stmt, 3, kRangeEndMs);
    }
    if (err != ESP_OK) {
        (void)esp_sqlite3_finalize(stmt);
        return err;
    }

    const int rc = esp_sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        ESP_LOGE(TAG, "range query failed: %s (%d)",
                 sqlite3_errmsg(esp_sqlite3_handle(db)), rc);
        (void)esp_sqlite3_finalize(stmt);
        return esp_sqlite3_rc_to_esp_err(rc);
    }

    const int64_t row_count = sqlite3_column_int64(stmt, 0);
    const double minimum = sqlite3_column_double(stmt, 1);
    const double maximum = sqlite3_column_double(stmt, 2);

    err = esp_sqlite3_finalize(stmt);
    if (err != ESP_OK) return err;

    ESP_LOGI(TAG,
             "series 2 range [%" PRId64 ", %" PRId64 "): rows=%" PRId64
             " min=%.3f max=%.3f",
             kRangeStartMs, kRangeEndMs, row_count, minimum, maximum);

    if (row_count != kExpectedRangeRows) {
        ESP_LOGE(TAG, "range result mismatch: expected %" PRId64,
                 kExpectedRangeRows);
        return ESP_FAIL;
    }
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

    int64_t unsynchronized_rows = 0;
    RETURN_IF_ERROR(esp_sqlite3_query_int64(
        db,
        "SELECT COUNT(*) FROM numeric_observations WHERE utc_ms IS NULL",
        &unsynchronized_rows));

    ESP_LOGI(TAG, "observations without UTC=%" PRId64, unsynchronized_rows);
    if (unsynchronized_rows != 1) return ESP_FAIL;

    static const char *kExplainSql =
        "EXPLAIN QUERY PLAN "
        "SELECT id FROM numeric_observations "
        "WHERE series_id=2 AND utc_ms>=1764000064000 AND utc_ms<1764000128000";
    RETURN_IF_ERROR(esp_sqlite3_query(db, kExplainSql, log_query_plan_row, NULL));
    return ESP_OK;
}

static esp_err_t run_probe(void)
{
    RETURN_IF_ERROR(mount_storage());

    ESP_LOGI(TAG, "ESP-IDF %s; SQLite %s",
             esp_get_idf_version(), ESP_SQLITE3_VERSION_STRING);

    esp_sqlite3_t *db = NULL;
    RETURN_IF_ERROR(open_database(&db));

    esp_err_t err = apply_schema(db);
    if (err != ESP_OK) goto close_database;

    err = insert_test_batch(db);
    if (err != ESP_OK) goto close_database;

    err = verify_range_query(db);
    if (err != ESP_OK) goto close_database;

    err = inspect_storage(db);
    if (err != ESP_OK) goto close_database;

    RETURN_IF_ERROR(esp_sqlite3_close(db));
    db = NULL;

    // A fresh connection verifies that schema/data survive close/reopen.
    RETURN_IF_ERROR(open_database(&db));

    {
        char integrity_result[128] = {0};
        err = esp_sqlite3_integrity_check(
            db, false, integrity_result, sizeof(integrity_result));
        if (err != ESP_OK) goto close_database;
        ESP_LOGI(TAG, "integrity_check: %s", integrity_result);
        if (strcmp(integrity_result, "ok") != 0) {
            err = ESP_FAIL;
            goto close_database;
        }
    }

    err = verify_range_query(db);

close_database:
    if (db != NULL) {
        const esp_err_t close_err = esp_sqlite3_close(db);
        if (err == ESP_OK) err = close_err;
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "SQLITE STORAGE PROBE: PASS");
    } else {
        ESP_LOGE(TAG, "SQLITE STORAGE PROBE: FAIL (%s)",
                 esp_err_to_name(err));
    }
    return err;
}

void app_main(void)
{
    ESP_LOGI(TAG, "Starting isolated SQLite/LittleFS storage probe");
    const esp_err_t err = run_probe();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Probe stopped; inspect the first error above");
    }
}
