#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <System.h>
#include <WiFi.h>
#include <esp_random.h>
#include <esp_app_desc.h>
#include "Radio.h"
#include "Capture.h"
#include "History.h"
#include "Dashboard.h"

namespace {
// Use the XIAO's physical pins also in hybrid builds with the generic IDF variant.
constexpr int BootPin = 9, LedPin = 15, RfEnablePin = 3, AntennaPin = 14;
constexpr char Namespace[] = "csi-lab";
EspSystem::System systemLayer;
WebServer http(80);
sensing::Detector detector;
sensing::Capture capture;
sensing::History history;
sensing::Result result;
String ssid, apKey, otaKey;
bool sender = false, running = false, apReady = false;
float multiplier = 1.f, packetRate = 0;
uint32_t lastEval = 0, lastRate = 0, lastCount = 0, rejected = 0;

String secret(Preferences& prefs, const char* key) {
    String value = prefs.getString(key, "");
    if (!value.length()) {
        char buf[17];
        snprintf(buf, sizeof(buf), "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
        value = buf;
        if (!prefs.putString(key, value)) Serial.println("Key is temporary, NVS write failed");
    }
    return value;
}

void identify() {
    Serial.printf("\n%s   STA %s   flash %lu bytes\n", ssid.c_str(), WiFi.macAddress().c_str(),
                  (unsigned long)ESP.getFlashChipSize());
    if (apReady) {
        Serial.printf("Wi-Fi key %s   http://%s/   system port 8080\n",
                      apKey.c_str(), WiFi.softAPIP().toString().c_str());
        if (otaKey.length()) Serial.printf("OTA admin / %s\n", otaKey.c_str());
        else Serial.println("OTA uses the existing ESP System credentials");
    } else Serial.println("AP failed to start");
    if (radio::failure) Serial.printf("%s: %s\n", radio::failure, esp_err_to_name(radio::error));
    Serial.println("Tap BOOT for this message. Hold until LED stays on and release to switch TX/RX.");
}

void controls(uint32_t now) {
    static bool connected = false, pressed = false, armed = false;
    static uint32_t down;
    const bool usb = bool(Serial);
    if (usb && !connected) identify();
    connected = usb;
    if (Serial.available() && Serial.read() == '?') identify();
    if (!digitalRead(BootPin)) {
        if (!pressed) { pressed = true; down = now; }
        if (now - down >= 2000) armed = true;
    } else if (pressed) {
        pressed = false;
        if (armed) {
            armed = false;
            Preferences prefs;
            if (prefs.begin(Namespace, false) && prefs.putBool("sender", !sender)) {
                prefs.end();
                ESP.restart(); // released first to avoid the ROM downloader
            }
            Serial.println("Role write failed");
        } else if (now - down >= 35) identify();
    }
    const auto phase = now % 1500;
    const bool on = armed || (!running ? (now % 300 < 150) :
        (phase < 80 || (sender && phase >= 190 && phase < 270)));
    digitalWrite(LedPin, on ? LOW : HIGH);
}

void live() {
    const auto s = radio::snapshot();
    JsonDocument doc;
    doc["name"] = ssid;
    doc["role"] = sender ? "tx" : "rx";
    doc["boot"] = radio::boot;
    doc["ms"] = lastEval;
    doc["channel"] = radio::Channel;
    doc["target"] = sensing::Rate;
    doc["packets"] = s.packets;
    doc["hz"] = packetRate;
    doc["errors"] = s.sendErrors;
    doc["heap"] = ESP.getFreeHeap();
    doc["mac"] = WiFi.macAddress();
    if (!running) {
        doc["error"] = String(radio::failure ? radio::failure : "AP") + " / " + esp_err_to_name(radio::error);
    }
    if (!sender) {
        if (s.paired) {
            char mac[18];
            snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                     s.peer[0],s.peer[1],s.peer[2],s.peer[3],s.peer[4],s.peer[5]);
            doc["peer"] = mac;
            doc["probeAge"] = millis() - s.lastMs;
        }
        doc["missing"] = s.missing;
        doc["txBoot"] = s.last.boot;
        doc["txSequence"] = s.last.sequence;
        doc["txUs"] = s.last.txUs;
        doc["csi"] = s.csi;
        doc["length"] = s.length;
        doc["bad"] = s.badLength + rejected;
        doc["dropped"] = s.dropped;
        doc["state"] = sensing::label(result.state);
        doc["count"] = result.count;
        doc["learn"] = detector.progress();
        doc["steps"] = sensing::LearnSteps;
        doc["multiplier"] = multiplier;
        if (result.valid) {
            doc["level"] = result.level;
            doc["rssi"] = result.rssi;
            doc["jitter"] = result.jitter;
            if (detector.ready()) doc["drift"] = result.drift;
            for (float v : detector.latest()) doc["shape"].add(v);
        }
        if (detector.ready()) {
            doc["floor"] = detector.noise();
            doc["trigger"] = detector.threshold(multiplier);
            for (float v : detector.baseline()) doc["reference"].add(v);
        }
        doc["frame"] = capture.count();
        if (capture.count()) {
            auto& f = capture.last();
            doc["age"] = millis() - f.ms;
            doc["radioUs"] = f.radioUs;
            doc["firstInvalid"] = f.invalidFirst;
            for (unsigned j = 0; j < f.length; ++j) doc["iq"].add(int(f.iq[j]));
        }
    }
    String body;
    if (doc.overflowed() || !body.reserve(measureJson(doc) + 1)) {
        http.send(503, "text/plain", "Low memory");
        return;
    }
    serializeJson(doc, body);
    http.sendHeader("Cache-Control", "no-store");
    http.send(200, "application/json", body);
}

void configureRoutes() {
    const char* headers[] = {"X-CSI-Control"};
    http.collectHeaders(headers, 1);
    http.on("/", HTTP_GET, [] { http.send_P(200, "text/html; charset=utf-8", dashboard); });
    http.on("/api/live", HTTP_GET, live);
    if (!sender) {
        http.on("/api/raw.csv", HTTP_GET, [] { capture.serve(http, radio::boot); });
        http.on("/api/control", HTTP_POST, [] {
            // A custom header forces a browser preflight across origins. No CORS grants.
            if (http.header("X-CSI-Control") != "1") { http.send(403, "text/plain", "Missing control header"); return; }
            if (http.arg("action") == "learn") {
                detector.calibrate();
                result = {};
            } else if (http.arg("action") == "threshold") {
                String arg = http.arg("value");
                char* end = nullptr;
                float value = strtof(arg.c_str(), &end);
                if (*end || !(value >= 0.25f && value <= 4.f)) {
                    http.send(400, "text/plain", "Multiplier must be 0.25 to 4");
                    return;
                }
                multiplier = value;
            } else { http.send(400, "text/plain", "Unknown control"); return; }
            http.send(200, "text/plain", "OK");
        });
    }
    http.begin();
}

void measure() {
    if (radio::queue) {
        sensing::Frame frame;
        while (xQueueReceive(radio::queue, &frame, 0) == pdTRUE) {
            capture.save(frame);
            if (!detector.push(frame)) ++rejected;
        }
    }
    const auto s = radio::snapshot();
    const uint32_t now = millis();
    if (now - lastEval < sensing::PeriodMs) return;
    lastEval = now;
    if (now - lastRate >= 1000) {
        packetRate = 1000.f * (s.packets - lastCount) / (now - lastRate);
        lastRate = now;
        lastCount = s.packets;
    }
    if (!sender) {
        result = detector.evaluate(now, s.paired && now - s.lastMs < 300, multiplier);
        history.append(esp_timer_get_time() / 1000, result);
    }
}
} // namespace

void setup() {
    Serial.begin(115200);
    pinMode(BootPin, INPUT_PULLUP);
    pinMode(LedPin, OUTPUT);
    digitalWrite(LedPin, HIGH);
    pinMode(RfEnablePin, OUTPUT);
    digitalWrite(RfEnablePin, LOW);
    pinMode(AntennaPin, OUTPUT);
    digitalWrite(AntennaPin, LOW); // onboard antenna
    WiFi.persistent(false);
    // RF entropy for per-device secrets, no network association.
    const bool staReady = WiFi.mode(WIFI_STA);
    if (!staReady) radio::check(ESP_FAIL, "station start");
    WiFi.setAutoReconnect(false);
    radio::boot = esp_random();
    Preferences prefs;
    prefs.begin(Namespace, false);
    sender = prefs.getBool("sender", false);
    apKey = secret(prefs, "ap");
    String oldUser, oldPass;
    if (!systemLayer.wifi().loadOtaCredentials(oldUser, oldPass) || oldPass.isEmpty()
        || (oldUser == "admin" && oldPass == prefs.getString("ota", ""))) {
        otaKey = secret(prefs, "ota");
    }
    prefs.end();
    String suffix = WiFi.macAddress().substring(9);
    suffix.replace(":", "");
    ssid = String(sender ? "CSI-TX-" : "CSI-RX-") + suffix;
    apReady = staReady && WiFi.softAP(ssid.c_str(), apKey.c_str(), radio::Channel, 0, 3);
    running = apReady && radio::start(sender);

    EspSystem::SystemConfig cfg;
    cfg.manageWifi = false;
    cfg.manageMdns = false;
    cfg.deviceName = ssid.c_str();
    cfg.firmware.product = "wifi-sensing";
    cfg.firmware.hardware = "seeed_xiao_esp32c6";
    cfg.firmware.version = esp_app_get_description()->version;
    if (otaKey.length()) {
        cfg.otaUsername = "admin";
        cfg.otaPassword = otaKey.c_str();
    }
    if (!sender) {
        history.begin(radio::boot, esp_timer_get_time()/1000);
        systemLayer.setTelemetryStore(&history, false);
    }
    systemLayer.setHealthCheck([] { return running; });
    systemLayer.begin(cfg);
    configureRoutes();
    if (apReady && MDNS.begin(ssid)) {
        MDNS.addService("http", "tcp", 80);
        MDNS.addService("esp-system", "tcp", 8080);
    }
    identify();
}

void loop() {
    controls(millis());
    measure();
    http.handleClient();
    systemLayer.loop();
    delay(1);
}
