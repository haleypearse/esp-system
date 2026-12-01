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

int main() {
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
    assert(sqlite3_exec(db,"PRAGMA user_version=2",nullptr,nullptr,nullptr) == SQLITE_OK);
    sqlite3_close(db);
    assert(!store.open(path));
    std::remove(path);
}
