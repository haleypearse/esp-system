#include <Arduino.h>
#include <cstring>

#include "esp_err.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_sqlite3.h"

namespace {

constexpr char TAG[] = "sqlite_probe";
constexpr char DATABASE_PATH[] = "/littlefs/probe.db";
constexpr char PARTITION_LABEL[] = "filesystem";

void logFailure(const char* operation, esp_err_t error) {
    ESP_LOGE(TAG, "%s failed: %s (0x%x)",
             operation, esp_err_to_name(error),
             static_cast<unsigned>(error));
}

bool runDatabaseProbe() {
    esp_err_t error = esp_sqlite3_init();
    if (error != ESP_OK) {
        logFailure("esp_sqlite3_init", error);
        return false;
    }

    esp_sqlite3_config_t config;
    esp_sqlite3_config_init(&config);
    config.path = DATABASE_PATH;
    config.create = true;
    config.read_only = false;
    config.journal_mode = ESP_SQLITE3_JOURNAL_DELETE;
    config.synchronous = ESP_SQLITE3_SYNC_FULL;
    config.cache_size_kib = 8;
    config.page_size = 4096;
    config.foreign_keys = true;
    config.temp_store_memory = true;

    esp_sqlite3_t* database = nullptr;
    error = esp_sqlite3_open(&config, &database);
    if (error != ESP_OK) {
        logFailure("esp_sqlite3_open", error);
        return false;
    }

    bool ok = true;

    const char* createSql =
        "CREATE TABLE IF NOT EXISTS probe_samples ("
        "id INTEGER PRIMARY KEY,"
        "series_id INTEGER NOT NULL,"
        "utc_ms INTEGER,"
        "monotonic_ms INTEGER NOT NULL,"
        "boot_id INTEGER NOT NULL,"
        "value REAL NOT NULL,"
        "quality_flags INTEGER NOT NULL DEFAULT 0,"
        "extensions_json TEXT"
        ");";

    error = esp_sqlite3_exec(database, createSql);
    if (error != ESP_OK) {
        logFailure("CREATE TABLE", error);
        ok = false;
    }

    if (ok) {
        error = esp_sqlite3_exec(
            database,
            "INSERT INTO probe_samples "
            "(series_id, utc_ms, monotonic_ms, boot_id, value, quality_flags, extensions_json) "
            "VALUES (1, NULL, 1234, 1, 4.25, 0, '{\"probe\":true}');");
        if (error != ESP_OK) {
            logFailure("INSERT", error);
            ok = false;
        }
    }

    int64_t rowCount = 0;
    if (ok) {
        error = esp_sqlite3_query_int64(
            database, "SELECT COUNT(*) FROM probe_samples;", &rowCount);
        if (error != ESP_OK) {
            logFailure("COUNT query", error);
            ok = false;
        } else if (rowCount < 1) {
            ESP_LOGE(TAG, "Unexpected row count: %lld",
                     static_cast<long long>(rowCount));
            ok = false;
        }
    }

    int64_t jsonValid = 0;
    if (ok) {
        error = esp_sqlite3_query_int64(
            database,
            "SELECT json_valid(char(123)||char(34)||'probe'||char(34)||':true'||char(125));",
            &jsonValid);
        if (error != ESP_OK) {
            logFailure("JSON function query", error);
            ok = false;
        } else if (jsonValid != 1) {
            ESP_LOGE(TAG, "SQLite JSON support returned %lld",
                     static_cast<long long>(jsonValid));
            ok = false;
        }
    }

    char integrity[16] = {};
    if (ok) {
        error = esp_sqlite3_query_text(
            database, "PRAGMA integrity_check;", integrity, sizeof(integrity));
        if (error != ESP_OK) {
            logFailure("integrity_check", error);
            ok = false;
        } else if (std::strcmp(integrity, "ok") != 0) {
            ESP_LOGE(TAG, "integrity_check returned: %s", integrity);
            ok = false;
        }
    }

    const esp_err_t closeError = esp_sqlite3_close(database);
    if (closeError != ESP_OK) {
        logFailure("esp_sqlite3_close", closeError);
        ok = false;
    }

    ESP_LOGI(TAG, "SQLite version %s; rows=%lld; integrity=%s",
             esp_sqlite3_version(),
             static_cast<long long>(rowCount),
             ok ? "ok" : "failed");
    return ok;
}

} // namespace

extern "C" void app_main(void) {
    initArduino();
    ESP_LOGI(TAG, "Starting SQLite + LittleFS VFS integration probe");

    esp_vfs_littlefs_conf_t filesystem = {};
    filesystem.base_path = "/littlefs";
    filesystem.partition_label = PARTITION_LABEL;
    filesystem.format_if_mount_failed = false;
    filesystem.read_only = false;
    filesystem.dont_mount = false;
    filesystem.grow_on_mount = false;

    esp_err_t error = esp_vfs_littlefs_register(&filesystem);
    if (error != ESP_OK) {
        logFailure("esp_vfs_littlefs_register (no format attempted)", error);
        return;
    }

    size_t totalBytes = 0;
    size_t usedBytes = 0;
    error = esp_littlefs_info(PARTITION_LABEL, &totalBytes, &usedBytes);
    if (error != ESP_OK) {
        logFailure("esp_littlefs_info", error);
    } else {
        ESP_LOGI(TAG, "LittleFS mounted: %u/%u bytes used",
                 static_cast<unsigned>(usedBytes),
                 static_cast<unsigned>(totalBytes));
    }

    const bool ok = (error == ESP_OK) && runDatabaseProbe();
    ESP_LOGI(TAG, "SQLITE_LITTLEFS_PROBE_%s", ok ? "PASS" : "FAIL");

    const esp_err_t unmountError = esp_vfs_littlefs_unregister(PARTITION_LABEL);
    if (unmountError != ESP_OK) {
        logFailure("esp_vfs_littlefs_unregister", unmountError);
    }

    // Keep the application alive for serial inspection. This is a smoke-test
    // firmware only; it does not start Wi-Fi, OTA, or the normal application.
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
