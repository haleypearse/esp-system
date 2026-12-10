#pragma once
#include <cstdint>
#include <cstdio>
#include <ctime>

namespace EspSystem { namespace Telemetry {

// Recent diagnostics survive a store outage and are available in RAM-only builds.
class EventQueue {
public:
    struct Event { int64_t epoch; char source[24]; char message[112]; };
    unsigned pendingCount() const { return count_; }
    const Event& pendingEvent(unsigned i) const { return events_[(head_ + i) % capacity]; }
    void logEvent(const char* source, const char* message) const {
        logEventAt(source, message, time(nullptr));
    }
    void logEventAt(const char* source, const char* message, int64_t epoch) const {
        if (count_ == capacity) popEvent();
        Event& event = events_[(head_ + count_++) % capacity];
        event.epoch = epoch;
        snprintf(event.source, sizeof(event.source), "%s", source);
        snprintf(event.message, sizeof(event.message), "%s", message);
    }

protected:
    void popEvent() const {
        head_ = (head_ + 1) % capacity;
        --count_;
    }

private:
    static constexpr unsigned capacity = 8;
    mutable Event events_[capacity]{};
    mutable unsigned head_ = 0, count_ = 0;
};

} }
