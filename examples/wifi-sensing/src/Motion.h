#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace sensing {

constexpr unsigned Rate = 50;
constexpr unsigned PeriodMs = 200;
constexpr unsigned LearnSteps = 40;
constexpr unsigned MinFrames = 30;
constexpr unsigned Bins = 44;
constexpr unsigned MaxBytes = 256;
using Shape = std::array<float, Bins>;

// Use the middle of each half of the HT20 response. Keep this mask fixed even
// when first_word_invalid changes. Index by driver order, not RF frequency.
constexpr unsigned bin(unsigned i) { return i < 22 ? i + 5 : i + 15; }

struct Frame {
    uint32_t ms, radioUs;
    uint32_t txBoot, txSequence, txUs;
    uint16_t length, rxSequence;
    bool hasProbe;
    int8_t rssi;
    bool invalidFirst;
    int8_t iq[MaxBytes]; // imaginary, real, ...
};

inline bool normalize(const Frame& frame, Shape& shape) {
    if (frame.length != 128 && frame.length != 256) return false;
    float sum = 0;
    for (unsigned i = 0; i < Bins; ++i) {
        const auto* pair = &frame.iq[2 * bin(i)];
        const int power = pair[0] * pair[0] + pair[1] * pair[1];
        sum += power;
        shape[i] = std::sqrt(float(power));
    }
    if (sum < Bins) return false;
    const float scale = std::sqrt(Bins / sum);
    for (float& value : shape) value *= scale;
    return true;
}

enum class State { Lost, NoCsi, Sparse, Learning, Quiet, Motion };
inline const char* label(State state) {
    constexpr const char* names[] = {"no probes", "no CSI", "sparse CSI", "learning", "quiet", "motion"};
    return names[static_cast<unsigned>(state)];
}

struct Result {
    State state = State::Lost;
    unsigned count = 0;
    float level = 0, drift = 0, rssi = 0, jitter = 0;
    bool valid = false;
};

// Called from one task. Unsigned differences tolerate millis() rollover.
class Detector {
    struct Sample { uint32_t ms; int8_t rssi; Shape shape; };
    std::array<Sample, 64> window{};
    unsigned next = 0, used = 0;
    Shape reference{};
    std::array<float, LearnSteps> training{};
    unsigned learned = 0, streak = 0;
    float floor = 0, margin = 0;
    bool moving = false;

    void expire(uint32_t now) {
        while (used && now - window[(next + window.size() - used) % window.size()].ms >= 1000) --used;
    }

    void train(const Shape& mean, float level) {
        training[learned++] = level;
        for (unsigned i = 0; i < Bins; ++i)
            reference[i] += (mean[i] - reference[i]) / learned;
        if (!ready()) return;
        std::sort(training.begin(), training.end());
        floor = training[LearnSteps / 2];
        for (auto& v : training) v = std::abs(v - floor);
        std::sort(training.begin(), training.end());
        // Robust spread plus a floor for a nearly noiseless calibration.
        margin = std::max({0.55f, 0.30f * floor, 6.f * training[LearnSteps / 2]});
    }

public:
    void calibrate() {
        used = next = streak = learned = 0;
        moving = false;
        floor = margin = 0;
        reference.fill(0);
    }

    unsigned progress() const { return learned; }
    bool ready() const { return learned == LearnSteps; }
    const Shape& baseline() const { return reference; }
    float noise() const { return floor; }
    float threshold(float multiplier) const { return floor + margin * multiplier; }
    const Shape& latest() const { return window[(next + window.size() - 1) % window.size()].shape; }

    bool push(const Frame& frame) {
        Shape shape;
        if (!normalize(frame, shape)) return false;
        expire(frame.ms);
        window[next] = {frame.ms, frame.rssi, shape};
        next = (next + 1) % window.size();
        if (used < window.size()) ++used;
        return true;
    }

    Result evaluate(uint32_t now, bool probesFresh, float multiplier) {
        expire(now);
        Result r;
        r.count = used;
        const bool fresh = used && now - window[(next + window.size() - 1) % window.size()].ms < 300;
        if (!probesFresh || !fresh || used < MinFrames) {
            r.state = !probesFresh ? State::Lost : !fresh ? State::NoCsi : State::Sparse;
            streak = 0;
            moving = false;
            return r;
        }
        r.valid = true;
        Shape mean{};
        // Welford's recurrence, summed across the selected bins.
        float energy = 0;
        for (unsigned j = 0; j < used; ++j) {
            const auto& sample = window[(next + window.size() - 1 - j) % window.size()];
            const float weight = 1.f / (1 + j);
            const float delta = sample.rssi - r.rssi;
            r.rssi += delta * weight;
            r.jitter += delta * (sample.rssi - r.rssi);
            for (unsigned i = 0; i < Bins; ++i) {
                const float d = sample.shape[i] - mean[i];
                mean[i] += d * weight;
                energy += d * (sample.shape[i] - mean[i]);
            }
        }
        r.jitter = std::sqrt(r.jitter / used);
        r.level = 100.f * std::sqrt(energy / (used * Bins));
        if (!ready()) train(mean, r.level);
        if (!ready()) {
            r.state = State::Learning;
            return r;
        }
        for (unsigned i = 0; i < Bins; ++i) {
            const float d = mean[i] - reference[i];
            r.drift += d * d;
        }
        r.drift = 100.f * std::sqrt(r.drift / Bins);
        const float trigger = threshold(multiplier);
        const float release = floor + 0.55f * (trigger - floor);
        const bool changing = moving ? r.level < release : r.level > trigger;
        streak = changing ? streak + 1 : 0;
        if (streak >= (moving ? 3u : 2u)) {
            moving = !moving;
            streak = 0;
        }
        r.state = moving ? State::Motion : State::Quiet;
        return r;
    }
};
} // namespace sensing
