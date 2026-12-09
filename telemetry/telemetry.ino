#include <WioLTEforArduino.h>
#include <STM32FreeRTOS.h>
#include "src/gnss/Gnss.h"
#include "src/imu/Imu.h"
#include "src/serial_log/SerialLog.h"
#include "src/SensorDataPipeline/SensorDataPipeline.h"

// ---- Operation Parameters ----
static constexpr int CLOUD_SEND_DIVISOR = 5;   // 50Hz / 5 = 10Hz cloud send
static constexpr unsigned long TIME_RESYNC_INTERVAL_MS = 10UL * 60 * 1000;  // 10 min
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
static uint64_t baseEpochMs = 0;
static unsigned long baseMillis = 0;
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

  // Initialize data pipeline (PSRAM-backed queues)
  SensorDataPipeline::Config pipeConfig;
  if (!pipeline.begin(pipeConfig)) {
      Serial.println("FATAL: Pipeline init failed");
      NVIC_SystemReset();
  }

  SerialUSB.println("### Start tasks.");
  xTaskCreate(getImuTask, nullptr, 8192 / 4, nullptr, 2, nullptr);
  xTaskCreate(CellularTask, nullptr, 8192 / 4, nullptr, 1, nullptr);

  SerialUSB.println("### Setup completed.");
  vTaskStartScheduler();
  for (;;) __asm__("wfi");
}

void loop() {
}

// Convert UTC date/time to Unix epoch (seconds since 1970-01-01 00:00:00 UTC).
// Pure arithmetic, no timezone dependency (unlike mktime which uses TZ setting).
static time_t utcToEpoch(int y, int m, int d, int h, int min, int sec) {
    if (m <= 2) { y--; m += 12; }
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m - 3) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = (long)era * 146097L + (long)doe - 719468L;
    return days * 86400L + h * 3600L + min * 60L + sec;
}

////////////////////////////////////////////////////////////////////////////////////////
// 
void getImuTask(void* pvParameters) {
    const TickType_t xFrequency = pdMS_TO_TICKS(20);  // 20ms = 50Hz
    TickType_t xLastWakeTime = xTaskGetTickCount();

    while (1) {
        IMUData imuData = {};
        
        imu.update();
        imuData = imu.getData();

        uint64_t localBaseEpoch;
        unsigned long localBaseMillis;
        taskENTER_CRITICAL();
        localBaseEpoch = baseEpochMs;
        localBaseMillis = baseMillis;
        taskEXIT_CRITICAL();

        unsigned long currentMillis = millis();
        uint64_t currentEpochMs = localBaseEpoch + (currentMillis - localBaseMillis);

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