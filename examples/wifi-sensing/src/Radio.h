#pragma once

#include "Motion.h"
#include <Arduino.h>
#include <esp_now.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/queue.h>

#if !CONFIG_IDF_TARGET_ESP32C6 || !CONFIG_ESP_WIFI_CSI_ENABLED
#error Build the XIAO C6 hybrid environment with ESP-IDF CSI enabled
#endif

namespace radio {
constexpr uint8_t Channel = 6;
constexpr uint8_t Broadcast[] = {255,255,255,255,255,255};
constexpr uint32_t Magic = 0x31495343; // "CSI1", little endian
struct Probe {
    uint32_t magic, boot, sequence, txUs;
};
static_assert(sizeof(Probe) == 16);

struct Stats {
    uint8_t peer[6]{};
    bool paired = false;
    uint32_t packets = 0, lastMs = 0, missing = 0, sendErrors = 0;
    Probe last{};
    uint32_t csi = 0, dropped = 0, badLength = 0;
    uint16_t length = 0;
};

// Both driver callbacks run in the Wi-Fi task. Never format, allocate,
// perform floating-point work or wait for queue space there.
inline portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
inline Stats stats;
inline QueueHandle_t queue;
inline uint32_t boot;
inline const char* failure = nullptr;
inline esp_err_t error = ESP_OK;

inline Stats snapshot() {
    portENTER_CRITICAL(&mux);
    const Stats copy = stats;
    portEXIT_CRITICAL(&mux);
    return copy;
}

inline void received(const esp_now_recv_info_t* info, const uint8_t* data, int size) {
    if (!info || !info->src_addr || !info->des_addr || !data || size != sizeof(Probe)
        || memcmp(info->des_addr, Broadcast, 6)) return;
    Probe p;
    memcpy(&p, data, sizeof(p));
    if (p.magic != Magic) return;
    const uint32_t now = millis();
    portENTER_CRITICAL(&mux);
    if (!stats.paired) {
        memcpy(stats.peer, info->src_addr, 6);
        stats.paired = true; // one link until receiver reset
    }
    if (!memcmp(stats.peer, info->src_addr, 6)) {
        const uint32_t step = p.sequence - stats.last.sequence;
        const bool restart = !stats.packets || p.boot != stats.last.boot;
        if (restart || (step && step < 0x80000000u)) {
            if (!restart) stats.missing += step - 1;
            stats.last = p;
            stats.lastMs = now;
            ++stats.packets;
        }
    }
    portEXIT_CRITICAL(&mux);
}

inline void csiReceived(void*, wifi_csi_info_t* info) {
    if (!info || !info->buf || info->rx_ctrl.channel != Channel) return;
    // Only the remote station sends probes. The two management APs and
    // dashboard clients have different MAC addresses.
    if (!stats.paired || memcmp(info->mac, stats.peer, 6)) return;
    const bool supported = info->len == 128 || info->len == 256;
    portENTER_CRITICAL(&mux);
    ++stats.csi;
    stats.length = info->len;
    if (!supported) ++stats.badLength;
    portEXIT_CRITICAL(&mux);
    if (!supported) return;
    sensing::Frame frame{};
    frame.ms = millis();
    frame.radioUs = info->rx_ctrl.timestamp;
    frame.rxSequence = info->rx_seq;
    // Like Espressif's csi_recv example, the first vendor IE body starts
    // 15 bytes into the action payload. Some drivers omit payload data.
    // Never guess sequence numbers from relative callback arrival times.
    constexpr size_t body = 15;
    if (info->payload && info->payload_len >= body + sizeof(Probe)) {
        Probe p;
        memcpy(&p, info->payload + body, sizeof(p));
        if (p.magic == Magic) {
            frame.hasProbe = true;
            frame.txBoot = p.boot;
            frame.txSequence = p.sequence;
            frame.txUs = p.txUs;
        }
    }
    frame.length = info->len;
    frame.rssi = info->rx_ctrl.rssi;
    frame.invalidFirst = info->first_word_invalid;
    memcpy(frame.iq, info->buf, frame.length);
    if (xQueueSend(queue, &frame, 0) != pdTRUE) {
        portENTER_CRITICAL(&mux);
        ++stats.dropped;
        portEXIT_CRITICAL(&mux);
    }
}

inline void transmit(void*) {
    static uint32_t seq = 0;
    const Probe p{Magic, boot, ++seq, uint32_t(esp_timer_get_time())};
    const esp_err_t status = esp_now_send(Broadcast, reinterpret_cast<const uint8_t*>(&p), sizeof(p));
    portENTER_CRITICAL(&mux);
    if (status != ESP_OK) ++stats.sendErrors;
    else ++stats.packets;
    stats.last = p;
    portEXIT_CRITICAL(&mux);
}

inline bool check(esp_err_t status, const char* stage) {
    if (status == ESP_OK) return true;
    failure = stage;
    error = status;
    Serial.printf("Radio: %s failed (%s)\n", stage, esp_err_to_name(status));
    return false;
}

inline bool start(bool sender) {
    constexpr uint8_t protocol = WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N;
    if (!check(esp_wifi_set_ps(WIFI_PS_NONE), "power save")
        || !check(esp_wifi_set_protocol(WIFI_IF_STA, protocol), "station mode")
        || !check(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW20), "HT20")
        || !check(esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW20), "AP bandwidth")
        || !check(esp_wifi_set_channel(Channel, WIFI_SECOND_CHAN_NONE), "channel")
        || !check(esp_now_init(), "ESP-NOW")) return false;

    if (sender) {
        esp_now_peer_info_t peer{};
        peer.channel = Channel;
        peer.ifidx = WIFI_IF_STA;
        memcpy(peer.peer_addr, Broadcast, 6);
        esp_now_rate_config_t rate{};
        rate.phymode = WIFI_PHY_MODE_HT20;
        rate.rate = WIFI_PHY_RATE_MCS0_LGI; // default ESP-NOW 1 Mbps does not give HT CSI
        if (!check(esp_now_add_peer(&peer), "broadcast peer")
            || !check(esp_now_set_peer_rate_config(Broadcast, &rate), "probe rate")) return false;
        esp_timer_handle_t timer;
        esp_timer_create_args_t args{};
        args.callback = transmit;
        args.name = "csi-probe";
        args.skip_unhandled_events = true;
        return check(esp_timer_create(&args, &timer), "timer")
            && check(esp_timer_start_periodic(timer, 1000000 / sensing::Rate), "timer start");
    }

    queue = xQueueCreate(32, sizeof(sensing::Frame));
    if (!queue) return check(ESP_ERR_NO_MEM, "CSI queue");
    wifi_csi_config_t config{};
    config.enable = true;
    config.acquire_csi_ht20 = true;
    return check(esp_now_register_recv_cb(received), "probe receive")
        && check(esp_wifi_set_promiscuous(true), "CSI reception")
        && check(esp_wifi_set_csi_config(&config), "CSI config")
        && check(esp_wifi_set_csi_rx_cb(csiReceived, nullptr), "CSI callback")
        && check(esp_wifi_set_csi(true), "CSI start");
}
} // namespace radio
