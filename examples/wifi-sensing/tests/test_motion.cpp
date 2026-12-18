#include "History.h"
#include <cassert>
#include <cstdio>
#include <vector>

using namespace sensing;

static Frame example(uint32_t ms, int tilt = 0, int gain = 1) {
    Frame f{};
    f.ms = ms;
    f.rssi = -60;
    f.length = 128;
    for (unsigned i = 0; i < Bins; ++i)
        f.iq[2 * bin(i)] = gain * (30 + (i < Bins/2 ? tilt : -tilt));
    return f;
}

int main() {
    Detector detector;
    Frame empty{};
    empty.length = 128;
    assert(!detector.push(empty));
    auto invalid = example(10);
    for (int len : {0, 64, 127, 129, 257}) {
        invalid.length = len;
        assert(!detector.push(invalid));
    }
    uint32_t ms = UINT32_MAX - 4000;
    auto tick = [&](int tilt, bool walking = false) {
        for (int j = 0; j < 10; ++j) {
            ms += 20;
            auto f = example(ms, (walking && j >= 5) ? -tilt : tilt, j % 2 + 1);
            // Changing receiver gain, RSSI, invalid word and trailing bytes
            // must not become motion in an otherwise static channel.
            f.invalidFirst = true;
            f.iq[0] = j*10;
            f.rssi += 2*j;
            if (j % 2) { f.length = 256; f.iq[151] = -120; }
            assert(detector.push(f));
        }
        return detector.evaluate(ms, true, 1);
    };
    assert(tick(0).state == State::Sparse);
    for (int i = 0; i < 45; ++i) tick(0);
    auto r = tick(0);
    assert(r.state == State::Quiet && r.count == Rate);
    assert(r.level < 0.001f && r.jitter > 4 && detector.ready());
    for (int j = 0; j < 4; ++j) r = tick(8, true);
    assert(r.state == State::Motion && r.level > 10);
    for (int j = 0; j < 10; ++j) r = tick(8);
    assert(r.state == State::Quiet && r.drift > 20 && r.level < 0.01f);
    assert(detector.evaluate(ms + 350, true, 1).state == State::NoCsi);
    assert(detector.evaluate(ms + 500, false, 1).state == State::Lost);
    assert(detector.evaluate(ms + 5000, true, 1).count == 0);
    detector.calibrate();
    assert(!detector.ready() && detector.progress() == 0);

    History history;
    history.begin(42, 0);
    for (unsigned i = 1; i <= 251 * 25; ++i) {
        Result observation{};
        if (i <= 250 * 25) {
            observation.state = State::Quiet;
            observation.level = i % 25 == 4 ? 8 : 1;
        }
        history.append(i * PeriodMs, observation);
    }
    auto collect = [](void* context, const t::StoredSample& sample) {
        static_cast<std::vector<t::StoredSample>*>(context)->push_back(sample);
        return true;
    };
    std::vector<t::StoredSample> samples;
    assert(history.visitSamples({1,0}, collect, &samples) == t::StoreResult::Ok);
    assert(samples.size() == 240 && !samples[0].hasValue && samples[1].floatingValue == 8);
    assert(samples.back().recordId == 12 && samples[0].acquiredAt.bootId == 42);
    samples.clear();
    history.visitSamples({5,2,250}, collect, &samples);
    assert(samples.size() == 2 && samples.front().recordId == 249 && samples[0].floatingValue == 100);
    assert(history.visitSamples({10,0}, collect, &samples) == t::StoreResult::NotFound);
    puts("Motion, stale-link, wraparound and RAM telemetry tests passed");
}
