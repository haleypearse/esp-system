#pragma once
#include "Motion.h"
#include <telemetry/TelemetryStore.h>

namespace sensing {
namespace t = EspSystem::Telemetry;

// One record every five seconds. Preserve a brief crossing even when a
// browser is absent. No filesystem or wall clock is needed.
class History final : public t::Store {
    static constexpr t::SeriesDescriptor channels[] = {
        {1, "csi.peak", "Peak motion energy", "%", t::ValueType::Float64,
         t::SeriesKind::Gauge, t::AggregationKind::NumericStatistics, false, 2, true},
        {2, "csi.drift", "Peak shift from quiet", "%"},
        {3, "csi.rssi", "Mean probe RSSI", "dBm"},
        {4, "csi.frames", "Minimum usable frames in 1 s", "frames"},
        {5, "csi.coverage", "Valid decisions", "%"}
    };
    static constexpr unsigned capacity = 240;
    struct Row {
        uint64_t ms;
        float peak, drift, rssi, frames, coverage;
    };
    std::array<Row, capacity> rows{};
    Row pending{};
    unsigned ticks = 0, valid = 0;
    uint64_t written = 0, start = 0;
    uint32_t boot = 0;
public:
    void begin(uint32_t bootId, uint64_t now) { boot = bootId; start = now; }
    void append(uint64_t ms, const Result& r) {
        if (!ticks || r.count < pending.frames) pending.frames = r.count;
        ++ticks;
        if (r.state == State::Motion || r.state == State::Quiet) {
            ++valid;
            pending.peak = std::max(pending.peak, r.level);
            pending.drift = std::max(pending.drift, r.drift);
            pending.rssi += r.rssi;
        }
        if (ms - start < 5000) return;
        if (valid) pending.rssi /= valid;
        pending.coverage = std::min(100.f, 100.f * valid * PeriodMs / (ms - start));
        pending.ms = ms;
        rows[written++ % capacity] = pending;
        start = ms;
        pending = {};
        ticks = valid = 0;
    }
    const char* backendName() const override { return "CSI RAM"; }
    t::StorageStats stats() const override {
        t::StorageStats s{};
        s.ready = true;
        s.seriesCount = sizeof(channels) / sizeof(channels[0]);
        s.observationCount = std::min<uint64_t>(written, capacity) * s.seriesCount;
        s.dataBytes = sizeof(rows);
        return s;
    }
    t::StoreResult visitSeries(t::SeriesVisitor visitor, void* ctx) const override {
        for (const auto& channel : channels) if (!visitor(ctx, channel)) break;
        return t::StoreResult::Ok;
    }
    t::StoreResult visitSamples(const t::SampleQuery& query, t::SampleVisitor visitor, void* ctx) const override {
        const auto id = query.seriesId;
        if (!id || id > stats().seriesCount) return t::StoreResult::NotFound;
        unsigned sent = 0;
        for (uint64_t n = written; n && written - n < capacity; --n) {
            if (query.beforeRecordId && n >= query.beforeRecordId) continue;
            const Row& row = rows[(n-1) % capacity];
            const float values[] = {row.peak, row.drift, row.rssi, row.frames, row.coverage};
            t::StoredSample sample;
            sample.seriesId = id;
            sample.recordId = n;
            sample.acquiredAt.bootId = boot;
            sample.acquiredAt.monotonicMillis = row.ms;
            sample.hasValue = id > 3 || row.coverage > 0;
            sample.floatingValue = values[id-1];
            if (!sample.hasValue) sample.qualityFlags = t::qualityBits(t::Quality::Invalid);
            if (!visitor(ctx, sample) || (query.limit && ++sent == query.limit)) break;
        }
        return t::StoreResult::Ok;
    }
};
} // namespace sensing
