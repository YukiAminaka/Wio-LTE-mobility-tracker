#include "Gnss.h"
#include <SparkFun_u-blox_GNSS_v3.h>
#include "../serial_log/SerialLog.h"
#include <Arduino.h>

static SFE_UBLOX_GNSS_SERIAL gnss_; // シリアル通信でu-blox GNSSモジュールと通信するためのオブジェクト

// Shared state (protected by mutex_)
// static portMUX_TYPE mutex_ = portMUX_INITIALIZER_UNLOCKED;
static GNSSData data_ = {};
static GNSSTime time_ = {};

// Auto PVT callback - called by checkCallbacks() when new NAV-PVT arrives
static void pvtCallback(UBX_NAV_PVT_data_t *pvt) {
    const uint32_t rxMillis = millis();
    taskENTER_CRITICAL();
    data_.lat_e7    = pvt->lat;     // u-blox UBX: 1e-7 deg, stored as-is
    data_.lon_e7    = pvt->lon;
    data_.altitude  = pvt->height;  // mm above ellipsoid (matches former getAltitude())
    data_.siv       = pvt->numSV;
    data_.speed     = pvt->gSpeed;                  // mm/s
    data_.fixOk     = pvt->flags.bits.gnssFixOK;
    time_.year      = pvt->year;
    time_.month     = pvt->month;
    time_.day       = pvt->day;
    time_.hour      = pvt->hour;
    time_.minute    = pvt->min;
    time_.second    = pvt->sec;
    time_.millisecond = pvt->iTOW % 1000;  // matches getMillisecond() implementation
    time_.valid     = pvt->valid.bits.validDate && pvt->valid.bits.validTime;
    time_.rxMillis  = rxMillis;
    taskEXIT_CRITICAL();
}

bool GNSSDriver::begin(const Config& config) {
    config_ = config;
    Serial.begin(config.baudRate);

    int retries = 0;
    while (!gnss_.begin(Serial)) { //Connect to the u-blox module using Serial (UART)
        if (++retries > config.maxRetries) {
            LOG_PRINTF("GNSSDriver: init failed after %d retries\n", config.maxRetries);
            return false;
        }
        delay(config.retryDelayMs);
    }

    gnss_.setUART1Output(COM_TYPE_UBX); //Set the UART1 port to output UBX only (turn off NMEA noise)
    gnss_.saveConfigSelective(VAL_CFG_SUBSEC_IOPORT); //Save (only) the communications port settings to flash and BBR
    gnss_.setMeasurementRate(config.measurementRateMs); //Produce one solution every config.measurementRateMs milliseconds(NAV SIG produces a _lot_ of data!)

    if (config.enableL5) {
        gnss_.setVal8(UBLOX_CFG_SIGNAL_GPS_L5_ENA, 1); // Make sure the GPS L5 band is enabled
        gnss_.setGPSL5HealthOverride(true); // Mark L5 signals as healthy - store in RAM and BBR
    }

    gnss_.setLNAMode(SFE_UBLOX_LNA_MODE_NORMAL); // Set the LNA gain to normal (full). Other options: LOWGAIN, BYPASS
    gnss_.softwareResetGNSSOnly(); // Restart the GNSS to apply the L5 health override

    // Register auto PVT callback (streaming mode)
    // Module will continuously output NAV-PVT at the configured measurement rate.
    // pvtCallback is invoked from checkCallbacks() when new data arrives.
    gnss_.setAutoPVTcallbackPtr(&pvtCallback);

    LOG_PRINTLN("GNSSDriver: initialized (callback mode)");
    return true;
}

void GNSSDriver::update() {
    gnss_.checkUblox();
    gnss_.checkCallbacks();
}

GNSSData GNSSDriver::getData() const {
    GNSSData d;
    taskENTER_CRITICAL();
    d = data_;
    taskEXIT_CRITICAL();
    return d;
}

GNSSTime GNSSDriver::getTime() const {
    GNSSTime t;
    taskENTER_CRITICAL();
    t = time_;
    taskEXIT_CRITICAL();
    return t;
}

bool GNSSDriver::waitForValidTime(unsigned long timeoutMs) {
    // The UART RX buffer (SERIAL_RX_BUFFER_SIZE = 64 on the SeeedJP core) is
    // smaller than one NAV-PVT frame (108 bytes), so the port has to be drained
    // every few ms or frames are truncated and never parse. Only the progress
    // log follows pollIntervalMs.
    const unsigned long start = millis();
    unsigned long lastLog = start;
    while (millis() - start < timeoutMs) {
        update();

        GNSSTime t = getTime();
        GNSSData d = getData();

        if (t.valid && d.siv >= config_.minSIV) {
            return true;
        }

        if (millis() - lastLog >= config_.pollIntervalMs) {
            LOG_PRINTF("GNSSDriver: waiting for time... SIV: %u\n", d.siv);
            lastLog = millis();
        }
        delay(UART_DRAIN_INTERVAL_MS);
    }
    return false;
}