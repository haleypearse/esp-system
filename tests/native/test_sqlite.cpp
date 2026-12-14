#include "telemetry/SqliteStore.h"
#include <sqlite3.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <unistd.h>

using namespace EspSystem::Telemetry;

static bool collect(void* context, const StoredSample& row) {
    static_cast<std::vector<StoredSample>*>(context)->push_back(row);
    return true;
}

static bool firstValue(void* context, int, const char* const*, const char* const* values) {
    *static_cast<std::string*>(context) = values[0];
    return false;
}

static void testRanges() {
    char path[] = "/tmp/esp-system-ranges-XXXXXX";
    ::close(mkstemp(path));
    sqlite3* db = nullptr;
    assert(sqlite3_open(path,&db) == SQLITE_OK);
    assert(sqlite3_exec(db,
        "CREATE TABLE series(id INTEGER PRIMARY KEY,key TEXT UNIQUE,name,unit,value_type,kind,aggregation,event_driven);"
        "CREATE TABLE samples(id INTEGER PRIMARY KEY AUTOINCREMENT,series_id,utc_ms,monotonic_ms,boot_id,value,quality,sequence);"
        "CREATE INDEX samples_by_series ON samples(series_id,id);"
        "CREATE TABLE retention(pruned_through);INSERT INTO retention VALUES(0);"
        "INSERT INTO series VALUES(1,'temp','Storage','C',0,0,0,0);"
        "INSERT INTO samples VALUES(1,1,500,500,1,9,0,NULL);PRAGMA user_version=1;",
        nullptr,nullptr,nullptr)==SQLITE_OK);
    sqlite3_close(db);
    SqliteStore store;
    assert(store.open(path));
    SeriesDescriptor d{1,"temp","Storage","C",ValueType::Float64,SeriesKind::Gauge,
                       AggregationKind::NumericStatistics,false,1,true,60};
    assert(store.registerSeries(&d,1));
    assert(store.stats().observationCount==1);
    Timestamp at{1000,1000,1,true};
    StoredSample samples[2];
    samples[0].seriesId=1;
    samples[0].floatingValue=-3;
    assert(!store.append(at,samples,2)); // Unknown second series rolls back the bucket too.
    assert(store.append(at,samples,1));
    samples[0].floatingValue=5;
    assert(store.append(at,samples,1));
    samples[0].qualityFlags=qualityBits(Quality::Invalid);
    assert(store.append(at,samples,1));
    samples[0].qualityFlags=0;
    at.utcValid=false;
    assert(store.append(at,samples,1));
    store.close();
    assert(store.open(path));
    assert(sqlite3_open(path,&db)==SQLITE_OK);
    auto scalar=[&](const char* sql){
        sqlite3_stmt* stmt=nullptr;
        assert(sqlite3_prepare_v2(db,sql,-1,&stmt,nullptr)==SQLITE_OK);
        assert(sqlite3_step(stmt)==SQLITE_ROW);
        int result=sqlite3_column_int(stmt,0);
        sqlite3_finalize(stmt);
        return result;
    };
    assert(scalar("SELECT count(*) FROM history")==0);
    assert(scalar("SELECT precision=1 AND visible=1 AND range_seconds=60 FROM series")==1);
    at.utcValid=true;
    const int sampleCount=2600;
    for(int i=1;i<=sampleCount;++i){
        at.utcMillis=60000LL*i;
        assert(store.append(at,samples,1));
    }
    assert(scalar("SELECT count(*) FROM history WHERE level=1")<=96);
    assert(scalar("SELECT count(*) FROM history WHERE level=2")>0);
    assert(scalar("SELECT count(*) FROM samples") + scalar("SELECT sum(n) FROM history")==sampleCount+3);
    assert(scalar("SELECT sum(n) FROM history WHERE low=-3 AND high=9")==14);
    std::vector<StoredSample> rows;
    uint64_t before=0,total=0;
    do {
        rows.clear();
        assert(store.visitSamples({1,73,before},collect,&rows)==StoreResult::Ok);
        for(const auto& r:rows){
            assert(!before || r.recordId<before);
            before=r.recordId;
            total+=r.represented?r.represented:1;
            if(r.represented && r.minimum==-3) assert(r.floatingValue==66.0/14);
        }
    }while(rows.size()==73);
    assert(total==sampleCount+3);
    for(int i=sampleCount+1;i<=4600;++i){
        at.utcMillis=60000LL*i;
        assert(store.append(at,samples,1));
    }
    assert(scalar("SELECT count(*) FROM history WHERE level=2")==64);
    std::string historySeries;
    assert(store.report(SqliteStore::reports[3],firstValue,&historySeries)==StoreResult::Ok);
    assert(historySeries=="1");
    assert(scalar("SELECT min(first_ms)>500 FROM history WHERE level=2")==1);
    store.close();
    store.logEvent("app.controller","Compressor started");
    assert(store.pendingCount()>=1 && store.open(path));
    assert(scalar("SELECT count(*) FROM events WHERE source='app.controller'")==1);
    for(int i=0;i<80;++i){store.logEvent("test","rotate");store.flushEvents();}
    assert(scalar("SELECT count(*) FROM events")==64);
    assert(store.stats().observationCount<=2048 && store.stats().dataBytes<=262144);
    assert(sqlite3_exec(db,"ALTER TABLE series RENAME TO broken_series",nullptr,nullptr,nullptr)==SQLITE_OK);
    assert(store.visitSeries([](void*,const SeriesDescriptor&){return true;},nullptr)==StoreResult::IoError);
    assert(std::string(store.lastError()).find("no such table")!=std::string::npos);
    store.flushEvents();
    assert(scalar("SELECT count(*) FROM events WHERE message LIKE '%no such table%'")==1);
    sqlite3_close(db);
    store.close();
    std::remove(path);
}

// One page of headroom is insufficient for 128 disjoint new summary buckets.
static void testFullDatabase() {
    char path[] = "/tmp/esp-system-full-XXXXXX";
    ::close(mkstemp(path));
    SqliteStore store;
    assert(store.open(path));
    SeriesDescriptor series{1,"temp","Temperature","C",ValueType::Float64,SeriesKind::Gauge,
                            AggregationKind::NumericStatistics,false,1,true,60};
    assert(store.registerSeries(&series,1));
    sqlite3* db = nullptr;
    assert(sqlite3_open(path,&db)==SQLITE_OK);
    assert(sqlite3_exec(db,
        "PRAGMA max_page_count=64;"
        "WITH RECURSIVE seq(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM seq WHERE i<256) "
        "INSERT INTO samples(series_id,utc_ms,monotonic_ms,boot_id,value,quality) "
        "SELECT 1,i*60000,i,1,20.5,0 FROM seq;"
        "CREATE TABLE filler(value);",nullptr,nullptr,nullptr)==SQLITE_OK);
    int rc;
    do {
        rc = sqlite3_exec(db,"INSERT INTO filler VALUES(zeroblob(3500))",nullptr,nullptr,nullptr);
    } while (rc == SQLITE_OK);
    assert(rc==SQLITE_FULL);
    sqlite3_close(db);
    StoredSample sample;
    sample.seriesId=1;
    sample.floatingValue=22;
    Timestamp at{1800000000000,1000,1,true};
    assert(store.append(at,&sample,1));
    assert(store.open(path));
    std::string watermark;
    assert(store.report(SqliteStore::reports[2],firstValue,&watermark)==StoreResult::Ok);
    assert(std::stoll(watermark)>=128);
    std::vector<StoredSample> rows;
    assert(store.visitSamples({1,1,0},collect,&rows)==StoreResult::Ok);
    assert(rows.size()==1 && rows[0].recordId==257);
    assert(sqlite3_open(path,&db)==SQLITE_OK);
    sqlite3_stmt* check=nullptr;
    assert(sqlite3_prepare_v2(db,"SELECT count(*) FROM events WHERE source='telemetry.retention'",-1,&check,nullptr)==SQLITE_OK);
    assert(sqlite3_step(check)==SQLITE_ROW && sqlite3_column_int(check,0)==1);
    sqlite3_finalize(check);
    sqlite3_close(db);
    store.close();
    std::remove(path);
}

static void testSampledState() {
    SqliteStore store;
    assert(store.open(":memory:"));
    SeriesDescriptor state{1,"relay","Relay","state",ValueType::Boolean,SeriesKind::State,
                           AggregationKind::StateDuration,false,0,true,1800};
    assert(store.registerSeries(&state,1));
    StoredSample samples[32];
    for (int i=0;i<32;++i) {
        samples[i].seriesId=1;
        samples[i].valueType=ValueType::Boolean;
        samples[i].signedValue=i%2;
    }
    for (int i=0;i<65;++i)
        assert(store.append({1800000000000LL+i,0,1,true},samples,32));
    std::vector<StoredSample> rows;
    assert(store.visitSamples({1,0,0},collect,&rows)==StoreResult::Ok);
    assert(rows.front().valueType==ValueType::Boolean);
    const auto& summary=rows.back();
    assert(summary.represented>=128 && summary.valueType==ValueType::Float64);
    assert(summary.floatingValue==0.5 && summary.minimum==0 && summary.maximum==1);
}

static void testLiveRetentionPolicy() {
    SqliteStore store;
    assert(store.open(":memory:"));
    SeriesDescriptor series{1,"t","Temperature","C",ValueType::Float64,SeriesKind::Gauge,
                            AggregationKind::NumericStatistics,false,1,true,60};
    assert(store.registerSeries(&series,1));
    StoredSample sample;
    sample.seriesId=1;
    for (int i=0;i<128;++i)
        assert(store.append({1800000000000LL+i*60000LL,0,1,true},&sample,1));
    assert(store.setRetention({128,32,4,3,2}));
    assert(!store.setRetention({128,32,4,3,0}));
    assert(store.append({1800000000000LL+128*60000LL,0,1,true},&sample,1));
    std::vector<StoredSample> rows;
    assert(store.visitSamples({1,0,0},collect,&rows)==StoreResult::Ok);
    assert(rows.size()==97+4+3);
    assert(rows[96].represented==0 && rows[97].represented==1);
    assert(rows.back().represented==2);
}

int main() {
    testRanges();
    testFullDatabase();
    testSampledState();
    testLiveRetentionPolicy();
    char path[] = "/tmp/esp-system-telemetry-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    ::close(fd);
    SqliteStore store;
    assert(store.open(path));
    SeriesDescriptor descriptors[] = {
        {1,"temperature","Storage","degC",ValueType::Float64},
        {2,"counter","Pulses","",ValueType::UnsignedInteger}
    };
    assert(store.registerSeries(descriptors,2));
    StoredSample batch[2];
    batch[0].seriesId = 1;
    batch[0].hasValue = false;
    batch[1].seriesId = 2;
    batch[1].valueType = ValueType::UnsignedInteger;
    batch[1].unsignedValue = UINT64_MAX;
    batch[1].sequence = UINT64_MAX;
    batch[1].hasSequence = true;
    Timestamp at{0,4321,42,false};
    assert(store.append(at,batch,2));
    batch[1].seriesId = 3;
    assert(!store.append(at,batch,2)); // The first insert must roll back too.
    assert(store.stats().observationCount == 2);
    batch[1].seriesId = 2;
    store.close();
    assert(store.open(path));
    assert(store.registerSeries(descriptors,2));
    descriptors[0].key = "unrelated";
    assert(!store.registerSeries(descriptors,1));
    std::vector<StoredSample> rows;
    assert(store.visitSamples({2,1,0},collect,&rows) == StoreResult::Ok);
    assert(rows.size() == 1 && rows[0].unsignedValue == UINT64_MAX &&
           rows[0].sequence == UINT64_MAX && rows[0].hasSequence);
    assert(rows[0].acquiredAt.bootId == 42 && !rows[0].acquiredAt.utcValid);
    rows.clear();
    assert(store.visitSamples({1,1,0},collect,&rows) == StoreResult::Ok);
    assert(rows.size() == 1 && !rows[0].hasValue &&
           hasQuality(rows[0].qualityFlags,Quality::Invalid) && hasQuality(rows[0].qualityFlags,Quality::TimeUncertain));
    at.utcValid = true;
    at.utcMillis = 1800000000000;
    batch[0].hasValue = true;
    batch[0].floatingValue = -2.25;
    for (int i = 0; i < 1050; ++i) assert(store.append(at,batch,2));
    rows.clear();
    assert(store.visitSamples({1,1,0},collect,&rows) == StoreResult::Ok);
    assert(rows.size() == 1 && rows[0].floatingValue == -2.25 && rows[0].acquiredAt.utcMillis == at.utcMillis);
    auto cursor = rows[0].recordId;
    rows.clear();
    assert(store.visitSamples({1,2,cursor},collect,&rows) == StoreResult::Ok);
    assert(rows.size() == 2 && rows[0].recordId < cursor && rows[0].recordId > rows[1].recordId);
    auto stats = store.stats();
    assert(stats.observationCount <= 2048 && stats.dataBytes <= 262144);
    std::string value;
    assert(store.report(SqliteStore::reports[2],firstValue,&value) == StoreResult::Ok);
    assert(std::stoll(value) > 0);
    assert(store.report("DELETE FROM samples",firstValue,&value) == StoreResult::InvalidQuery);
    store.close();
    sqlite3* db = nullptr;
    assert(sqlite3_open(path,&db) == SQLITE_OK);
    assert(sqlite3_exec(db,"PRAGMA user_version=4",nullptr,nullptr,nullptr) == SQLITE_OK);
    sqlite3_close(db);
    assert(!store.open(path));
    std::remove(path);
}
