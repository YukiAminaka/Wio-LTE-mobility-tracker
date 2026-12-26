#include "LteModule.h"
#include <cstring>
#include <STM32FreeRTOS.h>
#include "../serial_log/SerialLog.h"

namespace {

// ---- MQTT 3.1.1 (QoS 0 の publish と keep alive に必要な分だけ) ----
constexpr uint8_t MQTT_CONNECT = 0x10;
constexpr uint8_t MQTT_CONNACK = 0x20;
constexpr uint8_t MQTT_PUBLISH = 0x30;  // QoS 0, retain なし, DUP なし
constexpr uint8_t MQTT_PINGREQ = 0xC0;
constexpr uint8_t MQTT_PROTOCOL_LEVEL = 4;  // 3.1.1
constexpr uint8_t MQTT_FLAG_CLEAN_SESSION = 0x02;

// Remaining Length（可変長エンコード）を書き込み、書いたバイト数を返す。
size_t writeRemainingLength(uint8_t* out, size_t value) {
    size_t n = 0;
    do {
        uint8_t b = value % 128;
        value /= 128;
        if (value > 0) b |= 0x80;
        out[n++] = b;
    } while (value > 0);
    return n;
}

size_t writeString(uint8_t* out, const char* s, size_t len) {
    out[0] = (uint8_t)(len >> 8);
    out[1] = (uint8_t)(len & 0xFF);
    memcpy(out + 2, s, len);
    return 2 + len;
}

}  // namespace

void LteModule::init() {
    init(Config{});
}

void LteModule::init(const Config& config) {
    config_ = config;

    wio_.Init();

    // ライブラリ内部の待ちを vTaskDelay にして、待っている間は他のタスクに CPU を渡す。
    // vTaskDelay はスケジューラ開始後でないと使えないので、Wio の通信処理は
    // タスクの中（connect() 以降）でだけ行うこと。
    wio_.SetDelayFunction([](int milliseconds) {
        vTaskDelay(pdMS_TO_TICKS(milliseconds));
    });
    wio_.SetDoWorkInWaitForAvailableFunction([]() {
    });
}

bool LteModule::connect() {
    closeSocket();

    if (!bringUpModem()) return false;

    const bool opened = (config_.transport == Transport::Mqtt) ? openMqtt() : openUdp();
    if (!opened) return false;

    LOG_PRINTLN("LTE: connected");
    return true;
}

// モジュールの電源投入から PDP 接続まで。済んでいれば何もしない。
bool LteModule::bringUpModem() {
    if (modemReady_) return true;

    LOG_PRINTLN("LTE: power supply ON");
    wio_.PowerSupplyCellular(true);
    vTaskDelay(pdMS_TO_TICKS(500));

    LOG_PRINTLN("LTE: turn on or reset");
    if (!wio_.TurnOnOrReset()) {
        LOG_PRINTF("LTE: ERROR TurnOnOrReset (err=%d)\n", (int)wio_.GetLastError());
        return false;
    }

    LOG_PRINTF("LTE: activate \"%s\"\n", config_.apn);
    if (!wio_.Activate(config_.apn, config_.user, config_.password)) {
        LOG_PRINTF("LTE: ERROR Activate (err=%d)\n", (int)wio_.GetLastError());
        return false;
    }

    if (wio_.GetIMSI(imsi_, sizeof(imsi_)) < 0) {
        LOG_PRINTF("LTE: WARNING GetIMSI (err=%d)\n", (int)wio_.GetLastError());
        imsi_[0] = '\0';
    }

    modemReady_ = true;
    return true;
}

bool LteModule::openUdp() {
    LOG_PRINTF("LTE: open %s:%d (UDP)\n", config_.host, config_.port);
    connectId_ = wio_.SocketOpen(config_.host, config_.port, WIOLTE_UDP);
    if (connectId_ < 0) {
        LOG_PRINTF("LTE: ERROR SocketOpen (err=%d)\n", (int)wio_.GetLastError());
        // ソケットすら開けないなら PDP 接続から張り直す
        modemReady_ = false;
        return false;
    }
    return true;
}

bool LteModule::openMqtt() {
    const char* clientId = config_.mqttClientId ? config_.mqttClientId : imsi_;
    if (clientId[0] == '\0') {
        LOG_PRINTLN("LTE: ERROR MQTT client id is empty (no IMSI)");
        modemReady_ = false;  // IMSI の取得からやり直す
        return false;
    }

    LOG_PRINTF("LTE: open %s:%d (TCP)\n", config_.host, config_.port);
    connectId_ = wio_.SocketOpen(config_.host, config_.port, WIOLTE_TCP);
    if (connectId_ < 0) {
        LOG_PRINTF("LTE: ERROR SocketOpen (err=%d)\n", (int)wio_.GetLastError());
        modemReady_ = false;
        return false;
    }

    // ---- CONNECT ----
    const size_t idLen = strlen(clientId);
    // 可変ヘッダ 10 バイト（プロトコル名 6 + レベル 1 + フラグ 1 + keep alive 2）+ client id
    const size_t remaining = 10 + 2 + idLen;
    if (1 + 4 + remaining > MQTT_BUFFER_SIZE) {
        LOG_PRINTLN("LTE: ERROR MQTT client id too long");
        closeSocket();
        return false;
    }
    uint8_t* p = mqttBuffer_;
    *p++ = MQTT_CONNECT;
    p += writeRemainingLength(p, remaining);
    p += writeString(p, "MQTT", 4);
    *p++ = MQTT_PROTOCOL_LEVEL;
    *p++ = MQTT_FLAG_CLEAN_SESSION;
    *p++ = (uint8_t)(config_.mqttKeepAliveSec >> 8);
    *p++ = (uint8_t)(config_.mqttKeepAliveSec & 0xFF);
    p += writeString(p, clientId, idLen);

    // client id は既定で IMSI なので、そのままは出さない（make log でファイルに残るため）。
    LOG_PRINTF("LTE: MQTT CONNECT (client id: %s, %u chars)\n",
               config_.mqttClientId ? "custom" : "IMSI", (unsigned)idLen);
    if (!sendRaw(mqttBuffer_, p - mqttBuffer_)) return false;

    // ---- CONNACK: 0x20 0x02 <session present> <return code> ----
    uint8_t connack[4];
    size_t got = 0;
    const unsigned long start = millis();
    while (got < sizeof(connack)) {
        const unsigned long elapsed = millis() - start;
        if (elapsed >= config_.mqttConnackTimeoutMs) break;
        // SocketReceive は待ちの間 vTaskDelay する（init() で登録した delay 関数）
        const int n = wio_.SocketReceive(connectId_, mqttBuffer_, MQTT_BUFFER_SIZE,
                                         config_.mqttConnackTimeoutMs - elapsed);
        if (n < 0) {
            LOG_PRINTF("LTE: ERROR SocketReceive (err=%d)\n", (int)wio_.GetLastError());
            closeSocket();
            return false;
        }
        for (int i = 0; i < n && got < sizeof(connack); i++) connack[got++] = mqttBuffer_[i];
    }

    if (got < sizeof(connack)) {
        LOG_PRINTLN("LTE: ERROR MQTT CONNACK timeout");
        closeSocket();
        return false;
    }
    if (connack[0] != MQTT_CONNACK || connack[1] != 0x02 || connack[3] != 0x00) {
        LOG_PRINTF("LTE: ERROR MQTT CONNACK rejected (%02x %02x %02x %02x)\n",
                   connack[0], connack[1], connack[2], connack[3]);
        closeSocket();
        return false;
    }
    return true;
}

bool LteModule::send(const uint8_t* data, size_t len) {
    if (!isConnected()) return false;

    if (config_.transport == Transport::Udp) return sendRaw(data, len);

    // ---- PUBLISH (QoS 0) ----
    const size_t topicLen = strlen(config_.mqttTopic);
    const size_t remaining = 2 + topicLen + len;
    if (1 + 4 + remaining > MQTT_BUFFER_SIZE) {
        // 接続は生きているので閉じない。このレコードだけ捨てる。
        LOG_PRINTF("LTE: ERROR MQTT payload too large (%u bytes)\n", (unsigned)len);
        return false;
    }
    uint8_t* p = mqttBuffer_;
    *p++ = MQTT_PUBLISH;
    p += writeRemainingLength(p, remaining);
    p += writeString(p, config_.mqttTopic, topicLen);
    memcpy(p, data, len);
    p += len;

    return sendRaw(mqttBuffer_, p - mqttBuffer_);
}

bool LteModule::send(const char* str) {
    return send(reinterpret_cast<const uint8_t*>(str), strlen(str));
}

bool LteModule::maintain() {
    if (!isConnected()) return false;
    if (config_.transport != Transport::Mqtt || config_.mqttKeepAliveSec == 0) return true;

    // ブローカーは keep alive の 1.5 倍の間なにも届かないと切断する。
    // PUBLISH も通信として数えられるので、送信が止まっているときだけ PINGREQ を送る。
    const unsigned long pingIntervalMs = config_.mqttKeepAliveSec * 1000UL / 2;
    if (millis() - lastTxMs_ < pingIntervalMs) return true;

    // QoS 0 の PUBLISH には応答が無いので、届くのは PINGRESP くらい。
    // モジュールの受信バッファに溜め続けないよう、ここで読み捨てる。
    drainReceive();
    if (!isConnected()) return false;

    static const uint8_t pingreq[] = { MQTT_PINGREQ, 0x00 };
    return sendRaw(pingreq, sizeof(pingreq));
}

bool LteModule::sendRaw(const uint8_t* data, size_t len) {
    if (!wio_.SocketSend(connectId_, data, (int)len)) {
        LOG_PRINTF("LTE: ERROR SocketSend (err=%d)\n", (int)wio_.GetLastError());
        closeSocket();
        return false;
    }
    lastTxMs_ = millis();
    return true;
}

void LteModule::drainReceive() {
    // 1 回の SocketReceive で読めるのは前回以降に届いた分だけ。PINGRESP(2 バイト) が
    // keep alive ごとに 1 つ届く程度なので、バッファが溢れることはない。
    const int n = wio_.SocketReceive(connectId_, mqttBuffer_, MQTT_BUFFER_SIZE);
    if (n < 0) {
        LOG_PRINTF("LTE: ERROR SocketReceive (err=%d)\n", (int)wio_.GetLastError());
        closeSocket();
    }
}

void LteModule::closeSocket() {
    if (connectId_ < 0) return;
    if (!wio_.SocketClose(connectId_)) {
        LOG_PRINTF("LTE: ERROR SocketClose (err=%d)\n", (int)wio_.GetLastError());
    }
    connectId_ = -1;
}
