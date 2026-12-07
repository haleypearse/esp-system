#pragma once

#ifdef ESP_SYSTEM_SQLITE
#include "TelemetryStore.h"
#include <cstddef>

struct sqlite3;

namespace EspSystem { namespace Telemetry {

// Single-owner store. The firmware loop serializes writes, reads and filesystem maintenance.
class SqliteStore final : public Store {
public:
    SqliteStore() = default;
    SqliteStore(const SqliteStore&) = delete;
    SqliteStore& operator=(const SqliteStore&) = delete;
    ~SqliteStore();
    bool open(const char* path);
    void reportMountFailure();
    bool corrupt() const { return corrupt_; }
    void close();
    // Queued events survive transient database failures during this boot.
    void logEvent(const char* source, const char* message) const;
    void flushEvents() const;
    struct Event { int64_t epoch; char source[24]; char message[112]; };
    unsigned pendingCount() const { return pendingCount_; }
    const Event& pendingEvent(unsigned i) const { return pending_[(head_+i)%8]; }
    bool ready() const { return db_ != nullptr; }
    bool registerSeries(const SeriesDescriptor* series, size_t count);
    bool append(const Timestamp& at, const StoredSample* samples, size_t count);
    StoreResult visitSeries(SeriesVisitor visitor, void* context) const override;
    StoreResult visitSamples(const SampleQuery&, SampleVisitor, void*) const override;
    // Only these bounded statements can be executed through the management UI.
    static const char* const reports[5];
    using ReportVisitor = bool (*)(void*, int, const char* const*, const char* const*);
    StoreResult report(const char* sql, ReportVisitor visitor, void* context) const;
    StorageStats stats() const override;
    StoreDiagnostics diagnostics() const override { return diagnostics_; }
    const char* lastError() const { return diagnostics_.lastMessage; }

private:
    bool appendOnce(const Timestamp&, const StoredSample*, size_t count, bool compact, int& failure);
    bool error(const char* operation) const;
    mutable Event pending_[8]{};
    mutable unsigned head_ = 0, pendingCount_ = 0;
    StoreResult readError(const char* operation) const;
    int maintenancePages_ = 54;
    bool corrupt_ = false;
    sqlite3* db_ = nullptr;
    mutable StoreDiagnostics diagnostics_{};
};

} }
#endif
