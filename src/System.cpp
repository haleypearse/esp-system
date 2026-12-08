#include "System.h"
#include <ESPmDNS.h>
#include <esp_system.h>
#ifdef ESP_SYSTEM_SQLITE
#include <LittleFS.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <sys/time.h>
#endif

namespace EspSystem {

System::System()
    : _web(_ota, _wifi)
{
}

void System::begin(const SystemConfig& config)
{
    _config = config;
    _deviceName = (_config.deviceName && *_config.deviceName)
                    ? String(_config.deviceName) : String("esp32");

    if (_config.manageWifi) {
        _wifi.begin(_config.wifiSsid, _config.wifiPassword, _deviceName.c_str());
    }

    String otaUser = _config.otaUsername ? String(_config.otaUsername) : String();
    String otaPass = _config.otaPassword ? String(_config.otaPassword) : String();
    String storedUser;
    String storedPass;
    if (otaUser.isEmpty() && _wifi.loadOtaCredentials(storedUser, storedPass)) {
        otaUser = storedUser;
        otaPass = storedPass;
    }
    if (!otaUser.isEmpty() && !otaPass.isEmpty()) _wifi.saveOtaCredentials(otaUser, otaPass);

    _ota.begin(_config.firmware, _config.rollbackConfirmationDelayMs);

    if (_config.updateManifestUrl && *_config.updateManifestUrl) {
        _httpSource.setManifestUrl(_config.updateManifestUrl);
        _httpSource.setRootCACertificate(_config.updateRootCaPem);
        _ota.setUpdateSource(&_httpSource);
        _remoteSourceConfigured = true;
        _remoteCheckPending = _config.checkForUpdateOnBoot;
    }

#ifdef ESP_SYSTEM_SQLITE
    _web.setSqliteStore(&_sqlite);
#endif
    if (_config.enableManagement) {
        // A separate DNS-SD service advertises the management endpoint without
        // claiming that the application's ordinary HTTP server is on this port.
        if (_config.managementPort == 0) {
            Serial.println("[ESP System] managementPort=0 is invalid; management server disabled");
        } else {
            // mDNS is started later when Wi-Fi is actually connected. The
            // management server itself can start before connectivity is ready.
            _web.begin(_config.firmware,
                       _deviceName.c_str(),
                       otaUser.c_str(),
                       otaPass.c_str(),
                       _config.managementPort);
        }
    }

#ifdef ESP_SYSTEM_SQLITE
    if (_config.enableSqliteTelemetry && !_customTelemetry) {
        _bootId = esp_random();
        if (!_bootId) _bootId = 1;
        _web.setTelemetryStore(&_sqlite);
        serviceTelemetry();
    }
#endif
    _started = true;
}

bool System::suspendWifi()
{
    if (!_started || !_config.manageWifi || !_wifi.connected()) return false;

    // Never interrupt an update check, a candidate awaiting installation, an
    // active upload/install, or the first-boot rollback health window.
    const OtaState state = _ota.status().state;
    if (state != OtaState::Idle &&
        state != OtaState::Confirmed &&
        state != OtaState::Failed) {
        return false;
    }

    // Stop the system-owned mDNS responder while the station interface is
    // still active. ensureMdns() will recreate it after reconnection. If
    // suspension itself fails, the next System::loop() also restores mDNS.
    if (_config.manageMdns && _mdnsInitialized) {
        MDNS.end();
        _mdnsInitialized = false;
        _mdnsServiceRegistered = false;
        _mdnsAttempted = false;
        _lastMdnsAttemptMs = 0;
    }

    return _wifi.suspend();
}

bool System::resumeWifi()
{
    if (!_started || !_config.manageWifi || !_wifi.suspended()) return false;
    return _wifi.resume();
}

void System::loop()
{
    if (!_started) return;

    if (_config.manageWifi) _wifi.loop();
    _web.loop();
    _ota.loop();
    ensureMdns();
#ifdef ESP_SYSTEM_SQLITE
    if (_config.enableSqliteTelemetry && !_customTelemetry) serviceTelemetry();
#endif

    if (!_remoteSourceConfigured) return;
    if (_ota.status().state == OtaState::UpdateAvailable) return;
    if (WiFi.status() != WL_CONNECTED) return;
    if (!_remoteCheckPending && _config.updateCheckIntervalMs == 0) return;

    const uint32_t now = millis();
    if (_remoteCheckPending || now - _lastRemoteCheckMs >= _config.updateCheckIntervalMs) {
        _remoteCheckPending = false;
        _lastRemoteCheckMs = now;
        _ota.checkForUpdate();
    }
}

#ifdef ESP_SYSTEM_SQLITE
Telemetry::Timestamp System::telemetryTimestamp() const {
    timeval now{};
    gettimeofday(&now, nullptr);
    Telemetry::Timestamp at;
    at.bootId = _bootId;
    at.monotonicMillis = esp_timer_get_time() / 1000;
    at.utcValid = now.tv_sec > 1700000000;
    if (at.utcValid) at.utcMillis = int64_t(now.tv_sec) * 1000 + now.tv_usec / 1000;
    return at;
}

void System::serviceTelemetry() {
    using namespace Telemetry;
    const SeriesDescriptor health[] = {
        {65000, "system.heap.free", "Free heap", "bytes", ValueType::UnsignedInteger, SeriesKind::Gauge, AggregationKind::NumericStatistics, false, 0, !_config.telemetrySeriesCount},
        {65001, "system.wifi.rssi", "Wi-Fi signal", "dBm", ValueType::SignedInteger}
    };
    const uint32_t now = millis();
    if (!_sqlite.ready()) {
        if (_nextTelemetryAttempt && int32_t(now - _nextTelemetryAttempt) < 0) return;
        _nextTelemetryAttempt = now + 60000;
        if (!LittleFS.begin(false, "/littlefs", 10, "filesystem")) {
            _sqlite.reportMountFailure();
            Serial.printf("[Telemetry] %s\n", _sqlite.lastError());
            return;
        }
        // Preserve a confirmed damaged database for export and diagnosis.
        const bool recovered = LittleFS.exists("/telemetry-recovered.db");
        bool opened = _sqlite.open(recovered ? "/littlefs/telemetry-recovered.db" : "/littlefs/telemetry.db");
        if (!opened && !recovered && _sqlite.corrupt()) {
            Serial.println("[Telemetry] Preserving corrupt telemetry.db; starting telemetry-recovered.db");
            opened = _sqlite.open("/littlefs/telemetry-recovered.db");
        }
        if (!opened ||
            !_sqlite.registerSeries(health, 2) ||
            !_sqlite.registerSeries(_config.telemetrySeries, _config.telemetrySeriesCount)) {
            Serial.printf("[Telemetry] %s\n", _sqlite.lastError());
            _sqlite.close();
            return;
        }
        _nextTelemetryAttempt = 0;
        _sampledHealth = false;
    }
    if (_sqlite.pendingCount() && now - _lastEventFlush >= 5000) {
        _lastEventFlush = now;
        _sqlite.flushEvents();
    }
    if (_sampledHealth && now - _lastHealthSample < 300000) return;
    _lastHealthSample = now;
    _sampledHealth = true;
    StoredSample samples[2];
    samples[0].seriesId = health[0].id;
    samples[0].valueType = health[0].valueType;
    samples[0].unsignedValue = ESP.getFreeHeap();
    samples[1].seriesId = health[1].id;
    samples[1].valueType = health[1].valueType;
    samples[1].hasValue = WiFi.status() == WL_CONNECTED;
    if (samples[1].hasValue) samples[1].signedValue = WiFi.RSSI();
    if (!_sqlite.append(telemetryTimestamp(), samples, 2)) {
        Serial.printf("[Telemetry] %s\n", _sqlite.lastError());
        if (!_sqlite.ready()) _nextTelemetryAttempt = now + 60000;
    }
}
#endif

void System::ensureMdns()
{
    if (!_config.enableManagement || _config.managementPort == 0 || _mdnsServiceRegistered) return;
    if (WiFi.status() != WL_CONNECTED) return;

    const uint32_t now = millis();
    if (_mdnsAttempted && now - _lastMdnsAttemptMs < 5000) return;
    _mdnsAttempted = true;
    _lastMdnsAttemptMs = now;

    // An application that already owns mDNS can set manageMdns=false. In that
    // mode, System assumes MDNS.begin() has been called by the application and
    // only adds its own service record. Registration is retried on failure.
    if (!_mdnsInitialized) {
        if (_config.manageMdns) {
            if (!MDNS.begin(_deviceName.c_str())) {
                Serial.println("[ESP System] mDNS initialization failed; will retry");
                return;
            }
        }
        _mdnsInitialized = true;
    }

    // The host name is shared; only the management service/port is distinct.
    // addService() returns false on failure, so a later loop can retry.
    _mdnsServiceRegistered = MDNS.addService("esp-system", "tcp", _config.managementPort);
    if (!_mdnsServiceRegistered) {
        Serial.println("[ESP System] mDNS management service registration failed; will retry");
    }
}

} // namespace EspSystem
