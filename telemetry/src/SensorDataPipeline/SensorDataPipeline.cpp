#include "SensorDataPipeline.h"
#include <Arduino.h>
#include "../serial_log/SerialLog.h"

bool SensorDataPipeline::begin() {
    Config defaultConfig;
    return begin(defaultConfig);
}

bool SensorDataPipeline::begin(const Config& config) {
    config_ = config;

    cloudQueue_ = xQueueCreate(config_.cloudQueueSize, sizeof(telemetry_v1_Telemetry));
    if (!cloudQueue_) {
        LOG_PRINTLN("SensorDataPipeline: FATAL - cloud queue creation failed");
        return false;
    }

    LOG_PRINTF("SensorDataPipeline: initialized. Free heap: %u bytes\n", (unsigned)xPortGetFreeHeapSize());
    return true;
}

bool SensorDataPipeline::pushCloudData(const telemetry_v1_Telemetry& data) {
    if (xQueueSend(cloudQueue_, &data, (TickType_t)0) == pdTRUE) return true;

    // Queue full: the newest record matters most, so make room by discarding
    // the oldest one. CellularTask may pop concurrently, in which case the
    // receive finds nothing to discard and the retry succeeds anyway.
    telemetry_v1_Telemetry discarded;
    if (xQueueReceive(cloudQueue_, &discarded, (TickType_t)0) == pdTRUE) {
        cloudDropCount_++;
        if (cloudDropCount_ % 100 == 1) {
            LOG_PRINTF("SensorDataPipeline: cloud queue full, dropped oldest (seq %lu, %lu total)\n",
                       (unsigned long)discarded.sequence, cloudDropCount_);
        }
    }

    // Single producer, so the slot freed above cannot be taken by anyone else.
    if (xQueueSend(cloudQueue_, &data, (TickType_t)0) != pdTRUE) {
        cloudDropCount_++;
        LOG_PRINTF("SensorDataPipeline: cloud queue full, dropped newest (seq %lu)\n",
                   (unsigned long)data.sequence);
        return false;
    }
    return true;
}

bool SensorDataPipeline::popCloudData(telemetry_v1_Telemetry& data, TickType_t timeout) {
    return xQueueReceive(cloudQueue_, &data, timeout) == pdTRUE;
}

size_t SensorDataPipeline::cloudQueueCount() const {
    return uxQueueMessagesWaiting(cloudQueue_);
}
