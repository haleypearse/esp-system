#pragma once

#include <Arduino.h>
#include <WebServer.h>
#include <memory>
#include "../telemetry/EventQueue.h"
#include "../core/FirmwareInfo.h"

namespace EspSystem {

class OtaManager;
class WifiService;
namespace Telemetry { class Store; class SqliteStore; }

class SystemWeb {
public:
    SystemWeb(OtaManager& ota, WifiService& wifi);

    void begin(const FirmwareInfo& firmware,
               const char* hostname,
               const char* otaUsername,
               const char* otaPassword,
               uint16_t managementPort = 8080);
    void loop();

    // The store is owned by the application and must outlive SystemWeb.
    // Authentication is enabled by default and reuses the management
    // username/password configured for ESP System.
    void setTelemetryStore(Telemetry::Store* store,
                           bool requireAuthentication = true);

    void setFilesystemChanged(void (*fn)(bool)) { _filesystemChanged = fn; }
#ifdef ESP_SYSTEM_SQLITE
    void setSqliteStore(Telemetry::SqliteStore* store) { _sqlite = store; }
#endif
    // Only opt in for a trusted station subnet. Administrative routes use OTA auth.
    void allowLanTelemetry(bool enabled) { _lanTelemetry = enabled; }
    static bool onStationSubnet(const IPAddress& peer);
    using ReadConfig = String (*)();
    using WriteConfig = int (*)(const String&, String&);
    void setConfiguration(ReadConfig read, WriteConfig write) {
        _readConfig = read;
        _writeConfig = write;
    }
    bool enabled() const { return _enabled; }
    uint16_t port() const { return _port; }

private:
    void setupRoutes();
    bool authenticateUpdate();
    bool authenticateTelemetry();
    bool originAllowed();
    void handleRoot();
    void handleStatus();
    void handleTelemetryPage();
    void handleTelemetrySeries();
    void handleTelemetrySamples();
    void handleTelemetryCsv();
    void handleUpdatePage();
    void handleUpdateRequest();
    void handleUpload();
    void handleNotFound();
    String htmlPage() const;

    std::unique_ptr<WebServer> _server;
    uint16_t _port = 8080;
    OtaManager& _ota;
    WifiService& _wifi;
    Telemetry::Store* _telemetryStore = nullptr;
#ifdef ESP_SYSTEM_SQLITE
    Telemetry::SqliteStore* _sqlite = nullptr;
    void handleTelemetrySql();
#else
    Telemetry::EventQueue _ramEvents;
    bool _bootRecorded = false;
#endif
    void logEvent(const char* source, const char* message);
    void handleEvents();
    void setupFilesystemRoutes();
    void (*_filesystemChanged)(bool) = nullptr;
    ReadConfig _readConfig = nullptr;
    WriteConfig _writeConfig = nullptr;
    bool _lanTelemetry = false;
    bool _telemetryRequireAuthentication = true;
    FirmwareInfo _firmware;
    String _hostname;
    String _otaUsername;
    String _otaPassword;
    bool _enabled = false;
    bool _lastConnected = false;
    bool _clockReady = false;
    bool _uploadStarted = false;
    bool _uploadAuthorized = false;
    bool _uploadSucceeded = false;
    int _uploadHttpStatus = 400;
    String _uploadMessage;
};

} // namespace EspSystem
