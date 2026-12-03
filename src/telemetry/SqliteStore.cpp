#include "SqliteStore.h"

#ifdef ESP_SYSTEM_SQLITE
#include <sqlite3.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef ARDUINO
#include <LittleFS.h>
#include <sdkconfig.h>
#if !CONFIG_LITTLEFS_FLUSH_FILE_EVERY_WRITE
#error "SQLite on LittleFS needs CONFIG_LITTLEFS_FLUSH_FILE_EVERY_WRITE=y in the active sdkconfig"
#endif
#include <esp_sqlite3.h>
#endif

namespace EspSystem { namespace Telemetry {
namespace {
class Statement {
public:
    sqlite3_stmt* stmt = nullptr;
    ~Statement() { sqlite3_finalize(stmt); }
    bool prepare(sqlite3* db, const char* sql) {
        return sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK;
    }
};

int64_t scalar(sqlite3* db, const char* sql) {
    Statement query;
    if (!query.prepare(db, sql) || sqlite3_step(query.stmt) != SQLITE_ROW) return -1;
    return sqlite3_column_int64(query.stmt, 0);
}

const char* columnText(sqlite3_stmt* stmt, int column) {
    return reinterpret_cast<const char*>(sqlite3_column_text(stmt, column));
}

bool bindUnsigned(sqlite3_stmt* stmt, int column, uint64_t value) {
    if (value <= INT64_MAX)
        return sqlite3_bind_int64(stmt, column, value) == SQLITE_OK;
    // The value and sequence columns have no affinity. Large unsigned integers
    // remain exact decimal text instead of being rounded to SQLite REAL.
    char text[21];
    snprintf(text, sizeof(text), "%llu", static_cast<unsigned long long>(value));
    return sqlite3_bind_text(stmt, column, text, -1, SQLITE_TRANSIENT) == SQLITE_OK;
}

uint64_t readUnsigned(sqlite3_stmt* stmt, int column) {
    if (sqlite3_column_type(stmt, column) == SQLITE_TEXT)
        return strtoull(columnText(stmt, column), nullptr, 10);
    return sqlite3_column_int64(stmt, column);
}
}

SqliteStore::~SqliteStore() { close(); }

void SqliteStore::close() {
    sqlite3_close(db_);
    db_ = nullptr;
}

bool SqliteStore::error(const char* operation) const {
    snprintf(diagnostics_.lastMessage, sizeof(diagnostics_.lastMessage), "%s: %s",
             operation, db_ ? sqlite3_errmsg(db_) : "database unavailable");
    diagnostics_.lastResult = StoreResult::IoError;
    return false;
}

void SqliteStore::reportMountFailure() {
    diagnostics_.lastResult = StoreResult::NotReady;
    snprintf(diagnostics_.lastMessage, sizeof(diagnostics_.lastMessage),
             "LittleFS mount failed on partition filesystem; retrying in 60 seconds");
}

bool SqliteStore::open(const char* path) {
    close();
    corrupt_ = false;
#ifdef ARDUINO
    if (esp_sqlite3_init() != ESP_OK) return error("SQLite initialization");
#endif
    if (sqlite3_open_v2(path, &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK) {
        const int64_t version = scalar(db_, "PRAGMA user_version");
        const char* schema =
            "BEGIN;"
            "CREATE TABLE series(id INTEGER PRIMARY KEY,key TEXT UNIQUE NOT NULL,name TEXT NOT NULL,"
            "unit TEXT NOT NULL,value_type INTEGER NOT NULL,kind INTEGER,aggregation INTEGER,event_driven INTEGER);"
            "CREATE TABLE samples(id INTEGER PRIMARY KEY AUTOINCREMENT,series_id INTEGER NOT NULL REFERENCES series(id),"
            "utc_ms INTEGER,monotonic_ms INTEGER NOT NULL,boot_id INTEGER NOT NULL,value,quality INTEGER NOT NULL,sequence);"
            "CREATE INDEX samples_by_series ON samples(series_id,id);"
            "CREATE TABLE retention(pruned_through INTEGER NOT NULL);INSERT INTO retention VALUES(0);"
            "PRAGMA user_version=1;COMMIT;";
        if ((version >= 0 && version <= 2) &&
            sqlite3_exec(db_, "PRAGMA page_size=4096;PRAGMA journal_mode=DELETE;PRAGMA synchronous=FULL;"
                             "PRAGMA foreign_keys=ON;PRAGMA cache_size=-8;PRAGMA temp_store=MEMORY;", nullptr,nullptr,nullptr) == SQLITE_OK &&
            scalar(db_, "PRAGMA page_size") == 4096 && scalar(db_, "PRAGMA max_page_count=64") == 64 &&
            (version != 0 || sqlite3_exec(db_, schema, nullptr,nullptr,nullptr) == SQLITE_OK)) {
            const char* upgrade =
                "BEGIN;ALTER TABLE series ADD COLUMN precision INTEGER DEFAULT -1;"
                "ALTER TABLE series ADD COLUMN visible INTEGER DEFAULT 0;"
                "ALTER TABLE series ADD COLUMN range_seconds INTEGER DEFAULT 0;"
                "CREATE TABLE ranges(series_id INTEGER, start_ms INTEGER, seconds INTEGER,"
                "low REAL,high REAL,total REAL,n INTEGER,PRIMARY KEY(start_ms,series_id,seconds)) WITHOUT ROWID;"
                "PRAGMA user_version=2;COMMIT;";
            if (version == 2 || sqlite3_exec(db_, upgrade, nullptr,nullptr,nullptr) == SQLITE_OK) return true;
        }
    }
    error("open telemetry schema v2 (64 pages)");
    if (db_) {
        Statement check;
        if (check.prepare(db_, "PRAGMA quick_check(1)")) {
            const int rc = sqlite3_step(check.stmt);
            corrupt_ = rc == SQLITE_CORRUPT ||
                (rc == SQLITE_ROW && columnText(check.stmt, 0) &&
                 strcmp(columnText(check.stmt, 0), "ok") != 0);
        } else corrupt_ = sqlite3_errcode(db_) == SQLITE_CORRUPT;
    }
    close();
    return false;
}

bool SqliteStore::registerSeries(const SeriesDescriptor* series, size_t count) {
    if (!ready() || (!series && count)) return false;
    Statement insert;
    // Refuse to reinterpret stored history when an ID, key or value type changes.
    if (!insert.prepare(db_, "INSERT INTO series VALUES(?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(id) DO UPDATE SET "
                             "name=excluded.name,precision=excluded.precision,visible=excluded.visible,range_seconds=excluded.range_seconds WHERE series.key=excluded.key AND series.value_type=excluded.value_type "
                             "AND series.unit=excluded.unit AND series.kind=excluded.kind "
                             "AND series.aggregation=excluded.aggregation AND series.event_driven=excluded.event_driven") ||
        sqlite3_exec(db_, "BEGIN", nullptr,nullptr,nullptr) != SQLITE_OK) return error("register series");
    for (size_t i = 0; i < count; ++i) {
        const auto& s = series[i];
        sqlite3_stmt* stmt = insert.stmt;
        if (!s.id || sqlite3_bind_int(stmt,1,s.id) || sqlite3_bind_text(stmt,2,s.key,-1,SQLITE_STATIC) ||
            sqlite3_bind_text(stmt,3,s.name,-1,SQLITE_STATIC) || sqlite3_bind_text(stmt,4,s.unit,-1,SQLITE_STATIC) ||
            sqlite3_bind_int(stmt,5,int(s.valueType)) || sqlite3_bind_int(stmt,6,int(s.kind)) ||
            sqlite3_bind_int(stmt,7,int(s.aggregation)) || sqlite3_bind_int(stmt,8,s.eventDriven) ||
            s.precision < -1 || s.precision > 9 ||
            (s.rangeSeconds && (s.kind != SeriesKind::Gauge || s.aggregation != AggregationKind::NumericStatistics)) ||
            sqlite3_bind_int(stmt,9,s.precision) || sqlite3_bind_int(stmt,10,s.visibleByDefault) ||
            sqlite3_bind_int(stmt,11,s.rangeSeconds) || sqlite3_step(stmt) != SQLITE_DONE || sqlite3_changes(db_) != 1) {
            error("invalid or conflicting series registration");
            sqlite3_exec(db_, "ROLLBACK", nullptr,nullptr,nullptr);
            return false;
        }
        sqlite3_reset(stmt);
    }
    if (sqlite3_exec(db_, "COMMIT", nullptr,nullptr,nullptr) == SQLITE_OK) return true;
    error("commit series");
    sqlite3_exec(db_, "ROLLBACK", nullptr,nullptr,nullptr);
    return false;
}

bool SqliteStore::append(const Timestamp& at, const StoredSample* samples, size_t count) {
    if (!ready() || !samples || !count || count > 32 || at.monotonicMillis > INT64_MAX) return false;
    if (sqlite3_exec(db_, "BEGIN", nullptr,nullptr,nullptr) != SQLITE_OK) return error("begin snapshot");

    // Delete in batches and reuse freed pages. The high-water cursor survives
    // restarts so readers can detect history lost to local retention.
    const int64_t rows = scalar(db_, "SELECT count(*) FROM samples");
    bool ok = rows >= 0;
    if (ok && rows + static_cast<int64_t>(count) > 2048) {
        ok = sqlite3_exec(db_, "UPDATE retention SET pruned_through=(SELECT id FROM samples ORDER BY id LIMIT 1 OFFSET 127);"
                              "DELETE FROM samples WHERE id <= (SELECT pruned_through FROM retention);", nullptr,nullptr,nullptr) == SQLITE_OK;
    }
    Statement insert;
    ok = ok && insert.prepare(db_, "INSERT INTO samples(series_id,utc_ms,monotonic_ms,boot_id,value,quality,sequence) "
                                   "SELECT id,?,?,?,?,?,? FROM series WHERE id=? AND value_type=?");
    // Summarize newly ingested UTC observations in the same transaction as the raw snapshot.
    Statement summarize;
    if (ok && at.utcValid) ok = summarize.prepare(db_,
        "INSERT INTO ranges SELECT s.id,(r.utc_ms/(s.range_seconds*1000))*(s.range_seconds*1000),"
        "s.range_seconds,r.value,r.value,r.value,1 FROM samples r JOIN series s ON s.id=r.series_id "
        "WHERE r.id=? AND s.range_seconds>0 AND (r.quality & 1)=0 AND r.value IS NOT NULL "
        "ON CONFLICT(start_ms,series_id,seconds) DO UPDATE SET low=min(low,excluded.low),"
        "high=max(high,excluded.high),total=total+excluded.total,n=n+1");
    bool wroteRange = false;
    for (size_t i = 0; ok && i < count; ++i) {
        const auto& s = samples[i];
        sqlite3_stmt* stmt = insert.stmt;
        uint16_t flags = s.qualityFlags;
        if (!at.utcValid) flags |= qualityBits(Quality::TimeUncertain);
        ok = (!at.utcValid || sqlite3_bind_int64(stmt,1,at.utcMillis) == SQLITE_OK) &&
             sqlite3_bind_int64(stmt,2,at.monotonicMillis) == SQLITE_OK &&
             sqlite3_bind_int64(stmt,3,at.bootId) == SQLITE_OK;
        if (!s.hasValue || (s.valueType == ValueType::Float64 && !std::isfinite(s.floatingValue))) {
            flags |= qualityBits(Quality::Invalid);
        } else if (s.valueType == ValueType::UnsignedInteger) {
            ok = ok && bindUnsigned(stmt,4,s.unsignedValue);
        } else if (s.valueType == ValueType::Float64) {
            ok = ok && sqlite3_bind_double(stmt,4,s.floatingValue) == SQLITE_OK;
        } else {
            ok = ok && sqlite3_bind_int64(stmt,4,s.signedValue) == SQLITE_OK;
        }
        ok = ok && sqlite3_bind_int(stmt,5,flags) == SQLITE_OK &&
             (!s.hasSequence || bindUnsigned(stmt,6,s.sequence)) &&
             sqlite3_bind_int(stmt,7,s.seriesId) == SQLITE_OK && sqlite3_bind_int(stmt,8,int(s.valueType)) == SQLITE_OK &&
             sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(db_) == 1;
        if (ok && at.utcValid) {
            sqlite3_bind_int64(summarize.stmt,1,sqlite3_last_insert_rowid(db_));
            ok = sqlite3_step(summarize.stmt) == SQLITE_DONE;
            wroteRange |= sqlite3_changes(db_) != 0;
            sqlite3_reset(summarize.stmt);
        }
        if (ok) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
        }
    }
    if (ok && wroteRange) ok = sqlite3_exec(db_,
        "DELETE FROM ranges WHERE (start_ms,series_id,seconds) IN "
        "(SELECT start_ms,series_id,seconds FROM ranges ORDER BY start_ms DESC,series_id,seconds LIMIT -1 OFFSET 128)",
        nullptr,nullptr,nullptr) == SQLITE_OK;
    if (ok && sqlite3_exec(db_, "COMMIT", nullptr,nullptr,nullptr) == SQLITE_OK) return true;
    error("append telemetry snapshot");
    sqlite3_exec(db_, "ROLLBACK", nullptr,nullptr,nullptr);
    return false;
}

StoreResult SqliteStore::visitSeries(SeriesVisitor visitor, void* context) const {
    if (!ready()) return StoreResult::NotReady;
    if (!visitor) return StoreResult::InvalidQuery;
    Statement query;
    if (!query.prepare(db_, "SELECT id,key,name,unit,value_type,kind,aggregation,event_driven,precision,visible,range_seconds FROM series ORDER BY id"))
        return StoreResult::IoError;
    int rc;
    while ((rc = sqlite3_step(query.stmt)) == SQLITE_ROW) {
        auto* s = query.stmt;
        SeriesDescriptor descriptor{static_cast<uint16_t>(sqlite3_column_int(s,0)),
            columnText(s,1),columnText(s,2),columnText(s,3),ValueType(sqlite3_column_int(s,4)),
            SeriesKind(sqlite3_column_int(s,5)),AggregationKind(sqlite3_column_int(s,6)),sqlite3_column_int(s,7) != 0,
            static_cast<int8_t>(sqlite3_column_int(s,8)),sqlite3_column_int(s,9) != 0,
            static_cast<uint16_t>(sqlite3_column_int(s,10))};
        if (!visitor(context,descriptor)) return StoreResult::Ok;
    }
    return rc == SQLITE_DONE ? StoreResult::Ok : StoreResult::IoError;
}

StoreResult SqliteStore::visitSamples(const SampleQuery& filter, SampleVisitor visitor, void* context) const {
    if (!ready()) return StoreResult::NotReady;
    if (!visitor || !filter.seriesId) return StoreResult::InvalidQuery;
    Statement query;
    if (!query.prepare(db_, "SELECT samples.id,series.value_type,utc_ms,monotonic_ms,boot_id,value,quality,sequence "
                            "FROM samples JOIN series ON series.id=samples.series_id "
                            "WHERE series_id=? AND samples.id<=? ORDER BY samples.id DESC LIMIT ?"))
        return StoreResult::IoError;
    sqlite3_stmt* s = query.stmt;
    const auto before = filter.beforeRecordId;
    sqlite3_bind_int(s,1,filter.seriesId);
    sqlite3_bind_int64(s,2,before && before <= INT64_MAX ? static_cast<int64_t>(before - 1) : INT64_MAX);
    sqlite3_bind_int(s,3,filter.limit ? filter.limit : -1);
    ++diagnostics_.readOperations;
    diagnostics_.lastSeriesId = filter.seriesId;
    int rc;
    while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
        StoredSample row;
        row.seriesId = filter.seriesId;
        row.recordId = sqlite3_column_int64(s,0);
        row.valueType = ValueType(sqlite3_column_int(s,1));
        row.acquiredAt.utcValid = sqlite3_column_type(s,2) != SQLITE_NULL;
        row.acquiredAt.utcMillis = sqlite3_column_int64(s,2);
        row.acquiredAt.monotonicMillis = sqlite3_column_int64(s,3);
        row.acquiredAt.bootId = sqlite3_column_int64(s,4);
        row.hasValue = sqlite3_column_type(s,5) != SQLITE_NULL;
        if (row.valueType == ValueType::UnsignedInteger) row.unsignedValue = readUnsigned(s,5);
        else if (row.valueType == ValueType::Float64) row.floatingValue = sqlite3_column_double(s,5);
        else row.signedValue = sqlite3_column_int64(s,5);
        row.qualityFlags = sqlite3_column_int(s,6);
        row.hasSequence = sqlite3_column_type(s,7) != SQLITE_NULL;
        row.sequence = readUnsigned(s,7);
        ++diagnostics_.recordsExamined;
        ++diagnostics_.recordsReturned;
        if (!row.hasValue) ++diagnostics_.invalidValues;
        if (!visitor(context,row)) break;
    }
    diagnostics_.lastResult = (rc == SQLITE_DONE || rc == SQLITE_ROW) ? StoreResult::Ok : StoreResult::IoError;
    return diagnostics_.lastResult;
}

const char* const SqliteStore::reports[] = {
    "SELECT id, series_id, utc_ms, monotonic_ms, boot_id, value, quality FROM samples ORDER BY id DESC LIMIT 20",
    "SELECT id, substr(key,1,80) AS key, substr(unit,1,16) AS unit, value_type FROM series ORDER BY id LIMIT 32",
    "SELECT pruned_through FROM retention LIMIT 1",
    "SELECT series_id,start_ms,seconds,low,high,total/n AS mean,n FROM ranges ORDER BY start_ms DESC,series_id LIMIT 32"
};

StoreResult SqliteStore::report(const char* sql, ReportVisitor visitor, void* context) const {
    if (!ready()) return StoreResult::NotReady;
    if (!sql || !visitor) return StoreResult::InvalidQuery;
    const char* approved = nullptr;
    for (const char* report : reports)
        if (strcmp(report, sql) == 0) approved = report;
    if (!approved) return StoreResult::InvalidQuery;
    Statement query;
    if (!query.prepare(db_, approved)) return StoreResult::IoError;
    const int columns = sqlite3_column_count(query.stmt);
    const char* names[8];
    const char* values[8];
    if (columns > 8) return StoreResult::InvalidQuery;
    for (int i = 0; i < columns; ++i) names[i] = sqlite3_column_name(query.stmt,i);
    int rc;
    while ((rc = sqlite3_step(query.stmt)) == SQLITE_ROW) {
        for (int i = 0; i < columns; ++i) values[i] = columnText(query.stmt,i);
        if (!visitor(context, columns, names, values)) return StoreResult::Ok;
    }
    return rc == SQLITE_DONE ? StoreResult::Ok : StoreResult::IoError;
}

StorageStats SqliteStore::stats() const {
    StorageStats result;
    if (!ready()) return result;
    const auto series = scalar(db_, "SELECT count(*) FROM series");
    const auto samples = scalar(db_, "SELECT count(*) FROM samples");
    const auto pages = scalar(db_, "PRAGMA page_count");
    if (series < 0 || samples < 0 || pages < 0) return result;
    result.ready = true;
    result.seriesCount = series;
    result.observationCount = samples;
    result.dataBytes = pages * 4096;
#ifdef ARDUINO
    result.filesystemUsedBytes = LittleFS.usedBytes();
    result.filesystemTotalBytes = LittleFS.totalBytes();
#endif
    return result;
}
} }
#endif
