#pragma once
#include <cstdint>
#include <cstddef>
#include <STM32FreeRTOS.h>
#include <queue.h>
#include "../proto/telemetry/v1/telemetry.pb.h"

// クラウド送信用 Queue の要素型は nanopb が生成した telemetry_v1_Telemetry をそのまま使う。
// xQueueSend は値をバイトコピーするため、要素型はポインタを含まない POD である必要がある。
// telemetry.proto に string / bytes / repeated を追加する場合は、telemetry.options で
// max_size / max_count を必ず指定すること（未指定だと pb_callback_t が生成され、
// 送信元タスクのメモリを指すポインタが Queue 越しに渡ってしまう）。

class SensorDataPipeline {
public:
    struct Config {
        size_t cloudQueueSize = 100;   // items in cloud queue (仮の数値、どのくらい必要か検討する)
        size_t batchSize = 24;        // items per cloud batch
    };

    bool begin();
    bool begin(const Config& config);

    /// Push telemetry record to cloud queue (non-blocking).
    /// If the queue is full, the oldest record is discarded to make room, so the
    /// queue always holds the most recent records. Call from one producer task only.
    /// Returns false only if the new record itself could not be queued.
    bool pushCloudData(const telemetry_v1_Telemetry& data);

    /// Receive one record from cloud queue (blocking)
    bool popCloudData(telemetry_v1_Telemetry& data, TickType_t timeout = portMAX_DELAY);

    /// Get number of items waiting in cloud queue
    size_t cloudQueueCount() const;

    /// Get config
    const Config& config() const { return config_; }

    /// Stats
    unsigned long cloudDropCount() const { return cloudDropCount_; }

private:
    Config config_;
    QueueHandle_t cloudQueue_ = nullptr;

    unsigned long cloudDropCount_ = 0;
};
