#pragma once

#include "TelemetryTypes.h"
#include <cstdint>

namespace EspSystem {
namespace Telemetry {

// Backend-neutral read interface for the ESP System telemetry browser.
// Implementations may use SQLite, another database, or a bounded test store.
// The interface deliberately exposes typed records rather than SQL or files.

enum class StoreResult : uint8_t {
    Ok = 0,
    NotReady = 1,
    InvalidQuery = 2,
    NotFound = 3,
    NotSupported = 4,
    IoError = 5
};

struct RetentionPolicy {
    uint16_t rawRows = 2048;
    uint16_t batchRows = 128;
    uint16_t fineBuckets = 96;
    uint16_t coarseBuckets = 64;
    uint16_t coarseFactor = 12;

    bool valid() const {
        return rawRows >= 128 && rawRows <= 4096 && batchRows >= 32 && batchRows <= 128 &&
               fineBuckets >= 1 && coarseBuckets >= 1 && fineBuckets + coarseBuckets <= 256 &&
               coarseFactor >= 2 && coarseFactor <= 48;
    }
};

struct SampleQuery {
    uint16_t seriesId = 0;

    // Records are returned newest first. A zero limit means all matching
    // records and is intended for streamed export, not interactive browsing.
    uint16_t limit = 250;

    // When nonzero, return records with recordId strictly less than this ID.
    // This provides stable "older page" navigation without assuming that
    // monotonic clocks are comparable across boots.
    uint64_t beforeRecordId = 0;
};

struct StoredSample {
    // Monotonically increasing within the selected series.
    uint64_t recordId = 0;
    uint16_t seriesId = 0;
    ValueType valueType = ValueType::Float64;
    Timestamp acquiredAt{};

    // Exactly one representation is authoritative, as selected by valueType.
    // Unsigned counters are not converted through double or int64_t.
    double floatingValue = 0.0;
    int64_t signedValue = 0;
    uint64_t unsignedValue = 0;

    uint16_t qualityFlags = qualityBits(Quality::None);
    uint64_t sequence = 0;
    bool hasValue = true;
    bool hasSequence = false;
    uint64_t represented = 0; // Zero denotes an original typed observation.
    int64_t endUtcMillis = 0;
    double minimum = 0, maximum = 0;
};

struct StorageStats {
    bool ready = false;
    uint64_t seriesCount = 0;
    uint64_t observationCount = 0;
    uint64_t eventCount = 0;
    uint64_t dataBytes = 0;
    uint64_t filesystemTotalBytes = 0;
    uint64_t filesystemUsedBytes = 0;
};

// Optional, cumulative diagnostics for the most recent provider lifetime.
// "Source units" are backend-defined (for example CSV files or database
// segments); providers that do not expose this information may leave them zero.
struct StoreDiagnostics {
    uint64_t readOperations = 0;
    uint64_t sourceUnitsFound = 0;
    uint64_t sourceUnitsRead = 0;
    uint64_t recordsExamined = 0;
    uint64_t recordsRejected = 0;
    uint64_t recordsReturned = 0;
    uint64_t invalidValues = 0;
    uint16_t lastSeriesId = 0;
    StoreResult lastResult = StoreResult::NotSupported;
    char lastMessage[128] = {};
};

// Return true to continue iteration, false to stop early.
using SeriesVisitor = bool (*)(void* context, const SeriesDescriptor& series);
using SampleVisitor = bool (*)(void* context, const StoredSample& sample);

class Store {
public:
    virtual ~Store() = default;
    virtual const char* backendName() const { return "application"; }

    virtual StoreResult visitSeries(SeriesVisitor visitor, void* context) const = 0;
    virtual StoreResult visitSamples(const SampleQuery& query,
                                     SampleVisitor visitor,
                                     void* context) const = 0;
    virtual StorageStats stats() const = 0;

    // Optional provider diagnostics. The default marks this capability as
    // unsupported, preserving compatibility for simple stores.
    virtual StoreDiagnostics diagnostics() const { return StoreDiagnostics{}; }
};

} // namespace Telemetry
} // namespace EspSystem
