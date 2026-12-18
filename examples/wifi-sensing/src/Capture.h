#pragma once
#include "Motion.h"
#include <WebServer.h>

namespace sensing {
// Owned by loop(), just like the HTTP server. Retain a short pre-roll and
// use a cursor to allow a browser to record for longer without flash writes.
class Capture {
    static constexpr unsigned capacity = 100;
    std::array<Frame, capacity> frames{};
    uint64_t written = 0;

public:
    uint64_t count() const { return written; }
    const Frame& last() const { return frames[(written - 1) % capacity]; }
    void save(const Frame& frame) { frames[written++ % capacity] = frame; }

    void serve(WebServer& http, uint32_t boot) const {
        const bool paged = http.hasArg("after");
        uint64_t after = paged ? strtoull(http.arg("after").c_str(), nullptr, 10) : 0;
        if (after > written) { http.send(409, "text/plain", "Cursor from another boot"); return; }
        if (written - after > capacity) after = written - capacity;
        const uint64_t end = paged ? std::min(written, after + 24) : written;
        String row;
        if (!row.reserve(1600)) { http.send(503, "text/plain", "No buffer"); return; }
        http.sendHeader("Cache-Control", "no-store");
        http.sendHeader("Content-Disposition", "attachment; filename=csi.csv");
        http.setContentLength(CONTENT_LENGTH_UNKNOWN);
        http.send(200, "text/csv", "");
        row = "id,boot,ms,radio_us,rssi_dbm,first_invalid,length,rx_seq,tx_boot,tx_seq,tx_us";
        for (unsigned i = 0; i < MaxBytes / 2; ++i) {
            row += ",im"; row += i; row += ",re"; row += i;
        }
        row += '\n';
        http.sendContent(row);
        for (uint64_t i = after; i < end; ++i) {
            const Frame& f = frames[i % capacity];
            row.clear();
            row += static_cast<unsigned long long>(i + 1);
            row += ','; row += boot;
            row += ','; row += f.ms;
            row += ','; row += f.radioUs;
            row += ','; row += int(f.rssi);
            row += ','; row += int(f.invalidFirst);
            row += ','; row += f.length;
            row += ','; row += f.rxSequence;
            if (f.hasProbe) {
                row += ','; row += f.txBoot;
                row += ','; row += f.txSequence;
                row += ','; row += f.txUs;
            } else row += ",,,";
            for (unsigned j = 0; j < MaxBytes; ++j) {
                row += ',';
                if (j < f.length) row += int(f.iq[j]);
            }
            row += '\n';
            http.sendContent(row);
        }
        http.sendContent("");
    }
};
} // namespace sensing
