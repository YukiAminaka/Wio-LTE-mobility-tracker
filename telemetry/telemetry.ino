#include <WioLTEforArduino.h>
#include <STM32FreeRTOS.h>
#include "src/nanopb/pb_encode.h"
#include "src/gnss/Gnss.h"
#include "src/imu/Imu.h"
#include "src/serial_log/SerialLog.h"
#include "src/SensorDataPipeline/SensorDataPipeline.h"
#include "src/time_sync/TimeSync.h"
#include "src/lte_module/LteModule.h"

// ---- Operation Parameters ----
static constexpr int CLOUD_SEND_DIVISOR = 5;   // 50Hz / 5 = 10Hz cloud send
// millis() runs ~0.1 % slow against GNSS time on this board (~1 ms/s, seen as
// a steadily growing measured_at -> server offset). Re-syncing every 10 s caps
// the accumulated error at ~10 ms; NAV-PVT now arrives ~50 ms after its epoch,
// so frequent re-anchoring is cheap and safe.
static constexpr unsigned long TIME_RESYNC_INTERVAL_MS = 10UL * 1000;       // 10 s
static constexpr unsigned long TIME_RESYNC_RETRY_MS = 10UL * 1000;          // retry after a failed re-sync
// A re-sync normally corrects ~+10 ms (the millis() drift over 10 s). Only log
// corrections larger than this, which point at a jump or a GNSS problem.
static constexpr int32_t TIME_RESYNC_LOG_THRESHOLD_MS = 50;
// A PVT older than this means the receiver has stopped streaming; re-syncing to
// it would only re-apply the anchor we already have.
static constexpr unsigned long GNSS_PVT_STALE_MS = 1000;
// Diagnostic: how often getGnssTask logs the GNSS UART byte / NAV-PVT rate.
static constexpr unsigned long GNSS_RATE_LOG_INTERVAL_MS = 10UL * 1000;
// Below this ground speed headMot is mostly noise, so the last heading is kept.
static constexpr int32_t HEADING_MIN_SPEED_MMPS = 500;  // 0.5 m/s
static constexpr uint8_t GNSS_MIN_SIV = 4;                    // minimum satellites required before proceeding
static constexpr unsigned long GNSS_FIX_TIMEOUT_MS = 300000;  // 5 min - restart if no fix
static constexpr unsigned long CELLULAR_RECONNECT_DELAY_MS = 10UL * 1000;
// How long CellularTask blocks on an empty queue before re-checking the link.
// Records arrive at 10 Hz once getImuTask is running; until the GNSS fix is
// acquired there is no producer, so the wait simply times out and repeats.
static constexpr unsigned long CELLULAR_QUEUE_WAIT_MS = 5000;
// Log one "sent seq" line per this many records (10 Hz -> every 10 s).
static constexpr uint32_t SENT_LOG_EVERY = 100;
// SORACOM Beam MQTT entry point. Beam forwards to the MQTT broker configured
// in the SIM group (the destination and any IMSI-in-topic option live there).
static constexpr const char* BEAM_MQTT_HOST = "beam.soracom.io";
static constexpr int BEAM_MQTT_PORT = 1883;
static constexpr const char* MQTT_TOPIC = "bicycle/telemetry";

// ---- Driver Instances ----
static GNSSDriver gnss;
static IMUDriver imu;
static SensorDataPipeline pipeline;

// ---- State ----
static unsigned long dataNumber = 0;      // IMU samples taken (50 Hz)
static uint32_t cloudSequence = 0;        // records queued for the cloud (telemetry.sequence)
static SemaphoreHandle_t i2cMutex = NULL;

WioCellular Wio;
static LteModule lte(Wio);

////////////////////////////////////////////////////////////////////////////////////////
// setup
// loop

void setup() {
  delay(1000);
  SerialUSB.begin(115200);

  SerialUSB.println("");
  SerialUSB.println("--- START ---------------------------------------------------");

  SerialLog::init();
  delay(2000);

  setenv("TZ", "JST-9", 1);
  tzset();

  // Create shared I2C bus mutex before initializing I2C peripherals (IMU)
  i2cMutex = xSemaphoreCreateMutex();
  if (i2cMutex == NULL) {
      LOG_PRINTLN("FATAL: I2C mutex creation failed");
      while (1) { delay(1000); }  // scheduler not started yet
  }

  LOG_PRINTLN("### I/O Initialize.");
  LteModule::Config lteConfig;
  lteConfig.transport = LteModule::Transport::Mqtt;
  lteConfig.host = BEAM_MQTT_HOST;
  lteConfig.port = BEAM_MQTT_PORT;
  lteConfig.mqttTopic = MQTT_TOPIC;
  // mqttClientId is left as nullptr: the SIM's IMSI is used.
  lte.init(lteConfig);

  // Grove connectors (UART: GNSS, I2C: IMU) are unpowered until this is called.
  LOG_PRINTLN("### Power supply ON (Grove).");
  Wio.PowerSupplyGrove(true);
  delay(500);

  // Initialize GNSS
  GNSSDriver::Config gnssConfig;
  gnssConfig.minSIV = GNSS_MIN_SIV;
  if (!gnss.begin(gnssConfig)) {
      LOG_PRINTLN("FATAL: GNSS init failed");
      while (1) { delay(1000); }  // scheduler not started yet
  }

  // Initialize IMU with shared I2C mutex
  if (!imu.begin(IMUDriver::Config{}, i2cMutex)) {
      LOG_PRINTLN("FATAL: IMU init failed");
      while (1) { delay(1000); }  // scheduler not started yet
  }

  // Initialize data pipeline (CellularTask reads it from the start)
  SensorDataPipeline::Config pipeConfig;
  if (!pipeline.begin(pipeConfig)) {
      LOG_PRINTLN("FATAL: Pipeline init failed");
      while (1) { delay(1000); }
  }

  LOG_PRINTLN("### Start tasks.");
  // The GNSS fix wait and the LTE connect each take tens of seconds, so they
  // run side by side: getGnssTask waits for the fix (yielding between polls)
  // while CellularTask connects. getImuTask is started by getGnssTask once the
  // time base is anchored, so no record is produced without a valid timestamp.
  // GNSS runs above IMU: its loop is short, but it must not be held off long
  // enough for the 64-byte UART buffer to overflow.
  // getGnssTask owns the fix timeout and the IMU start, so if it is missing
  // nothing would ever be produced: fail here while setup() still owns startup.
  if (xTaskCreate(getGnssTask, nullptr, 8192 / 4, nullptr, 3, nullptr) != pdPASS) {
      LOG_PRINTLN("FATAL: GNSS task creation failed");
      while (1) { delay(1000); }  // scheduler not started yet
  }
  if (xTaskCreate(CellularTask, nullptr, 8192 / 4, nullptr, 1, nullptr) != pdPASS) {
      LOG_PRINTLN("FATAL: Cellular task creation failed");
      while (1) { delay(1000); }  // scheduler not started yet
  }

  LOG_PRINTLN("### Setup completed.");
  vTaskStartScheduler();
  for (;;) __asm__("wfi");
}

void loop() {
}

// ---- Task: IMU + Queue Push ----
void getImuTask(void* pvParameters) {
    const TickType_t xFrequency = pdMS_TO_TICKS(20);  // 20ms = 50Hz
    TickType_t xLastWakeTime = xTaskGetTickCount();
    float lastHeadingDeg = 0.0f;  // last heading taken while moving with a live fix

    while (1) {
        IMUData imuData = {};
        
        imu.update();
        const uint32_t sampleMillis = millis();  // as close to the I2C read as possible
        imuData = imu.getData();

        const uint64_t currentEpochMs = TimeSync::toEpochMs(sampleMillis);

        GNSSData gnssData = gnss.getData();  // thread-safe

        // Push to cloud queue
        if (dataNumber % CLOUD_SEND_DIVISOR == 0) {
            // fixOk alone is not enough: if the UART stops, the last PVT (and its
            // fixOk = true) stays in place, so also require it to be recent.
            const bool pvtFresh = (millis() - gnssData.rxMillis) <= GNSS_PVT_STALE_MS;
            const bool fixOk = gnssData.fixOk && pvtFresh;

            // headMot is only meaningful while moving with a live fix; otherwise
            // hold the last good heading so the bike does not spin when stopped.
            if (fixOk && gnssData.speed >= HEADING_MIN_SPEED_MMPS) {
                lastHeadingDeg = gnssData.headMot * 1e-5f;  // deg * 1e-5 -> deg
            }

            telemetry_v1_Telemetry record = telemetry_v1_Telemetry_init_zero;
            record.sequence     = cloudSequence++;
            record.timestamp_ms = currentEpochMs;
            // Without a live fix these are the last received position; fix_ok
            // tells the receiver not to treat them as current.
            record.lat_e7       = gnssData.lat_e7;   // u-blox の整数値をそのまま使う
            record.lon_e7       = gnssData.lon_e7;
            record.siv          = gnssData.siv;
            record.fix_ok       = fixOk;
            // gSpeed は有効な fix が無いと意味を持たないので 0 にする
            record.speed        = fixOk ? gnssData.speed / 1000.0f : 0.0f;  // mm/s -> m/s
            record.heading      = lastHeadingDeg;
            // TODO: IMU の acc/gyro から姿勢を求めて設定する
            record.roll         = 0.0f;
            record.pitch        = 0.0f;

            pipeline.pushCloudData(record);
        }
        

        dataNumber++;
        vTaskDelayUntil(&xLastWakeTime, xFrequency);
    }
}

// ---- Task: GNSS reception + time re-sync ----
// First waits for a GNSS fix (>= GNSS_MIN_SIV satellites) and valid time,
// anchors the time base and starts getImuTask. Restarts the board if no fix
// arrives within GNSS_FIX_TIMEOUT_MS.
// After that it polls the UART far faster than the 10 Hz solution rate: the job
// here is to drain the 64-byte RX buffer before it overflows, not to sample at
// 10 Hz. Parsed NAV-PVT data is published through gnss.getData()/getTime().
void getGnssTask(void* pvParameters) {
    LOG_PRINTF("Waiting for GNSS fix (>= %u satellites)...\n", GNSS_MIN_SIV);
    if (!gnss.waitForValidTime(GNSS_FIX_TIMEOUT_MS)) {
        LOG_PRINTLN("FATAL: GNSS fix not acquired within timeout, restarting");
        NVIC_SystemReset();
    }

    // Anchor the time base before any task produces a timestamp.
    if (!TimeSync::syncFromGnss(gnss.getTime())) {
        LOG_PRINTLN("FATAL: initial time sync from GNSS failed, restarting");
        NVIC_SystemReset();
    }
    LOG_PRINTLN("Time synced from GNSS");

    if (xTaskCreate(getImuTask, nullptr, 8192 / 4, nullptr, 2, nullptr) != pdPASS) {
        // Out of heap: a reset would fail the same way, so stop here instead.
        LOG_PRINTLN("FATAL: IMU task creation failed");
        vTaskSuspend(NULL);  // scheduler is running: delay() would busy-wait
    }

    const TickType_t xFrequency = pdMS_TO_TICKS(GNSSDriver::UART_DRAIN_INTERVAL_MS);
    TickType_t xLastWakeTime = xTaskGetTickCount();
    unsigned long lastResyncMs = millis();  // just synced above
    unsigned long resyncAfterMs = TIME_RESYNC_INTERVAL_MS;
    // Diagnostic: actual GNSS UART load. 38400 baud carries at most 3840 B/s;
    // at that ceiling the receiver's TX buffer backs up and NAV-PVT arrives late.
    unsigned long lastRateLogMs = millis();
    uint32_t lastRxBytes = gnss.rxByteCount();
    uint32_t lastPvtCount = gnss.pvtCount();

    while (1) {
        gnss.update();

        if (millis() - lastRateLogMs >= GNSS_RATE_LOG_INTERVAL_MS) {
            const unsigned long now = millis();
            const uint32_t bytes = gnss.rxByteCount();
            const uint32_t pvts = gnss.pvtCount();
            const unsigned long elapsed = now - lastRateLogMs;
            LOG_PRINTF("GNSS UART: %lu B/s, NAV-PVT %lu.%01lu /s\n",
                       (unsigned long)((bytes - lastRxBytes) * 1000UL / elapsed),
                       (unsigned long)((pvts - lastPvtCount) * 1000UL / elapsed),
                       (unsigned long)((pvts - lastPvtCount) * 10000UL / elapsed % 10));
            lastRateLogMs = now;
            lastRxBytes = bytes;
            lastPvtCount = pvts;
        }

        if (millis() - lastResyncMs >= resyncAfterMs) {
            const GNSSTime t = gnss.getTime();
            const bool fresh = (millis() - t.rxMillis) <= GNSS_PVT_STALE_MS;
            int32_t correctionMs = 0;

            if (fresh && TimeSync::syncFromGnss(t, &correctionMs)) {
                if (correctionMs > TIME_RESYNC_LOG_THRESHOLD_MS || correctionMs < -TIME_RESYNC_LOG_THRESHOLD_MS) {
                    LOG_PRINTF("Time re-synced from GNSS (correction %ld ms)\n", (long)correctionMs);
                }
                resyncAfterMs = TIME_RESYNC_INTERVAL_MS;
            } else {
                // Keep running on millis() from the last anchor; just try again soon.
                LOG_PRINTF("WARNING: GNSS time %s, keeping previous time base\n",
                           fresh ? "invalid" : "stale");
                resyncAfterMs = TIME_RESYNC_RETRY_MS;
            }
            lastResyncMs = millis();
        }

        vTaskDelayUntil(&xLastWakeTime, xFrequency);
    }
}

// ---- Task: Cellular Data Transmission ----
// Takes telemetry records off the pipeline queue, encodes them as protobuf and
// publishes one MQTT message (QoS 0) per record to SORACOM Beam. The send rate follows
// the producer (getImuTask, 10 Hz); while the link is down records stay in the
// queue and are flushed after reconnecting. If the queue fills up meanwhile,
// the oldest records are dropped so the newest ones are sent.
// Connection setup and recovery live in LteModule.
void CellularTask(void* pvParameters) {
    uint8_t buffer[telemetry_v1_Telemetry_size];

    while (true) {
        if (!lte.isConnected()) {
            if (!lte.connect()) {
                LOG_PRINTF("LTE: connect failed, retry in %lu s\n", CELLULAR_RECONNECT_DELAY_MS / 1000);
                vTaskDelay(pdMS_TO_TICKS(CELLULAR_RECONNECT_DELAY_MS));
                continue;
            }
        }

        // Block until a record arrives. Polling with a 0 timeout would spin this
        // task and starve the idle task.
        telemetry_v1_Telemetry record = telemetry_v1_Telemetry_init_zero;
        if (!pipeline.popCloudData(record, pdMS_TO_TICKS(CELLULAR_QUEUE_WAIT_MS))) {
            // Nothing to send (e.g. still waiting for the GNSS fix): keep the
            // MQTT session alive. On failure the next iteration reconnects.
            lte.maintain();
            continue;
        }

        pb_ostream_t stream = pb_ostream_from_buffer(buffer, sizeof(buffer));
        if (!pb_encode(&stream, telemetry_v1_Telemetry_fields, &record)) {
            LOG_PRINTF("LTE: encode failed (seq %lu): %s\n",
                       (unsigned long)record.sequence, PB_GET_ERROR(&stream));
            continue;
        }

        // On failure LteModule closes the socket; the next iteration reconnects.
        // This one record is lost (QoS 0 gives no delivery guarantee anyway).
        if (lte.send(buffer, stream.bytes_written)) {
            // At 10 Hz a line per record buries everything else: log every
            // SENT_LOG_EVERY-th record, plus any record sent with a backlog.
            const unsigned queued = (unsigned)pipeline.cloudQueueCount();
            if (record.sequence % SENT_LOG_EVERY == 0 || queued > 0) {
                LOG_PRINTF("LTE: sent seq %lu (%u bytes, %u queued)\n",
                           (unsigned long)record.sequence, (unsigned)stream.bytes_written, queued);
            }
        }
    }
}

////////////////////////////////////////////////////////////////////////////////////////