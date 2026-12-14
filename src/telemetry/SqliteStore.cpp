#include "SqliteStore.h"

#ifdef ESP_SYSTEM_SQLITE
#include <sqlite3.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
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

void SqliteStore::flushEvents() const {
    if (!db_ || !pendingCount() || !sqlite3_get_autocommit(db_)) return;
    Statement insert;
    if (!insert.prepare(db_, "INSERT INTO events(epoch,source,message) VALUES(?,?,?)")) return;
    while (pendingCount()) {
        const auto& e = pendingEvent(0);
        sqlite3_bind_int64(insert.stmt,1,e.epoch);
        sqlite3_bind_text(insert.stmt,2,e.source,-1,SQLITE_TRANSIENT);
        sqlite3_bind_text(insert.stmt,3,e.message,-1,SQLITE_TRANSIENT);
        if (sqlite3_step(insert.stmt) != SQLITE_DONE) return;
        sqlite3_reset(insert.stmt);
        popEvent();
    }
}

StoreResult SqliteStore::readError(const char* operation) const {
    error(operation);
    return StoreResult::IoError;
}

bool SqliteStore::error(const char* operation) const {
    snprintf(diagnostics_.lastMessage, sizeof(diagnostics_.lastMessage), "%s (SQLite %d): %s",
             operation, db_ ? sqlite3_extended_errcode(db_) : -1, db_ ? sqlite3_errmsg(db_) : "database unavailable");
    logEvent("telemetry.error",diagnostics_.lastMessage);
    diagnostics_.lastResult = StoreResult::IoError;
    return false;
}

void SqliteStore::reportMountFailure() {
    diagnostics_.lastResult = StoreResult::NotReady;
    snprintf(diagnostics_.lastMessage, sizeof(diagnostics_.lastMessage),
             "LittleFS mount failed on partition filesystem; retrying in 60 seconds");
    logEvent("filesystem.mount",diagnostics_.lastMessage);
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
        if ((version >= 0 && version <= 3) &&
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
            if (version >= 2 || sqlite3_exec(db_, upgrade, nullptr,nullptr,nullptr) == SQLITE_OK) {
                const char* history =
                    "BEGIN;CREATE TABLE history(level INTEGER,series_id INTEGER,bucket INTEGER,span INTEGER,"
                    "boot INTEGER,quality INTEGER,id INTEGER,first_ms INTEGER,last_ms INTEGER,low REAL,high REAL,"
                    "total REAL,n INTEGER,PRIMARY KEY(level,series_id,bucket,span,boot,quality)) WITHOUT ROWID;"
                    "CREATE TABLE events(id INTEGER PRIMARY KEY,epoch INTEGER,source TEXT,message TEXT);"
                    "CREATE TRIGGER rotate_events AFTER INSERT ON events BEGIN "
                    "DELETE FROM events WHERE id<=NEW.id-64;END;PRAGMA user_version=3;COMMIT;";
                if (version == 3 || sqlite3_exec(db_,history,nullptr,nullptr,nullptr)==SQLITE_OK) {
#ifdef ARDUINO
                    // Size the live data budget against the actual shared partition.
                    // Leave roughly half for the rollback journal and LittleFS writes.
                    const int64_t available = int64_t(LittleFS.totalBytes()) - LittleFS.usedBytes();
                    const int64_t pages = scalar(db_, "PRAGMA page_count");
                    if (available >= 0 && pages >= 0) {
                        const int64_t budget = (available / 4096 + pages) / 2;
                        maintenancePages_ = budget < 54 ? static_cast<int>(budget) : 54;
                    }
#endif
                    logEvent("telemetry.open","Telemetry database opened");
                    flushEvents();
                    return true;
                }
            }
        }
    }
    error("open telemetry schema v3 (64 pages)");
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
        const bool numeric = s.kind == SeriesKind::Gauge && s.aggregation == AggregationKind::NumericStatistics;
        // For sampled Boolean state, total/n is the fraction of observations on.
        const bool sampledState = s.kind == SeriesKind::State && s.valueType == ValueType::Boolean &&
                                  s.aggregation == AggregationKind::StateDuration;
        if (!s.id || sqlite3_bind_int(stmt,1,s.id) || sqlite3_bind_text(stmt,2,s.key,-1,SQLITE_STATIC) ||
            sqlite3_bind_text(stmt,3,s.name,-1,SQLITE_STATIC) || sqlite3_bind_text(stmt,4,s.unit,-1,SQLITE_STATIC) ||
            sqlite3_bind_int(stmt,5,int(s.valueType)) || sqlite3_bind_int(stmt,6,int(s.kind)) ||
            sqlite3_bind_int(stmt,7,int(s.aggregation)) || sqlite3_bind_int(stmt,8,s.eventDriven) ||
            s.precision < -1 || s.precision > 9 ||
            (s.rangeSeconds && !numeric && !sampledState) ||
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

// Also retire partial batches when fewer than batchRows samples remain.
static bool markOldest(sqlite3* db, unsigned batch) {
    Statement mark;
    return mark.prepare(db, "UPDATE retention SET pruned_through=coalesce("
        "(SELECT max(id) FROM (SELECT id FROM samples ORDER BY id LIMIT ?)),pruned_through)") &&
        sqlite3_bind_int(mark.stmt,1,batch)==SQLITE_OK && sqlite3_step(mark.stmt)==SQLITE_DONE;
}

// Each compacted row owns a disjoint set of retired samples. The newest
// constituent ID is its paging cursor. Boot and quality boundaries stay intact.
static bool retireOldest(sqlite3* db, const RetentionPolicy& policy) {
    const char* combine =
        " ON CONFLICT(level,series_id,bucket,span,boot,quality) DO UPDATE SET "
        "id=max(id,excluded.id),first_ms=min(first_ms,excluded.first_ms),last_ms=max(last_ms,excluded.last_ms),"
        "low=min(low,excluded.low),high=max(high,excluded.high),total=total+excluded.total,n=n+excluded.n;";
    const char* fine =
        "INSERT INTO history SELECT 1,s.id,r.utc_ms/(s.range_seconds*1000),s.range_seconds,"
        "r.boot_id,r.quality,max(r.id),min(r.utc_ms),max(r.utc_ms),min(r.value),max(r.value),total(r.value),count(*) "
        "FROM samples r JOIN series s ON s.id=r.series_id WHERE r.id<=(SELECT pruned_through FROM retention) "
        "AND r.utc_ms IS NOT NULL AND (r.quality&1)=0 AND r.value IS NOT NULL AND s.range_seconds>0 "
        "GROUP BY s.id,r.utc_ms/(s.range_seconds*1000),r.boot_id,r.quality";
    const char* coarse =
        "INSERT INTO history SELECT 2,series_id,bucket/?1,span*?1,boot,quality,max(id),min(first_ms),"
        "max(last_ms),min(low),max(high),sum(total),sum(n) FROM "
        "(SELECT * FROM history WHERE level=1 ORDER BY id DESC LIMIT -1 OFFSET ?2) "
        "WHERE 1 GROUP BY series_id,bucket/?1,span,boot,quality";
    auto merge = [&](const char* select, bool rollup) {
        char* sql = sqlite3_mprintf("%s%s", select, combine);
        if (!sql) return false;
        Statement query;
        const bool prepared = query.prepare(db,sql);
        sqlite3_free(sql);
        if (!prepared) return false;
        if (rollup && (sqlite3_bind_int(query.stmt,1,policy.coarseFactor) ||
                       sqlite3_bind_int(query.stmt,2,policy.fineBuckets))) return false;
        return sqlite3_step(query.stmt)==SQLITE_DONE;
    };
    auto trim = [&](int level, int keep) {
        Statement query;
        return query.prepare(db,"DELETE FROM history WHERE level=?1 AND id IN "
                                "(SELECT id FROM history WHERE level=?1 ORDER BY id DESC LIMIT -1 OFFSET ?2)") &&
               sqlite3_bind_int(query.stmt,1,level)==SQLITE_OK &&
               sqlite3_bind_int(query.stmt,2,keep)==SQLITE_OK && sqlite3_step(query.stmt)==SQLITE_DONE;
    };
    return markOldest(db,policy.batchRows) && merge(fine,false) && merge(coarse,true) &&
           trim(1,policy.fineBuckets) && trim(2,policy.coarseBuckets) &&
           sqlite3_exec(db,"DELETE FROM samples WHERE id<=(SELECT pruned_through FROM retention)",
                        nullptr,nullptr,nullptr)==SQLITE_OK;
}

bool SqliteStore::append(const Timestamp& at, const StoredSample* samples, size_t count) {
    if (!ready() || !samples || !count || count > 32 || at.monotonicMillis > INT64_MAX) return false;
    int failure = SQLITE_OK;
    if (appendOnce(at,samples,count,true,failure)) return true;
    if (failure == SQLITE_FULL) {
        // A failed summary insert must not undo emergency eviction.
        if (sqlite3_exec(db_, "BEGIN", nullptr,nullptr,nullptr)==SQLITE_OK &&
            markOldest(db_,retention_.batchRows) &&
            sqlite3_exec(db_, "DELETE FROM samples WHERE id<=(SELECT pruned_through FROM retention);"
                              "COMMIT", nullptr,nullptr,nullptr)==SQLITE_OK) {
            logEvent("telemetry.retention","Capacity reached; retrying after raw sample eviction");
            if (appendOnce(at,samples,count,false,failure)) return true;
        } else {
            error("discard oldest samples");
            if (!sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr,nullptr,nullptr);
        }
    }
    // Reopening through the system loop clears sticky pager errors and lets
    // SQLite recover any hot journal before series registration and new writes.
    if (failure == SQLITE_FULL || failure == SQLITE_IOERR) close();
    return false;
}

bool SqliteStore::appendOnce(const Timestamp& at, const StoredSample* samples, size_t count, bool compact, int& failure) {
    if (sqlite3_exec(db_, "BEGIN", nullptr,nullptr,nullptr) != SQLITE_OK) {
        failure = sqlite3_errcode(db_) & 0xff;
        return error("begin snapshot");
    }

    // Delete in batches and reuse freed pages. The high-water cursor survives
    // restarts so readers can detect history lost to local retention.
    const int64_t rows = scalar(db_, "SELECT count(*) FROM samples");
    bool ok = rows >= 0;
    // Leave ten pages available for index splits and the next compaction transaction.
    const int64_t pages = scalar(db_, "PRAGMA page_count");
    const int64_t freePages = scalar(db_, "PRAGMA freelist_count");
    ok = ok && pages >= 0 && freePages >= 0;
    if (ok && compact && rows > 0 && (rows + static_cast<int64_t>(count) > retention_.rawRows || pages-freePages >= maintenancePages_)) {
        ok = retireOldest(db_,retention_);
    }
    Statement insert;
    ok = ok && insert.prepare(db_, "INSERT INTO samples(series_id,utc_ms,monotonic_ms,boot_id,value,quality,sequence) "
                                   "SELECT id,?,?,?,?,?,? FROM series WHERE id=? AND value_type=?");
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
        if (ok) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
        }
    }
    if (ok && sqlite3_exec(db_, "COMMIT", nullptr,nullptr,nullptr) == SQLITE_OK) {
        flushEvents();
        return true;
    }
    failure = sqlite3_errcode(db_) & 0xff;
    error("append telemetry snapshot");
    if (!sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr,nullptr,nullptr);
    return false;
}

StoreResult SqliteStore::visitSeries(SeriesVisitor visitor, void* context) const {
    if (!ready()) return StoreResult::NotReady;
    if (!visitor) return StoreResult::InvalidQuery;
    Statement query;
    if (!query.prepare(db_, "SELECT id,key,name,unit,value_type,kind,aggregation,event_driven,precision,visible,range_seconds FROM series ORDER BY id"))
        return readError("prepare series list");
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
    return rc == SQLITE_DONE ? StoreResult::Ok : readError("read series list");
}

StoreResult SqliteStore::visitSamples(const SampleQuery& filter, SampleVisitor visitor, void* context) const {
    if (!ready()) return StoreResult::NotReady;
    if (!visitor || !filter.seriesId) return StoreResult::InvalidQuery;
    Statement query;
    if (!query.prepare(db_, "SELECT samples.id,series.value_type,utc_ms,monotonic_ms,boot_id,value,quality,sequence,0,NULL,NULL,NULL "
                            "FROM samples JOIN series ON series.id=samples.series_id "
                            "WHERE series_id=?1 AND samples.id<=?2 UNION ALL "
                            "SELECT id,0,first_ms,0,boot,total/n,quality,NULL,n,last_ms,low,high FROM history "
                            "WHERE series_id=?1 AND id<=?2 ORDER BY 1 DESC LIMIT ?3"))
        return readError("prepare series history");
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
        row.represented = sqlite3_column_int64(s,8);
        row.endUtcMillis = sqlite3_column_int64(s,9);
        row.minimum = sqlite3_column_double(s,10);
        row.maximum = sqlite3_column_double(s,11);
        row.qualityFlags = sqlite3_column_int(s,6);
        row.hasSequence = sqlite3_column_type(s,7) != SQLITE_NULL;
        row.sequence = readUnsigned(s,7);
        ++diagnostics_.recordsExamined;
        ++diagnostics_.recordsReturned;
        if (!row.hasValue) ++diagnostics_.invalidValues;
        if (!visitor(context,row)) break;
    }
    diagnostics_.lastResult = (rc == SQLITE_DONE || rc == SQLITE_ROW) ? StoreResult::Ok : readError("read series history");
    return diagnostics_.lastResult;
}

const char* const SqliteStore::reports[] = {
    "SELECT id, series_id, utc_ms, monotonic_ms, boot_id, value, quality FROM samples ORDER BY id DESC LIMIT 20",
    "SELECT id, substr(key,1,80) AS key, substr(unit,1,16) AS unit, value_type FROM series ORDER BY id LIMIT 32",
    "SELECT pruned_through FROM retention LIMIT 1",
    "SELECT series_id,first_ms,last_ms,span,low,high,total/n AS mean,n FROM history ORDER BY id DESC LIMIT 32",
    "SELECT id,epoch,source,message FROM events ORDER BY id DESC LIMIT 32"
};

StoreResult SqliteStore::report(const char* sql, ReportVisitor visitor, void* context) const {
    if (!ready()) return StoreResult::NotReady;
    if (!sql || !visitor) return StoreResult::InvalidQuery;
    const char* approved = nullptr;
    for (const char* report : reports)
        if (strcmp(report, sql) == 0) approved = report;
    if (!approved) return StoreResult::InvalidQuery;
    Statement query;
    if (!query.prepare(db_, approved)) return readError("prepare SQL report");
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
    return rc == SQLITE_DONE ? StoreResult::Ok : readError("read SQL report");
}

StorageStats SqliteStore::stats() const {
    StorageStats result;
    if (!ready()) return result;
    const auto series = scalar(db_, "SELECT count(*) FROM series");
    const auto samples = scalar(db_, "SELECT count(*) FROM samples");
    const auto pages = scalar(db_, "PRAGMA page_count");
    if (series < 0 || samples < 0 || pages < 0) return result;
    result.ready = true;
    const auto events = scalar(db_, "SELECT count(*) FROM events");
    result.eventCount = events < 0 ? 0 : events;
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
