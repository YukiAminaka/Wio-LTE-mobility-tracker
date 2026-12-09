#include <WioLTEforArduino.h>
#include <STM32FreeRTOS.h>
#include "src/gnss/Gnss.h"
#include "src/imu/Imu.h"
#include "src/serial_log/SerialLog.h"
#include "src/SensorDataPipeline/SensorDataPipeline.h"
#include "src/time_sync/TimeSync.h"

// ---- Operation Parameters ----
static constexpr int CLOUD_SEND_DIVISOR = 5;   // 50Hz / 5 = 10Hz cloud send
static constexpr unsigned long TIME_RESYNC_INTERVAL_MS = 10UL * 60 * 1000;  // 10 min
static constexpr unsigned long TIME_RESYNC_RETRY_MS = 10UL * 1000;          // retry after a failed re-sync
// A PVT older than this means the receiver has stopped streaming; re-syncing to
// it would only re-apply the anchor we already have.
static constexpr unsigned long GNSS_PVT_STALE_MS = 1000;
static constexpr uint8_t GNSS_MIN_SIV = 3;                    // minimum satellites required before proceeding
static constexpr unsigned long GNSS_FIX_TIMEOUT_MS = 300000;  // 5 min - restart if no fix
#define INTERVAL        (60000)
#define RECEIVE_TIMEOUT (10000)

// ---- Driver Instances ----
static GNSSDriver gnss;
static IMUDriver imu;
static SensorDataPipeline pipeline;

// ---- State ----
static unsigned long dataNumber = 0;
static SemaphoreHandle_t i2cMutex = NULL;

WioCellular Wio;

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
      Serial.println("FATAL: I2C mutex creation failed");
      while (1) { vTaskDelay(pdMS_TO_TICKS(1000)); }
  }

  SerialUSB.println("### I/O Initialize.");
  Wio.Init();

  Wio.SetDelayFunction([](int milliseconds) {
    vTaskDelay(pdMS_TO_TICKS(milliseconds));
  });
  Wio.SetDoWorkInWaitForAvailableFunction([]() {
  });

  // Initialize GNSS
  GNSSDriver::Config gnssConfig;
  gnssConfig.minSIV = GNSS_MIN_SIV;
  if (!gnss.begin(gnssConfig)) {
      Serial.println("FATAL: GNSS init failed");
      while (1) { vTaskDelay(pdMS_TO_TICKS(1000)); }
  }

  // Initialize IMU with shared I2C mutex
  if (!imu.begin(IMUDriver::Config{}, i2cMutex)) {
      Serial.println("FATAL: IMU init failed");
      while (1) { vTaskDelay(pdMS_TO_TICKS(1000)); }
  }

  // Wait for GNSS satellite fix (>= GNSS_MIN_SIV satellites) and valid time.
  // Block here until fix is acquired; restart if timeout expires.
  Serial.printf("Waiting for GNSS fix (>= %u satellites)...\n", GNSS_MIN_SIV);
  if (!gnss.waitForValidTime(GNSS_FIX_TIMEOUT_MS)) {
      Serial.println("FATAL: GNSS fix not acquired within timeout, restarting");
      NVIC_SystemReset();
  }

  // Anchor the time base before any task produces a timestamp.
  if (!TimeSync::syncFromGnss(gnss.getTime())) {
      LOG_PRINTLN("FATAL: initial time sync from GNSS failed, restarting");
      NVIC_SystemReset();
  }
  LOG_PRINTLN("Time synced from GNSS");

  // Initialize data pipeline (PSRAM-backed queues)
  SensorDataPipeline::Config pipeConfig;
  if (!pipeline.begin(pipeConfig)) {
      Serial.println("FATAL: Pipeline init failed");
      NVIC_SystemReset();
  }

  SerialUSB.println("### Start tasks.");
  // GNSS runs above IMU: its loop is short, but it must not be held off long
  // enough for the 64-byte UART buffer to overflow.
  xTaskCreate(getGnssTask, nullptr, 8192 / 4, nullptr, 3, nullptr);
  xTaskCreate(getImuTask, nullptr, 8192 / 4, nullptr, 2, nullptr);
  xTaskCreate(CellularTask, nullptr, 8192 / 4, nullptr, 1, nullptr);

  SerialUSB.println("### Setup completed.");
  vTaskStartScheduler();
  for (;;) __asm__("wfi");
}

void loop() {
}

////////////////////////////////////////////////////////////////////////////////////////
// 
void getImuTask(void* pvParameters) {
    const TickType_t xFrequency = pdMS_TO_TICKS(20);  // 20ms = 50Hz
    TickType_t xLastWakeTime = xTaskGetTickCount();

    while (1) {
        IMUData imuData = {};
        
        imu.update();
        const uint32_t sampleMillis = millis();  // as close to the I2C read as possible
        imuData = imu.getData();

        const uint64_t currentEpochMs = TimeSync::toEpochMs(sampleMillis);

        GNSSData gnssData = gnss.getData();  // thread-safe

        // Push to cloud queue (every 10th cycle @ 20Hz)
        if (dataNumber % CLOUD_SEND_DIVISOR == 0) {
            telemetry_v1_Telemetry record = telemetry_v1_Telemetry_init_zero;
            record.sequence     = (uint32_t)dataNumber;
            record.timestamp_ms = currentEpochMs;
            record.lat_e7       = gnssData.lat_e7;   // u-blox の整数値をそのまま使う
            record.lon_e7       = gnssData.lon_e7;
            record.siv          = gnssData.siv;
            // TODO: IMU の acc/gyro から姿勢・方位を、GNSS から速度を求めて設定する
            record.roll         = 0.0f;
            record.pitch        = 0.0f;
            record.heading      = 0.0f;
            record.speed        = 0.0f;

            pipeline.pushCloudData(record);
        }
        

        dataNumber++;
        vTaskDelayUntil(&xLastWakeTime, xFrequency);
    }
}

// ---- Task: GNSS reception + time re-sync ----
// Polls the UART far faster than the 20 Hz solution rate: the job here is to
// drain the 64-byte RX buffer before it overflows, not to sample at 20 Hz.
// Parsed NAV-PVT data is published through gnss.getData()/getTime().
void getGnssTask(void* pvParameters) {
    const TickType_t xFrequency = pdMS_TO_TICKS(GNSSDriver::UART_DRAIN_INTERVAL_MS);
    TickType_t xLastWakeTime = xTaskGetTickCount();
    unsigned long lastResyncMs = millis();  // setup() has just synced
    unsigned long resyncAfterMs = TIME_RESYNC_INTERVAL_MS;

    while (1) {
        gnss.update();

        if (millis() - lastResyncMs >= resyncAfterMs) {
            const GNSSTime t = gnss.getTime();
            const bool fresh = (millis() - t.rxMillis) <= GNSS_PVT_STALE_MS;
            int32_t correctionMs = 0;

            if (fresh && TimeSync::syncFromGnss(t, &correctionMs)) {
                LOG_PRINTF("Time re-synced from GNSS (correction %ld ms)\n", (long)correctionMs);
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

////////////////////////////////////////////////////////////////////////////////////////
// CellularTask

void CellularTask(void* pvParameters) {
  SerialUSB.println("### Power supply ON.");
  Wio.PowerSupplyCellular(true);
  delay(500);

  SerialUSB.println("### Turn on or reset.");
  if (!Wio.TurnOnOrReset()) {
    SerialUSB.println("### ERROR! ###");
    vTaskDelete(nullptr);
  }

  SerialUSB.println("### Connecting to \"soracom.io\".");
  if (!Wio.Activate("soracom.io", "sora", "sora")) {
    SerialUSB.println("### ERROR! ###");
    vTaskDelete(nullptr);
  }

  while (true) {
    int connectId = -1;
    
    char data[100];
    snprintf(data, sizeof(data), "{\"uptime\":%lu}", millis() / 1000);
  
    SerialUSB.println("### Open.");
    connectId = Wio.SocketOpen("harvest.soracom.io", 8514, WIOLTE_UDP);
    if (connectId < 0) {
      SerialUSB.println("### ERROR! ###");
      goto err;
    }
  
    SerialUSB.println("### Send.");
    SerialUSB.print("Send:");
    SerialUSB.print(data);
    SerialUSB.println();
    if (!Wio.SocketSend(connectId, data)) {
      SerialUSB.println("### ERROR! ###");
      goto err;
    }
  
    SerialUSB.println("### Receive.");
    int length;
    length = Wio.SocketReceive(connectId, data, sizeof (data), RECEIVE_TIMEOUT);
    if (length < 0) {
      SerialUSB.println("### ERROR! ###");
      goto err;
    }
    if (length == 0) {
      SerialUSB.println("### RECEIVE TIMEOUT! ###");
      goto err;
    }
    SerialUSB.print("Receive:");
    SerialUSB.print(data);
    SerialUSB.println("");
  
err:
    if (connectId >= 0) {
      SerialUSB.println("### Close.");
      if (!Wio.SocketClose(connectId)) {
        SerialUSB.println("### ERROR! ###");
        goto err;
      }
    }

    vTaskDelay(pdMS_TO_TICKS(INTERVAL));
  }
}

////////////////////////////////////////////////////////////////////////////////////////