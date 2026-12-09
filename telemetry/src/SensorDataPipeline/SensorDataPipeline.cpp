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
    if (xQueueSend(cloudQueue_, &data, (TickType_t)0) != pdTRUE) {
        cloudDropCount_++;
        if (cloudDropCount_ % 100 == 1) {
            LOG_PRINTF("SensorDataPipeline: cloud queue full, dropped %lu packets\n", cloudDropCount_);
        }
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
