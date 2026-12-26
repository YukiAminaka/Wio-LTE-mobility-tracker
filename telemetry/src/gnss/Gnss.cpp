#include "Gnss.h"
#include <SparkFun_u-blox_GNSS_v3.h>
#include "../serial_log/SerialLog.h"
#include <Arduino.h>
#include <STM32FreeRTOS.h>

static SFE_UBLOX_GNSS_SERIAL gnss_; // シリアル通信でu-blox GNSSモジュールと通信するためのオブジェクト

// Shared state (protected by mutex_)
// static portMUX_TYPE mutex_ = portMUX_INITIALIZER_UNLOCKED;
static GNSSData data_ = {};
static GNSSTime time_ = {};
// Diagnostics: tells "no NAV-PVT arriving" apart from "NAV-PVT with numSV = 0".
static volatile uint32_t pvtCount_ = 0;
static volatile uint8_t fixType_ = 0;

// Auto PVT callback - called by checkCallbacks() when new NAV-PVT arrives
static void pvtCallback(UBX_NAV_PVT_data_t *pvt) {
    const uint32_t rxMillis = millis();
    taskENTER_CRITICAL();
    pvtCount_++;
    fixType_ = pvt->fixType;
    data_.lat_e7    = pvt->lat;     // u-blox UBX: 1e-7 deg, stored as-is
    data_.lon_e7    = pvt->lon;
    data_.altitude  = pvt->height;  // mm above ellipsoid (matches former getAltitude())
    data_.siv       = pvt->numSV;
    data_.speed     = pvt->gSpeed;                  // mm/s
    data_.headMot   = pvt->headMot;                 // deg * 1e-5
    data_.fixOk     = pvt->flags.bits.gnssFixOK;
    data_.rxMillis  = rxMillis;
    time_.year      = pvt->year;
    time_.month     = pvt->month;
    time_.day       = pvt->day;
    time_.hour      = pvt->hour;
    time_.minute    = pvt->min;
    time_.second    = pvt->sec;
    time_.millisecond = pvt->iTOW % 1000;  // matches getMillisecond() implementation
    time_.valid     = pvt->valid.bits.validDate && pvt->valid.bits.validTime &&
                      pvt->valid.bits.fullyResolved;
    time_.rxMillis  = rxMillis;
    taskEXIT_CRITICAL();
}

// Diagnostic: passes everything through to the GNSS UART and counts the bytes
// the library reads, so the actual UART load (bytes/s vs the baud-rate limit)
// can be logged. Only the GNSS task reads it, so a plain counter is enough.
class CountingStream : public Stream {
public:
    explicit CountingStream(Stream& s) : s_(s) {}
    int available() override { return s_.available(); }
    int read() override {
        const int c = s_.read();
        if (c >= 0) rxBytes_++;
        return c;
    }
    int peek() override { return s_.peek(); }
    void flush() override { s_.flush(); }
    size_t write(uint8_t b) override { return s_.write(b); }
    size_t write(const uint8_t* buf, size_t len) override { return s_.write(buf, len); }
    uint32_t rxBytes() const { return rxBytes_; }
private:
    Stream& s_;
    volatile uint32_t rxBytes_ = 0;
};
static CountingStream gnssStream_(Serial);

uint32_t GNSSDriver::rxByteCount() const { return gnssStream_.rxBytes(); }
uint32_t GNSSDriver::pvtCount() const { return pvtCount_; }

bool GNSSDriver::begin(const Config& config) {
    config_ = config;
    Serial.begin(config.baudRate);

    int retries = 0;
    while (!gnss_.begin(gnssStream_)) { //Connect to the u-blox module using Serial (UART)
        if (++retries > config.maxRetries) {
            LOG_PRINTF("GNSSDriver: init failed after %d retries\n", config.maxRetries);
            return false;
        }
        delay(config.retryDelayMs);
    }

    // UBX-NAV-SIG is ~16 bytes per tracked signal (hundreds of bytes per epoch
    // with multi-GNSS + L5). Left enabled in BBR (e.g. by the SparkFun NAV_SIG
    // example), it saturated the 38400-baud UART at the solution rate, so
    // NAV-PVT arrived ~5 s late and the time base was ~5 s behind. Turn it off
    // explicitly, in RAM and BBR, whatever the receiver has stored.
    if (!gnss_.setVal8(UBLOX_CFG_MSGOUT_UBX_NAV_SIG_UART1, 0, VAL_LAYER_RAM_BBR))
        LOG_PRINTLN("GNSSDriver: WARNING disable NAV-SIG on UART1 failed");

    if (!gnss_.setUART1Output(COM_TYPE_UBX)) //Set the UART1 port to output UBX only (turn off NMEA noise)
        LOG_PRINTLN("GNSSDriver: WARNING setUART1Output failed");
    if (!gnss_.saveConfigSelective(VAL_CFG_SUBSEC_IOPORT)) //Save (only) the communications port settings to flash and BBR
        LOG_PRINTLN("GNSSDriver: WARNING saveConfigSelective failed");
    if (!gnss_.setMeasurementRate(config.measurementRateMs)) //Produce one solution every config.measurementRateMs milliseconds
        LOG_PRINTF("GNSSDriver: WARNING setMeasurementRate(%u) failed\n", config.measurementRateMs);

    if (config.enableL5) {
        if (!gnss_.setVal8(UBLOX_CFG_SIGNAL_GPS_L5_ENA, 1)) // Make sure the GPS L5 band is enabled
            LOG_PRINTLN("GNSSDriver: WARNING enable GPS L5 failed");
        if (!gnss_.setGPSL5HealthOverride(true)) // Mark L5 signals as healthy - store in RAM and BBR
            LOG_PRINTLN("GNSSDriver: WARNING setGPSL5HealthOverride failed");
    }

    if (!gnss_.setLNAMode(SFE_UBLOX_LNA_MODE_NORMAL)) // Set the LNA gain to normal (full). Other options: LOWGAIN, BYPASS
        LOG_PRINTLN("GNSSDriver: WARNING setLNAMode failed");

    // Register auto PVT callback (streaming mode) before the GNSS restart, so
    // the CFG write is not racing the receiver coming back up.
    // Module will continuously output NAV-PVT at the configured measurement rate.
    // pvtCallback is invoked from checkCallbacks() when new data arrives.
    if (!gnss_.setAutoPVTcallbackPtr(&pvtCallback)) {
        LOG_PRINTLN("GNSSDriver: setAutoPVTcallbackPtr failed");
        return false;
    }

    gnss_.softwareResetGNSSOnly(); // Restart the GNSS to apply the L5 health override (no ACK is sent)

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
    // Waits with vTaskDelay so lower-priority tasks (the LTE connect) run
    // meanwhile; Arduino delay() busy-waits. That needs a running scheduler.
    configASSERT(xTaskGetSchedulerState() == taskSCHEDULER_RUNNING);
    const unsigned long start = millis();
    unsigned long lastLog = start;
    while (millis() - start < timeoutMs) {
        update();

        GNSSTime t = getTime();
        GNSSData d = getData();

        if (t.valid && d.fixOk && d.siv >= config_.minSIV) {
            LOG_PRINTF("GNSSDriver: fix acquired after %lu ms. PVT rx: %lu, fixType: %u, SIV: %u, fixOk: %d\n",
                       millis() - start, (unsigned long)pvtCount_, (unsigned)fixType_, d.siv, (int)d.fixOk);
            return true;
        }

        if (millis() - lastLog >= config_.pollIntervalMs) {
            LOG_PRINTF("GNSSDriver: waiting for time... PVT rx: %lu, fixType: %u, SIV: %u, timeValid: %d\n",
                       (unsigned long)pvtCount_, (unsigned)fixType_, d.siv, (int)t.valid);
            lastLog = millis();
        }
        vTaskDelay(pdMS_TO_TICKS(UART_DRAIN_INTERVAL_MS));
    }
    return false;
}