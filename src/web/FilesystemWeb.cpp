#include "SystemWeb.h"
#ifdef ESP_SYSTEM_SQLITE
#include "../telemetry/SqliteStore.h"
#endif
#include "FilesystemPage.h"
#include <LittleFS.h>

namespace EspSystem {
namespace {
    String jsonString(const String& value) {
        String out;
        out.reserve(value.length() + 8);
        out += '"';
        for (size_t i = 0; i < value.length(); ++i) {
            const char c = value[i];
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (static_cast<uint8_t>(c) >= 0x20) out += c;
                    break;
            }
        }
        out += '"';
        return out;
    }

    // Restrict browser-supplied paths to normalized paths inside LittleFS.
    // Reject traversal segments, backslashes and control characters.
    String normalizeLittleFsPath(String path) {
        path.trim();
        if (path.isEmpty()) return "/";
        if (path.indexOf('\\') >= 0) return "";
        if (!path.startsWith("/")) path = "/" + path;
        while (path.indexOf("//") >= 0) path.replace("//", "/");
        if (path.length() > 1 && path.endsWith("/")) path.remove(path.length() - 1);

        int segmentStart = 1;
        while (segmentStart <= static_cast<int>(path.length())) {
            int segmentEnd = path.indexOf('/', segmentStart);
            if (segmentEnd < 0) segmentEnd = path.length();
            const String segment = path.substring(segmentStart, segmentEnd);
            if (segment == "." || segment == "..") return "";
            for (size_t i = 0; i < segment.length(); ++i) {
                if (static_cast<uint8_t>(segment[i]) < 0x20) return "";
            }
            segmentStart = segmentEnd + 1;
        }
        return path;
    }

    String littleFsLeafName(const String& path) {
        const int slash = path.lastIndexOf('/');
        return slash >= 0 ? path.substring(slash + 1) : path;
    }

}

void SystemWeb::setupFilesystemRoutes() {
    auto sendJson = [this](const String& body, int code = 200) {
        _server->send(code, "application/json", body);
    };
    _server->on("/filesystem", HTTP_GET, [this]() {
        if (authenticateUpdate()) _server->send_P(200, "text/html; charset=utf-8", kFilesystemPage);
    });
    _server->on("/api/filesystem/list", HTTP_GET, [this, sendJson]() {
        if (!authenticateUpdate()) return;
        if (!LittleFS.totalBytes()) {
            sendJson("{\"error\":\"filesystem is not mounted\"}", 503);
            return;
        }

        const String path = normalizeLittleFsPath(_server->arg("path"));
        if (path.isEmpty()) {
            sendJson("{\"error\":\"invalid filesystem path\"}", 400);
            return;
        }

        File directory = LittleFS.open(path, FILE_READ);
        if (!directory || !directory.isDirectory()) {
            if (directory) directory.close();
            sendJson("{\"error\":\"directory not found\"}", 404);
            return;
        }

        String json = "{\"path\":" + jsonString(path) + ",\"entries\":[";
        bool first = true;
        bool truncated = false;
        unsigned int count = 0;
        File entry = directory.openNextFile();
        while (entry) {
            if (count >= 64) {
                truncated = true;
                entry.close();
                break;
            }

            String entryPath = String(entry.name());
            if (!entryPath.startsWith("/")) {
                entryPath = (path == "/") ? "/" + entryPath : path + "/" + entryPath;
            }
            const String name = littleFsLeafName(entryPath);
            const bool isDirectory = entry.isDirectory();
            const size_t size = entry.size();
            entry.close();

            if (!first) json += ",";
            first = false;
            json += "{\"name\":" + jsonString(name);
            json += ",\"path\":" + jsonString(entryPath);
            json += ",\"directory\":" + String(isDirectory ? "true" : "false");
            json += ",\"size\":" + String(static_cast<unsigned long>(size)) + "}";
            ++count;
            entry = directory.openNextFile();
        }
        directory.close();
        json += "],\"total_bytes\":" + String(LittleFS.totalBytes());
        json += ",\"used_bytes\":" + String(LittleFS.usedBytes());
        json += ",\"truncated\":" + String(truncated ? "true" : "false") + "}";
        sendJson(json);
    });

    _server->on("/api/filesystem/view", HTTP_GET, [this, sendJson]() {
        if (!authenticateUpdate()) return;
        if (!LittleFS.totalBytes()) {
            sendJson("{\"error\":\"filesystem is not mounted\"}", 503);
            return;
        }

        const String path = normalizeLittleFsPath(_server->arg("path"));
        if (path.isEmpty() || path == "/") {
            sendJson("{\"error\":\"invalid file path\"}", 400);
            return;
        }

        File file = LittleFS.open(path, FILE_READ);
        if (!file || file.isDirectory()) {
            if (file) file.close();
            sendJson("{\"error\":\"file not found\"}", 404);
            return;
        }

        constexpr size_t MAX_PREVIEW_BYTES = 16 * 1024;
        const size_t fileSize = file.size();
        String preview;
        preview.reserve(fileSize < MAX_PREVIEW_BYTES ? fileSize : MAX_PREVIEW_BYTES);
        bool binary = false;
        while (file.available() && preview.length() < MAX_PREVIEW_BYTES) {
            const int value = file.read();
            if (value < 0) break;
            if (value == 0) {
                binary = true;
                break;
            }
            preview += static_cast<char>(value);
        }
        file.close();

        if (binary) {
            sendJson("{\"error\":\"binary file; use the download action\"}", 415);
            return;
        }
        _server->sendHeader("Cache-Control", "no-store");
        _server->sendHeader("X-Preview-Truncated", fileSize > MAX_PREVIEW_BYTES ? "1" : "0");
        _server->send(200, "text/plain; charset=utf-8", preview);
    });

    _server->on("/api/filesystem/download", HTTP_GET, [this, sendJson]() {
        if (!authenticateUpdate()) return;
        if (!LittleFS.totalBytes()) {
            sendJson("{\"error\":\"filesystem is not mounted\"}", 503);
            return;
        }

        const String path = normalizeLittleFsPath(_server->arg("path"));
        if (path.isEmpty() || path == "/") {
            sendJson("{\"error\":\"invalid file path\"}", 400);
            return;
        }

        File file = LittleFS.open(path, FILE_READ);
        if (!file || file.isDirectory()) {
            if (file) file.close();
            sendJson("{\"error\":\"file not found\"}", 404);
            return;
        }

        String filename = littleFsLeafName(path);
        filename.replace("\"", "_");
        filename.replace("\r", "_");
        filename.replace("\n", "_");
        _server->sendHeader("Content-Disposition", "attachment; filename=\"" + filename + "\"");
        _server->sendHeader("Cache-Control", "no-store");
        _server->streamFile(file, "application/octet-stream");
        file.close();
    });

    _server->on("/api/filesystem/format", HTTP_POST, [this, sendJson]() {
        if (!authenticateUpdate()) return;
        if (_server->arg("confirm") != "ERASE") {
            sendJson("{\"error\":\"explicit confirmation required\"}", 400);
            return;
        }
        if (!originAllowed()) return;
#ifdef ESP_SYSTEM_SQLITE
        if (_sqlite) _sqlite->close();
#endif
        LittleFS.end();
        const bool ok = LittleFS.format() && LittleFS.begin(false, "/littlefs", 10, "filesystem");
        logEvent("filesystem.format", ok ? "LittleFS formatted and remounted" : "LittleFS format or remount failed");
        if (_filesystemChanged) _filesystemChanged(ok);
        if (ok) Serial.println("[Filesystem] LittleFS was formatted and remounted; previous contents were erased.");
        sendJson(String("{\"ok\":") + (ok ? "true" : "false") +
                 ",\"mounted\":" + (ok ? "true" : "false") +
                 ",\"error\":" + jsonString(ok ? "" : "format or remount failed") + "}");
    });

}
}
