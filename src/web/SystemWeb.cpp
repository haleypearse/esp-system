#include "SystemWeb.h"
#include "../telemetry/SqliteStore.h"
#include "../ota/OtaManager.h"
#include "../connectivity/WifiService.h"
#include "../telemetry/TelemetryStore.h"
#include "TelemetryPage.h"
#include <ArduinoJson.h>
#include <Update.h>
#include <LittleFS.h>
#include <esp_ota_ops.h>
#include "ConfigurationPage.h"
#include <esp_system.h>
#ifndef ESP_SYSTEM_SQLITE
#include <Preferences.h>
#endif
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace EspSystem {

namespace {
#ifndef ESP_SYSTEM_SQLITE
struct BootHistory {
    uint32_t number;
    int reasons[4];
    int64_t times[4];
};
#endif

String htmlEscape(const String& input)
{
    String out;
    out.reserve(input.length());
    for (size_t i = 0; i < input.length(); ++i) {
        switch (input[i]) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out += input[i]; break;
        }
    }
    return out;
}

void appendUnsigned(String& out, uint64_t value)
{
    char buffer[24];
    snprintf(buffer, sizeof(buffer), "%llu",
             static_cast<unsigned long long>(value));
    out += buffer;
}

void appendSigned(String& out, int64_t value)
{
    char buffer[24];
    snprintf(buffer, sizeof(buffer), "%lld",
             static_cast<long long>(value));
    out += buffer;
}

void appendDouble(String& out, double value)
{
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%.17g", value);
    out += buffer;
}

void appendJsonString(String& out, const char* value)
{
    out += '"';
    if (value) {
        for (const unsigned char* p =
                 reinterpret_cast<const unsigned char*>(value); *p; ++p) {
            switch (*p) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (*p < 0x20) {
                        char escaped[7];
                        snprintf(escaped, sizeof(escaped), "\\u%04x", *p);
                        out += escaped;
                    } else {
                        out += static_cast<char>(*p);
                    }
                    break;
            }
        }
    }
    out += '"';
}

const char* storeResultName(Telemetry::StoreResult result)
{
    switch (result) {
        case Telemetry::StoreResult::Ok: return "ok";
        case Telemetry::StoreResult::NotReady: return "not_ready";
        case Telemetry::StoreResult::InvalidQuery: return "invalid_query";
        case Telemetry::StoreResult::NotFound: return "not_found";
        case Telemetry::StoreResult::NotSupported: return "not_supported";
        case Telemetry::StoreResult::IoError: return "io_error";
        default: return "unknown";
    }
}

struct SeriesJsonContext {
    explicit SeriesJsonContext(String& value) : body(value) {}
    String& body;
    bool first = true;
};

bool appendSeriesJson(void* opaque, const Telemetry::SeriesDescriptor& series)
{
    auto& context = *static_cast<SeriesJsonContext*>(opaque);
    if (!context.first) context.body += ',';
    context.first = false;

    context.body += "{\"id\":";
    context.body += String(series.id);
    context.body += ",\"key\":";
    appendJsonString(context.body, series.key);
    context.body += ",\"name\":";
    appendJsonString(context.body, series.name);
    context.body += ",\"unit\":";
    appendJsonString(context.body, series.unit);
    context.body += ",\"value_type\":";
    context.body += String(static_cast<uint8_t>(series.valueType));
    context.body += ",\"kind\":";
    context.body += String(static_cast<uint8_t>(series.kind));
    context.body += ",\"aggregation\":";
    context.body += String(static_cast<uint8_t>(series.aggregation));
    context.body += ",\"precision\":";
    context.body += String(int(series.precision));
    context.body += ",\"range_seconds\":";
    context.body += String(series.rangeSeconds);
    context.body += ",\"visible_by_default\":";
    context.body += series.visibleByDefault ? "true" : "false";
    context.body += ",\"event_driven\":";
    context.body += series.eventDriven ? "true" : "false";
    context.body += '}';
    return true;
}

void appendSampleValueJson(String& out, const Telemetry::StoredSample& sample)
{
    if (!sample.hasValue) {
        out += "null";
        return;
    }

    switch (sample.valueType) {
        case Telemetry::ValueType::Float64:
            if (std::isfinite(sample.floatingValue)) appendDouble(out, sample.floatingValue);
            else out += "null";
            break;
        case Telemetry::ValueType::UnsignedInteger:
            appendUnsigned(out, sample.unsignedValue);
            break;
        case Telemetry::ValueType::Boolean:
            out += sample.signedValue ? "true" : "false";
            break;
        case Telemetry::ValueType::SignedInteger:
        case Telemetry::ValueType::Enumeration:
        default:
            appendSigned(out, sample.signedValue);
            break;
    }
}

String sampleValueCsv(const Telemetry::StoredSample& sample)
{
    if (!sample.hasValue) return String();
    String value;
    value.reserve(32);
    switch (sample.valueType) {
        case Telemetry::ValueType::Float64:
            if (std::isfinite(sample.floatingValue)) appendDouble(value, sample.floatingValue);
            break;
        case Telemetry::ValueType::UnsignedInteger:
            appendUnsigned(value, sample.unsignedValue);
            break;
        case Telemetry::ValueType::Boolean:
            value = sample.signedValue ? "true" : "false";
            break;
        case Telemetry::ValueType::SignedInteger:
        case Telemetry::ValueType::Enumeration:
        default:
            appendSigned(value, sample.signedValue);
            break;
    }
    return value;
}

bool parseUnsignedArg(const String& text, uint64_t& value)
{
    if (text.isEmpty() || text[0] == '-') return false;
    char* end = nullptr;
    const unsigned long long parsed = strtoull(text.c_str(), &end, 10);
    if (end == text.c_str() || !end || *end != 0) return false;
    value = static_cast<uint64_t>(parsed);
    return true;
}

bool parseSampleQuery(WebServer& server,
                      Telemetry::SampleQuery& query,
                      bool exportAll,
                      String& error)
{
    uint64_t parsed = 0;
    if (!server.hasArg("series_id") ||
        !parseUnsignedArg(server.arg("series_id"), parsed) ||
        parsed == 0 || parsed > UINT16_MAX) {
        error = "series_id must be an integer from 1 to 65535";
        return false;
    }
    query.seriesId = static_cast<uint16_t>(parsed);

    if (server.hasArg("limit")) {
        if (!parseUnsignedArg(server.arg("limit"), parsed) ||
            (!exportAll && parsed == 0) ||
            parsed > (exportAll ? UINT16_MAX : 500)) {
            error = exportAll ? "limit must be 0 or a positive 16-bit value"
                              : "limit must be between 1 and 500";
            return false;
        }
        query.limit = static_cast<uint16_t>(parsed);
    } else {
        query.limit = exportAll ? 0 : 250;
    }

    if (server.hasArg("before_id")) {
        if (!parseUnsignedArg(server.arg("before_id"), parsed) || parsed == 0) {
            error = "before_id must be a positive integer";
            return false;
        }
        query.beforeRecordId = parsed;
    }
    return true;
}

struct SampleJsonContext {
    WebServer& server;
    String buffer;
    bool first = true;
    uint64_t oldestId = 0;
    uint32_t count = 0;

    explicit SampleJsonContext(WebServer& s) : server(s) { buffer.reserve(1200); }
};

bool appendSampleJson(void* opaque, const Telemetry::StoredSample& sample)
{
    auto& context = *static_cast<SampleJsonContext*>(opaque);
    if (!context.first) context.buffer += ',';
    context.first = false;

    context.buffer += "{\"id\":";
    appendUnsigned(context.buffer, sample.recordId);
    context.buffer += ",\"series_id\":";
    context.buffer += String(sample.seriesId);
    context.buffer += ",\"value_type\":";
    context.buffer += String(static_cast<uint8_t>(sample.valueType));
    context.buffer += ",\"utc_ms\":";
    if (sample.acquiredAt.utcValid) appendSigned(context.buffer, sample.acquiredAt.utcMillis);
    else context.buffer += "null";
    context.buffer += ",\"monotonic_ms\":";
    appendUnsigned(context.buffer, sample.acquiredAt.monotonicMillis);
    context.buffer += ",\"boot_id\":";
    context.buffer += String(sample.acquiredAt.bootId);
    context.buffer += ",\"value\":";
    appendSampleValueJson(context.buffer, sample);
    if (sample.represented) {
        context.buffer += ",\"count\":";
        appendUnsigned(context.buffer,sample.represented);
        context.buffer += ",\"end\":";
        appendSigned(context.buffer,sample.endUtcMillis);
        context.buffer += ",\"low\":";
        appendDouble(context.buffer,sample.minimum);
        context.buffer += ",\"high\":";
        appendDouble(context.buffer,sample.maximum);
    }
    context.buffer += ",\"quality_flags\":";
    context.buffer += String(sample.qualityFlags);
    context.buffer += ",\"sequence\":";
    if (sample.hasSequence) appendUnsigned(context.buffer, sample.sequence);
    else context.buffer += "null";
    context.buffer += '}';

    if (context.oldestId == 0 || sample.recordId < context.oldestId) {
        context.oldestId = sample.recordId;
    }
    ++context.count;

    if (context.buffer.length() >= 900) {
        context.server.sendContent(context.buffer);
        context.buffer = "";
    }
    return true;
}

struct SampleCsvContext {
    WebServer& server;
    String buffer;
    explicit SampleCsvContext(WebServer& s) : server(s) { buffer.reserve(1200); }
};

bool appendSampleCsv(void* opaque, const Telemetry::StoredSample& sample)
{
    auto& context = *static_cast<SampleCsvContext*>(opaque);
    appendUnsigned(context.buffer, sample.recordId);
    context.buffer += ',';
    context.buffer += String(sample.seriesId);
    context.buffer += ',';
    context.buffer += String(static_cast<uint8_t>(sample.valueType));
    context.buffer += ',';
    if (sample.acquiredAt.utcValid) appendSigned(context.buffer, sample.acquiredAt.utcMillis);
    context.buffer += ',';
    appendUnsigned(context.buffer, sample.acquiredAt.monotonicMillis);
    context.buffer += ',';
    context.buffer += String(sample.acquiredAt.bootId);
    context.buffer += ',';
    context.buffer += sampleValueCsv(sample);
    context.buffer += ',';
    context.buffer += String(sample.qualityFlags);
    context.buffer += ',';
    if (sample.hasSequence) appendUnsigned(context.buffer, sample.sequence);
    context.buffer += ',';
    appendUnsigned(context.buffer,sample.represented ? sample.represented : 1);
    context.buffer += ',';
    if (sample.represented) appendSigned(context.buffer,sample.endUtcMillis);
    context.buffer += ',';
    if (sample.represented) appendDouble(context.buffer,sample.minimum);
    context.buffer += ',';
    if (sample.represented) appendDouble(context.buffer,sample.maximum);
    context.buffer += static_cast<char>(10);

    if (context.buffer.length() >= 900) {
        context.server.sendContent(context.buffer);
        context.buffer = "";
    }
    return true;
}

} // namespace

SystemWeb::SystemWeb(OtaManager& ota, WifiService& wifi)
    : _ota(ota), _wifi(wifi)
{
}

void SystemWeb::setTelemetryStore(Telemetry::Store* store,
                                  bool requireAuthentication)
{
    _telemetryStore = store;
    _telemetryRequireAuthentication = requireAuthentication;
}

void SystemWeb::begin(const FirmwareInfo& firmware,
                      const char* hostname,
                      const char* otaUsername,
                      const char* otaPassword,
                      uint16_t managementPort)
{
    if (managementPort == 0) {
        Serial.println("[ESP System] Management port 0 is invalid; server not started");
        return;
    }

    _port = managementPort;
    _server.reset(new WebServer(_port));
    _firmware = firmware;
    _hostname = hostname && *hostname ? String(hostname) : String("esp32");
    _otaUsername = otaUsername ? String(otaUsername) : String();
    _otaPassword = otaPassword ? String(otaPassword) : String();

    const char* requestHeaders[] = {"Origin", "Host"};
    _server->collectHeaders(requestHeaders, 2);
    setupRoutes();
    _server->begin();
    _enabled = true;
    char restart[100];
    snprintf(restart, sizeof(restart), "Reset reason %d, firmware %.48s", int(esp_reset_reason()), _firmware.version.c_str());
#ifdef ESP_SYSTEM_SQLITE
    logEvent("system.restart", restart);
#else
    // Record resets before network time is available, including rapid reboot loops.
    Preferences prefs;
    BootHistory history{};
    if (prefs.begin("esp-audit", false)) {
        if (prefs.getBytesLength("boots1") == sizeof(history))
            prefs.getBytes("boots1", &history, sizeof(history));
        const unsigned index = history.number % 4;
        history.reasons[index] = int(esp_reset_reason());
        history.times[index] = time(nullptr);
        ++history.number;
        const bool saved = prefs.putBytes("boots1", &history, sizeof(history)) == sizeof(history);
        _bootRecorded = saved;
        prefs.end();
        for (uint32_t age = history.number < 4 ? history.number : 4; age; --age) {
            const uint32_t slot = (history.number - age) % 4;
            snprintf(restart, sizeof(restart), "Boot %lu, reset reason %d",
                     static_cast<unsigned long>(history.number - age + 1), history.reasons[slot]);
            _ramEvents.logEventAt("system.restart", restart, history.times[slot]);
        }
        if (!saved) logEvent("audit.error", "Could not save restart history");
    } else {
        logEvent("system.restart", restart);
    }
#endif
}

void SystemWeb::loop()
{
    if (!_enabled || !_server) return;
    const bool connected = _wifi.connected();
    if (connected != _lastConnected) {
        _lastConnected = connected;
        logEvent("wifi", connected ? "Station connected" : "Station disconnected");
    }
    const time_t now = time(nullptr);
    if (!_clockReady && now > 1700000000) {
        _clockReady = true;
        const time_t boot = now - millis() / 1000;
#ifndef ESP_SYSTEM_SQLITE
        // Anchor the most recent reboot once, so it has a date on subsequent boots.
        Preferences prefs;
        BootHistory history{};
        if (_bootRecorded && prefs.begin("esp-audit", false)) {
            if (prefs.getBytes("boots1", &history, sizeof(history)) == sizeof(history) && history.number) {
                const unsigned index = (history.number - 1) % 4;
                if (history.times[index] < 1700000000) {
                    history.times[index] = boot;
                    prefs.putBytes("boots1", &history, sizeof(history));
                }
            }
            prefs.end();
        }
#endif
        char message[96] = "Clock synchronized";
        struct tm utc{};
        if (gmtime_r(&boot, &utc))
            strftime(message, sizeof(message), "Clock available, estimated restart %Y-%m-%d %H:%M:%S UTC", &utc);
        logEvent("system.clock", message);
    }
    _server->handleClient();
}

bool SystemWeb::originAllowed()
{
    // Modern browsers send Origin on POSTs. Reject cross-origin browser POSTs
    // before processing state-changing update actions. Non-browser clients that
    // omit Origin remain supported and must still authenticate.
    const String origin = _server ? _server->header("Origin") : String();
    if (origin.isEmpty()) return true;

    const String host = _server->header("Host");
    const String expected = String("http://") + host;
    if (!host.isEmpty() && origin.equalsIgnoreCase(expected)) return true;

    _server->send(403, "text/plain; charset=utf-8", "Cross-origin update request rejected.");
    return false;
}

bool SystemWeb::authenticateUpdate()
{
    if (!_server) return false;
    if (_otaUsername.isEmpty() || _otaPassword.isEmpty()) {
        _server->send(503, "text/plain; charset=utf-8",
                      "OTA management is unavailable: configure otaUsername and otaPassword.");
        return false;
    }
    if (_server->authenticate(_otaUsername.c_str(), _otaPassword.c_str())) return true;
    _server->requestAuthentication(BASIC_AUTH, "ESP System OTA");
    return false;
}

bool SystemWeb::onStationSubnet(const IPAddress& peer)
{
    const uint32_t mask = WiFi.subnetMask();
    const uint32_t local = WiFi.localIP();
    const uint32_t address = peer;
    return WiFi.status() == WL_CONNECTED && local && mask && address &&
           (local & mask) == (address & mask);
}

bool SystemWeb::authenticateTelemetry()
{
    if (!_server) return false;
    if (!_telemetryRequireAuthentication) return true;
    if (_lanTelemetry && _server->method() == HTTP_GET &&
        onStationSubnet(_server->client().remoteIP())) return true;
    if (_otaUsername.isEmpty() || _otaPassword.isEmpty()) {
        _server->send(503, "text/plain; charset=utf-8",
                      "Telemetry authentication requires otaUsername and otaPassword, "
                      "or disable authentication for this trusted LAN.");
        return false;
    }
    if (_server->authenticate(_otaUsername.c_str(), _otaPassword.c_str())) return true;
    _server->requestAuthentication(BASIC_AUTH, "ESP System Telemetry");
    return false;
}

void SystemWeb::setupRoutes()
{
    _server->on("/", HTTP_GET, [this]() { handleRoot(); });
    _server->on("/update", HTTP_GET, [this]() { handleUpdatePage(); });
    _server->on("/telemetry", HTTP_GET, [this]() { handleTelemetryPage(); });
    _server->on("/api/system", HTTP_GET, [this]() { handleStatus(); });
    if (_readConfig && _writeConfig) {
        _server->on("/configuration", HTTP_GET, [this]() {
            if (authenticateUpdate()) _server->send_P(200,"text/html; charset=utf-8",kConfigurationPage);
        });
        _server->on("/api/system/config", HTTP_GET, [this]() {
            if (!authenticateUpdate()) return;
            _server->sendHeader("Cache-Control","no-store");
            const String body = _readConfig();
            if (!body.length()) _server->send(503,"text/plain","Configuration unavailable");
            else _server->send(200,"application/json",body);
        });
        _server->on("/api/system/config", HTTP_POST, [this]() {
            if (!originAllowed() || !authenticateUpdate()) return;
            const String body = _server->arg("plain");
            if (!body.length() || body.length() > 4096) {
                _server->send(400,"text/plain","Expected a JSON document up to 4096 bytes");
                return;
            }
            String message;
            const int status = _writeConfig(body,message);
            if (status == 200) logEvent("config.save","Device configuration updated");
            _server->send(status,"text/plain; charset=utf-8",message);
        });
    }
#ifndef ESP_SYSTEM_SQLITE
    if (_filesystemChanged)
#endif
        setupFilesystemRoutes();
    _server->on("/api/system/events", HTTP_GET, [this]() { handleEvents(); });
#ifdef ESP_SYSTEM_SQLITE
    _server->on("/api/telemetry/sql", HTTP_POST, [this]() { handleTelemetrySql(); });
#endif
    _server->on("/api/telemetry/series", HTTP_GET, [this]() { handleTelemetrySeries(); });
    _server->on("/api/telemetry/samples", HTTP_GET, [this]() { handleTelemetrySamples(); });
    _server->on("/api/telemetry/export.csv", HTTP_GET, [this]() { handleTelemetryCsv(); });
    _server->on("/api/update/check", HTTP_POST, [this]() {
        if (!originAllowed() || !authenticateUpdate()) return;
        const bool found = _ota.checkForUpdate();
        _server->send(found ? 200 : 204, "application/json", found ? "{\"available\":true}" : "");
    });
    _server->on("/api/update/install", HTTP_POST, [this]() {
        if (!originAllowed() || !authenticateUpdate()) return;
        const bool ok = _ota.installAvailable();
        if (!ok) {
            JsonDocument doc;
            doc["ok"] = false;
            doc["message"] = _ota.status().message;
            String body;
            serializeJson(doc, body);
            _server->send(409, "application/json", body);
            return;
        }
        _server->send(200, "application/json", "{\"ok\":true}");
    });

    // Browser upload is multipart/form-data POST /api/update/upload.
    _server->on("/api/update/upload", HTTP_POST,
               [this]() { handleUpdateRequest(); },
               [this]() { handleUpload(); });

    _server->onNotFound([this]() { handleNotFound(); });
}

void SystemWeb::handleRoot()
{
    _server->send(200, "text/html; charset=utf-8", htmlPage());
}

void SystemWeb::handleStatus()
{
    JsonDocument doc;
    doc["product"] = _firmware.product;
    doc["hardware"] = _firmware.hardware;
    doc["version"] = _firmware.version;
    doc["build"] = _firmware.build;
    doc["git"] = _firmware.git;
    doc["config_schema"] = _firmware.configSchema;
    doc["api_version"] = _firmware.apiVersion;
    doc["hostname"] = _hostname;
    doc["ip"] = _wifi.address().toString();
    doc["wifi_connected"] = _wifi.connected();
    doc["ota_state"] = static_cast<int>(_ota.status().state);
    doc["ota_message"] = _ota.status().message;
    doc["update_version"] = _ota.status().candidateVersion;
    doc["update_source"] = _ota.status().source;
    doc["rollback_available"] = _ota.rollbackAvailable();
    doc["management_port"] = _port;
    doc["heap_total"] = ESP.getHeapSize();
    doc["heap_free"] = ESP.getFreeHeap();
    doc["heap_min_free"] = ESP.getMinFreeHeap();
    doc["heap_largest_block"] = ESP.getMaxAllocHeap();
    doc["app_bytes"] = ESP.getSketchSize();
    const esp_partition_t* running = esp_ota_get_running_partition();
    if (running) doc["app_capacity"] = running->size;
    if (_filesystemChanged
#ifdef ESP_SYSTEM_SQLITE
        || _sqlite
#endif
    ) {
        doc["filesystem_total"] = LittleFS.totalBytes();
        doc["filesystem_used"] = LittleFS.usedBytes();
    }
    doc["telemetry_available"] = (_telemetryStore != nullptr);
    if (_telemetryStore) doc["telemetry_backend"] = _telemetryStore->backendName();
#ifdef ESP_SYSTEM_SQLITE
    if (_sqlite && _telemetryStore == _sqlite) {
        const auto stats = _sqlite->stats();
        doc["telemetry_ready"] = stats.ready;
        doc["telemetry_series"] = stats.seriesCount;
        doc["telemetry_observations"] = stats.observationCount;
        if (!_sqlite->ready()) doc["telemetry_error"] = _sqlite->lastError();
        if (*_sqlite->lastError()) doc["telemetry_last_diagnostic"] = _sqlite->lastError();
    }
#endif

    String body;
    serializeJson(doc, body);
    _server->send(200, "application/json", body);
}

void SystemWeb::handleTelemetryPage()
{
    if (!authenticateTelemetry()) return;
    if (!_telemetryStore) {
        _server->send(503, "text/html; charset=utf-8",
            "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
            "<title>Telemetry unavailable</title></head><body style='font-family:system-ui;max-width:720px;margin:40px auto;padding:0 18px'>"
            "<h1>Telemetry viewer</h1><p>No telemetry storage provider is registered by this firmware.</p>"
            "<p>The shared viewer is installed, but a storage backend must be connected before it can display data.</p>"
            "<p><a href='/'>Back to ESP System</a></p></body></html>");
        return;
    }
    _server->send_P(200, "text/html; charset=utf-8", kTelemetryPage);
}

void SystemWeb::handleTelemetrySeries()
{
    if (!authenticateTelemetry()) return;
    if (!_telemetryStore) {
        _server->send(503, "application/json", "{\"ok\":false,\"message\":\"No telemetry store registered\"}");
        return;
    }

    String body;
    body.reserve(2048);
    body = "{\"ok\":true,\"series\":[";
    SeriesJsonContext context{body};
    const Telemetry::StoreResult result =
        _telemetryStore->visitSeries(appendSeriesJson, &context);
    if (result != Telemetry::StoreResult::Ok) {
        body = "{\"ok\":false,\"message\":";
        const char* message = storeResultName(result);
#ifdef ESP_SYSTEM_SQLITE
        if (_sqlite && _telemetryStore == _sqlite && *_sqlite->lastError())
            message = _sqlite->lastError();
#endif
        appendJsonString(body, message);
        body += '}';
        _server->send(503, "application/json", body);
        return;
    }

    const bool lightweight = _server->arg("stats") == "0";
#ifdef ESP_SYSTEM_SQLITE
    if (_sqlite && _telemetryStore == _sqlite) {
        body += "],\"range_report\":";
        appendJsonString(body, Telemetry::SqliteStore::reports[3]);
        body += ",\"sql_reports\":[";
        for (size_t i = 0; i < sizeof(Telemetry::SqliteStore::reports)/sizeof(Telemetry::SqliteStore::reports[0]); ++i) {
            if (i) body += ',';
            appendJsonString(body, Telemetry::SqliteStore::reports[i]);
        }
    }
#endif
    body += "],\"backend\":";
    appendJsonString(body, _telemetryStore->backendName());
    if (lightweight) {
        body += '}';
        _server->send(200, "application/json", body);
        return;
    }
    const Telemetry::StorageStats stats = _telemetryStore->stats();
    body += ",\"storage\":{";
    body += "\"ready\":";
    body += stats.ready ? "true" : "false";
    body += ",\"series_count\":";
    appendUnsigned(body, stats.seriesCount);
    body += ",\"observation_count\":";
    appendUnsigned(body, stats.observationCount);
    body += ",\"event_count\":";
    appendUnsigned(body, stats.eventCount);
    body += ",\"data_bytes\":";
    appendUnsigned(body, stats.dataBytes);
    body += ",\"filesystem_total_bytes\":";
    appendUnsigned(body, stats.filesystemTotalBytes);
    body += ",\"filesystem_used_bytes\":";
    appendUnsigned(body, stats.filesystemUsedBytes);
    body += "}}";
    _server->send(200, "application/json", body);
}

void SystemWeb::handleTelemetrySamples()
{
    if (!authenticateTelemetry()) return;
    if (!_telemetryStore) {
        _server->send(503, "application/json", "{\"ok\":false,\"message\":\"No telemetry store registered\"}");
        return;
    }

    Telemetry::SampleQuery query;
    String error;
    if (!parseSampleQuery(*_server, query, false, error)) {
        String body = "{\"ok\":false,\"message\":";
        appendJsonString(body, error.c_str());
        body += '}';
        _server->send(400, "application/json", body);
        return;
    }

    _server->setContentLength(CONTENT_LENGTH_UNKNOWN);
    _server->sendHeader("Cache-Control", "no-store");
    _server->send(200, "application/json", "");
    _server->sendContent("{\"samples\":[");
    SampleJsonContext context(*_server);
    const Telemetry::StoreResult result =
        _telemetryStore->visitSamples(query, appendSampleJson, &context);
    if (context.buffer.length()) _server->sendContent(context.buffer);

    String ending = "],\"count\":";
    ending += String(context.count);
    ending += ",\"oldest_id\":";
    if (context.oldestId) appendUnsigned(ending, context.oldestId);
    else ending += "null";
    ending += ",\"store_result\":";
    appendJsonString(ending, storeResultName(result));
    if (_server->arg("stats") != "0") {
        ending += ",\"storage\":{";
        const Telemetry::StorageStats stats = _telemetryStore->stats();
        ending += "\"observation_count\":";
        appendUnsigned(ending, stats.observationCount);
        ending += ",\"data_bytes\":";
        appendUnsigned(ending, stats.dataBytes);
        ending += ",\"filesystem_total_bytes\":";
        appendUnsigned(ending, stats.filesystemTotalBytes);
        ending += ",\"filesystem_used_bytes\":";
        appendUnsigned(ending, stats.filesystemUsedBytes);
        ending += '}';
    }
    ending += ",\"diagnostics\":{";
    const Telemetry::StoreDiagnostics diagnostics = _telemetryStore->diagnostics();
    ending += "\"read_operations\":";
    appendUnsigned(ending, diagnostics.readOperations);
    ending += ",\"source_units_found\":";
    appendUnsigned(ending, diagnostics.sourceUnitsFound);
    ending += ",\"source_units_read\":";
    appendUnsigned(ending, diagnostics.sourceUnitsRead);
    ending += ",\"records_examined\":";
    appendUnsigned(ending, diagnostics.recordsExamined);
    ending += ",\"records_rejected\":";
    appendUnsigned(ending, diagnostics.recordsRejected);
    ending += ",\"records_returned\":";
    appendUnsigned(ending, diagnostics.recordsReturned);
    ending += ",\"invalid_values\":";
    appendUnsigned(ending, diagnostics.invalidValues);
    ending += ",\"last_series_id\":";
    appendUnsigned(ending, diagnostics.lastSeriesId);
    ending += ",\"last_result\":";
    appendJsonString(ending, storeResultName(diagnostics.lastResult));
    ending += ",\"last_message\":";
    appendJsonString(ending, diagnostics.lastMessage);
    ending += "}}";
    _server->sendContent(ending);
    _server->sendContent("");
}

void SystemWeb::logEvent(const char* source, const char* message) {
#ifdef ESP_SYSTEM_SQLITE
    if (_sqlite) _sqlite->logEvent(source, message);
#else
    _ramEvents.logEvent(source, message);
#endif
}

void SystemWeb::handleEvents() {
    if (!authenticateUpdate()) return;
#ifdef ESP_SYSTEM_SQLITE
    if (!_sqlite) { _server->send(503,"application/json","{}"); return; }
    const Telemetry::EventQueue& queue = *_sqlite;
#else
    const auto& queue = _ramEvents;
#endif
    const bool preview = _server->arg("recent") == "1";
    _server->setContentLength(CONTENT_LENGTH_UNKNOWN);
    _server->sendHeader("Cache-Control","no-store");
    _server->send(200,"application/json","");
    _server->sendContent("{\"events\":[");
    struct Stream { WebServer* server; bool first; unsigned remaining; } stream{_server.get(),true,preview ? 5u : 40u};
    auto emit = [](void* ctx,int n,const char* const* names,const char* const* values) {
        auto& out=*static_cast<Stream*>(ctx);
        if (!out.remaining) return false;
        String row=out.first?"{":",{";
        out.first=false;
        for (int i=0;i<n;++i) {
            if(i) row+=',';
            appendJsonString(row,names[i]);row+=':';
            appendJsonString(row,values[i] ? values[i] : "");
        }
        row+='}';out.server->sendContent(row);return --out.remaining != 0;
    };
    for (unsigned i=queue.pendingCount();i && stream.remaining;--i) {
        const auto& event=queue.pendingEvent(i-1);
        String stamp=String(static_cast<long long>(event.epoch));
        const char* keys[]={"epoch","source","message","storage"};
        const char* values[]={stamp.c_str(),event.source,event.message,"RAM"};
        emit(&stream,4,keys,values);
    }
#ifdef ESP_SYSTEM_SQLITE
    auto result=stream.remaining ? _sqlite->report(Telemetry::SqliteStore::reports[4],emit,&stream)
                                 : _sqlite->diagnostics().lastResult;
    const char* diagnostic = _sqlite->lastError();
#else
    const auto result = Telemetry::StoreResult::Ok;
    const char* diagnostic = "";
#endif
    String end="],\"store_result\":";
    appendJsonString(end,storeResultName(result));end+=",\"last_diagnostic\":";
    appendJsonString(end,diagnostic);end+='}';
    _server->sendContent(end);_server->sendContent("");
}

#ifdef ESP_SYSTEM_SQLITE
void SystemWeb::handleTelemetrySql() {
    if (!originAllowed() || !authenticateUpdate()) return;
    if (!_sqlite || _sqlite != _telemetryStore || !_sqlite->ready()) {
        _server->send(503, "application/json", "{\"message\":\"SQLite unavailable\"}");
        return;
    }
    JsonDocument doc;
    JsonArray rows = doc["rows"].to<JsonArray>();
    auto append = [](void* ctx, int n, const char* const* names, const char* const* values) {
        JsonObject row = static_cast<JsonArray*>(ctx)->add<JsonObject>();
        for (int i = 0; i < n; ++i) {
            // SQLite owns its column buffers only until the next step.
            if (values[i]) row[String(names[i])] = String(values[i]);
            else row[String(names[i])] = nullptr;
        }
        return true;
    };
    const auto result = _sqlite->report(_server->arg("sql").c_str(), append, &rows);
    if (result != Telemetry::StoreResult::Ok || doc.overflowed()) {
        _server->send(result == Telemetry::StoreResult::InvalidQuery ? 400 : 503,
                      "application/json", "{\"message\":\"SQL report unavailable or unsupported\"}");
        return;
    }
    String body;
    serializeJson(doc, body);
    _server->send(200, "application/json", body);
}
#endif

void SystemWeb::handleTelemetryCsv()
{
    if (!authenticateTelemetry()) return;
    if (!_telemetryStore) {
        _server->send(503, "text/plain; charset=utf-8", "No telemetry store registered.");
        return;
    }

    Telemetry::SampleQuery query;
    String error;
    if (!parseSampleQuery(*_server, query, true, error)) {
        _server->send(400, "text/plain; charset=utf-8", error);
        return;
    }

    _server->sendHeader("Content-Disposition",
                        String("attachment; filename=telemetry-series-") +
                        String(query.seriesId) + ".csv");
    _server->sendHeader("Cache-Control", "no-store");
    _server->setContentLength(CONTENT_LENGTH_UNKNOWN);
    _server->send(200, "text/csv; charset=utf-8", "");
    _server->sendContent(
        "record_id,series_id,value_type,utc_ms,monotonic_ms,boot_id,value,quality_flags,sequence,count,end_utc_ms,minimum,maximum\n");

    SampleCsvContext context(*_server);
    const Telemetry::StoreResult result =
        _telemetryStore->visitSamples(query, appendSampleCsv, &context);
    if (context.buffer.length()) _server->sendContent(context.buffer);
    if (result != Telemetry::StoreResult::Ok) {
        String comment = "# export ended with store_result=";
        comment += storeResultName(result);
        comment += static_cast<char>(10);
        _server->sendContent(comment);
    }
    _server->sendContent("");
}

void SystemWeb::handleUpdatePage()
{
    if (!authenticateUpdate()) return;

    const OtaStatus& st = _ota.status();
    String body;
    body.reserve(5000);
    body += "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'><title>ESP System Update</title>";
    body += "<style>body{font-family:system-ui;max-width:720px;margin:40px auto;padding:0 18px}pre{background:#f4f4f4;padding:12px;overflow:auto}button{padding:8px 14px;margin:4px 0}input{margin:6px 0}code{font-family:ui-monospace}</style></head><body>";
    body += "<h1>ESP System</h1><p><b>" + htmlEscape(_firmware.product) + "</b> &mdash; " + htmlEscape(_firmware.version) + "</p>";
    body += "<p>Management interface on port <code>" + String(_port) + "</code>.</p>";
    body += "<p>Hardware: <code>" + htmlEscape(_firmware.hardware) + "</code><br>Build: <code>" + htmlEscape(_firmware.build) + "</code><br>Git: <code>" + htmlEscape(_firmware.git) + "</code></p>";
    body += "<h2>Firmware update</h2>";
    body += "<form method='POST' action='/api/update/check'><button>Check for remote update</button></form>";
    if (st.state == OtaState::UpdateAvailable) {
        body += "<p>Update available: <b>" + htmlEscape(st.candidateVersion) + "</b></p>";
        if (!st.candidateNotes.isEmpty()) body += "<p>" + htmlEscape(st.candidateNotes) + "</p>";
        body += "<form method='POST' action='/api/update/install'><button>Install remote update</button></form>";
    }
    body += "<h3>Local firmware upload</h3>";
    _server->setContentLength(CONTENT_LENGTH_UNKNOWN);
    _server->send(200, "text/html; charset=utf-8", "");
    _server->sendContent(body);
    _server->sendContent_P(R"HTML(
<form id="uploadForm">
  <div id="dropZone" style="padding:1em;border:2px dashed #888;border-radius:6px">
    <label for="firmware">Choose or drop an application .bin file</label><br>
    <input id="firmware" type="file" accept=".bin,application/octet-stream">
  </div>
  <p id="selection"></p><button id="uploadButton" type="submit" disabled>Upload firmware</button>
</form>
<h3>Status</h3><pre id="uploadStatus" role="status">)HTML");
    _server->sendContent(htmlEscape(st.message));
    _server->sendContent_P(R"HTML(</pre><a href="/">System page</a>
<script>
const form=document.getElementById('uploadForm'), input=document.getElementById('firmware');
const zone=document.getElementById('dropZone'), button=document.getElementById('uploadButton');
const selection=document.getElementById('selection'), statusBox=document.getElementById('uploadStatus');
let file=null, busy=false;
function selectFile(files) {
    file=files.length===1 && files[0].name.endsWith('.bin') && files[0].size>0 ? files[0] : null;
    selection.textContent=file ? file.name+' ('+file.size+' bytes)' : 'Choose one non-empty .bin file.';
    button.disabled=!file;
}
input.addEventListener('change',()=>selectFile(input.files));
window.addEventListener('dragover',e=>e.preventDefault());
window.addEventListener('drop',e=>e.preventDefault());
zone.addEventListener('dragover',e=>{e.preventDefault();zone.style.borderColor='#1876aa';});
zone.addEventListener('dragleave',()=>zone.style.borderColor='');
zone.addEventListener('drop',e=>{
    e.preventDefault();
    zone.style.borderColor='';
    if (busy) return;
    input.value='';
    selectFile(e.dataTransfer.files);
});
form.addEventListener('submit',e=>{
    e.preventDefault();
    if (busy || !file) return;
    busy=true;
    button.disabled=input.disabled=true;
    const data=new FormData();
    data.append('firmware',file,file.name);
    const xhr=new XMLHttpRequest();
    xhr.open('POST','/api/update/upload');
    statusBox.textContent='Uploading '+file.name+'…';
    xhr.upload.onprogress=e=>{
        if (e.lengthComputable) statusBox.textContent=e.loaded===e.total
            ? 'Transfer complete. Waiting for device confirmation…'
            : 'Uploading '+Math.floor(100*e.loaded/e.total)+'%';
    };
    xhr.onload=()=>{
        const ok=xhr.status>=200 && xhr.status<300;
        statusBox.textContent=(ok?'':'HTTP '+xhr.status+' — ')+(xhr.responseText || xhr.statusText);
        if (ok) { file=null;input.value='';selection.textContent=''; }
    };
    xhr.onerror=()=>{statusBox.textContent='Connection lost before confirmation. Check the firmware version on the system page.';};
    xhr.onloadend=()=>{busy=false;input.disabled=false;button.disabled=!file;};
    xhr.send(data);
});
</script></body></html>)HTML");
    _server->sendContent("");
}

void SystemWeb::handleUpdateRequest()
{
    // The multipart callback records the result. Do not infer success from the
    // OTA manager's previous state: that state may reflect an earlier update.
    if (!_uploadAuthorized) return;
    logEvent("ota.upload", _uploadMessage.c_str());
    _server->send(_uploadSucceeded ? 200 : _uploadHttpStatus,
                  "text/plain; charset=utf-8", _uploadMessage);
    _uploadAuthorized = false;
}

void SystemWeb::handleUpload()
{
    HTTPUpload& upload = _server->upload();
    if (upload.status == UPLOAD_FILE_START) {
        _uploadStarted = false;
        _uploadSucceeded = false;
        _uploadHttpStatus = 400;
        _uploadMessage = "Firmware upload did not complete.";
        _uploadAuthorized = originAllowed() && authenticateUpdate();
        if (!_uploadAuthorized) return;
        if (!upload.filename.endsWith(".bin")) {
            _uploadMessage = "Choose an application .bin file.";
            return;
        }
        _uploadStarted = _ota.beginUpload();
        if (!_uploadStarted) {
            _uploadHttpStatus = 409;
            _uploadMessage = _ota.status().message;
        } else {
            _uploadMessage = "Receiving firmware image.";
        }
    } else if (upload.status == UPLOAD_FILE_WRITE) {
        if (!_uploadStarted || !_uploadAuthorized) return;
        const size_t written = _ota.writeUpload(upload.buf, upload.currentSize);
        if (written != upload.currentSize) {
            _ota.abortUpload();
            _uploadStarted = false;
            _uploadHttpStatus = 500;
            _uploadMessage = _ota.status().message;
        }
    } else if (upload.status == UPLOAD_FILE_END) {
        if (!_uploadStarted || !_uploadAuthorized) return;
        _uploadSucceeded = _ota.endUpload(true);
        _uploadStarted = false;
        _uploadHttpStatus = _uploadSucceeded ? 200 : 500;
        _uploadMessage = _ota.status().message;
    } else if (upload.status == UPLOAD_FILE_ABORTED) {
        if (_uploadStarted) _ota.abortUpload();
        _uploadStarted = false;
        _uploadSucceeded = false;
        _uploadHttpStatus = 400;
        _uploadMessage = _ota.status().message.isEmpty()
                           ? String("Firmware upload was aborted.") : _ota.status().message;
    }
}

void SystemWeb::handleNotFound()
{
    _server->send(404, "text/plain", "Not found");
}

String SystemWeb::htmlPage() const
{
    String html;
    html.reserve(6200);
    html += "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'><title>";
    html += htmlEscape(_firmware.product);
    html += "</title><style>body{font-family:system-ui;max-width:720px;margin:40px auto;padding:0 18px}a{display:inline-block;margin:8px 0}pre{background:#f4f4f4;padding:12px}</style></head><body>";
    html += "<h1>" + htmlEscape(_firmware.product) + "</h1>";
    html += "<p>Firmware <b>" + htmlEscape(_firmware.version) + "</b><br>Hardware <code>" + htmlEscape(_firmware.hardware) + "</code><br>IP <code>" + htmlEscape(_wifi.address().toString()) + "</code></p>";
    html += "<p><a href='/api/system'>System JSON</a></p>";
    if (_readConfig && _writeConfig) html += "<p><a href='/configuration'>Edit device configuration JSON</a></p>";
    html += R"HTML(<section id="resources"><strong>Resources</strong><div></div></section>
<script>
async function resources(){
    const panel=document.querySelector('#resources div');
    try {
        const response=await fetch('/api/system',{cache:'no-store'});
        const s=await response.json();
        panel.replaceChildren();
        function bar(label,used,total){
            if(!total || !Number.isFinite(used))return;
            const meter=document.createElement('progress');
            meter.max=total;meter.value=used;meter.style.cssText='display:block;width:100%';
            const text=label+' · '+Math.round(100*used/total)+'% used · '+((total-used)/1024).toFixed(1)+' of '+(total/1024).toFixed(1)+' KiB free';
            meter.setAttribute('aria-label',text);
            panel.append(text,meter);
        }
        bar('Heap',s.heap_total-s.heap_free,s.heap_total);
        bar('Running app slot',s.app_bytes,s.app_capacity);
        bar('LittleFS',s.filesystem_used,s.filesystem_total);
        if(s.filesystem_total===0)panel.append('LittleFS unavailable');
        if(s.heap_total)panel.append('Minimum free heap '+(s.heap_min_free/1024).toFixed(1)+' KiB · largest allocation '+(s.heap_largest_block/1024).toFixed(1)+' KiB');
    }catch{panel.textContent='Resource data unavailable.';}
}
resources();
</script><details id="settings"><summary>Telemetry settings JSON</summary>
<p>Active series metadata. Choose personal traces in <a href="/telemetry">Telemetry</a> and save your defaults in this browser.</p>
<pre style="overflow:auto"></pre></details>
<details id="recentEvents"><summary>System event log</summary>
<ol></ol><a href="/api/system/events">Full event report</a></details>
<script>
document.getElementById('settings').addEventListener('toggle',async function(){
    if (!this.open) return;
    const output=this.querySelector('pre');
    try {
        const response=await fetch('/api/telemetry/series?stats=0',{cache:'no-store'});
        const data=await response.json();
        if(!response.ok) throw Error(data.message || response.status);
        let saved=null;
        try{saved=JSON.parse(localStorage.getItem('esp.telemetry.defaults'));}catch{}
        output.textContent=JSON.stringify({backend:data.backend,browser_defaults:saved,series:data.series},null,2);
    } catch(error) { output.textContent=error.message; }
});
document.getElementById('recentEvents').addEventListener('toggle',async function(){
    if (!this.open) return;
    const list=this.querySelector('ol');
    try {
        const response=await fetch('/api/system/events?recent=1',{cache:'no-store'});
        if (!response.ok) throw new Error('Event request failed (HTTP '+response.status+')');
        const data=await response.json();
        list.replaceChildren();
        for (const event of data.events) {
            const item=document.createElement('li');
            const seconds=Number(event.epoch);
            const stamp=seconds>1700000000 ? new Date(seconds*1000).toLocaleString() : 'Boot +'+seconds+' s (clock unsynced)';
            item.textContent=stamp+' · '+event.source+' — '+event.message+(event.storage==='RAM'?' (RAM)':'');
            list.appendChild(item);
        }
        if (!data.events.length) list.textContent=data.last_diagnostic || 'No events recorded.';
    } catch (error) { list.textContent=error.message; }
});
if (location.hash==='#recentEvents') document.getElementById('recentEvents').open=true;
</script>)HTML";
#ifndef ESP_SYSTEM_SQLITE
    if (_filesystemChanged)
#endif
        html += "<p><a href='/filesystem'>Filesystem and reset</a></p>";
    html += "<p><a href='/telemetry'>Telemetry and data</a></p>";
    if (!_otaUsername.isEmpty() && !_otaPassword.isEmpty()) html += "<p><a href='/update'>Firmware update</a></p>";
    html += "</body></html>";
    return html;
}

} // namespace EspSystem
