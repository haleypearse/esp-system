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
};

struct StorageStats {
    bool ready = false;
    uint64_t seriesCount = 0;
    uint64_t observationCount = 0;
    uint64_t eventCount = 0;
    uint64_t databaseBytes = 0;
    uint64_t filesystemTotalBytes = 0;
    uint64_t filesystemUsedBytes = 0;
};

// Return true to continue iteration, false to stop early.
using SeriesVisitor = bool (*)(void* context, const SeriesDescriptor& series);
using SampleVisitor = bool (*)(void* context, const StoredSample& sample);

class Store {
public:
    virtual ~Store() = default;

    virtual StoreResult visitSeries(SeriesVisitor visitor, void* context) const = 0;
    virtual StoreResult visitSamples(const SampleQuery& query,
                                     SampleVisitor visitor,
                                     void* context) const = 0;
    virtual StorageStats stats() const = 0;
};

} // namespace Telemetry
} // namespace EspSystem
