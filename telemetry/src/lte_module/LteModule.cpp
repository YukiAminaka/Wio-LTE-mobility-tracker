#include "LteModule.h"
#include <cstring>
#include <STM32FreeRTOS.h>
#include "../serial_log/SerialLog.h"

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

    if (!modemReady_) {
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
        modemReady_ = true;
    }

    LOG_PRINTF("LTE: open %s:%d (UDP)\n", config_.host, config_.port);
    connectId_ = wio_.SocketOpen(config_.host, config_.port, WIOLTE_UDP);
    if (connectId_ < 0) {
        LOG_PRINTF("LTE: ERROR SocketOpen (err=%d)\n", (int)wio_.GetLastError());
        // ソケットすら開けないなら PDP 接続から張り直す
        modemReady_ = false;
        return false;
    }

    LOG_PRINTLN("LTE: connected");
    return true;
}

bool LteModule::send(const uint8_t* data, size_t len) {
    if (!isConnected()) return false;

    if (!wio_.SocketSend(connectId_, data, (int)len)) {
        LOG_PRINTF("LTE: ERROR SocketSend (err=%d)\n", (int)wio_.GetLastError());
        closeSocket();
        return false;
    }
    return true;
}

bool LteModule::send(const char* str) {
    return send(reinterpret_cast<const uint8_t*>(str), strlen(str));
}

void LteModule::closeSocket() {
    if (connectId_ < 0) return;
    if (!wio_.SocketClose(connectId_)) {
        LOG_PRINTF("LTE: ERROR SocketClose (err=%d)\n", (int)wio_.GetLastError());
    }
    connectId_ = -1;
}
