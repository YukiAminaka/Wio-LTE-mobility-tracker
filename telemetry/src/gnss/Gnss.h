#pragma once
#include <cstdint>

struct GNSSData {
    int32_t lat_e7;   // Latitude  [deg * 1e7] (raw UBX value, no rounding)
    int32_t lon_e7;   // Longitude [deg * 1e7] (raw UBX value, no rounding)
    long altitude;    // mm
    uint8_t siv;      // Satellites used in the nav solution (NAV-PVT numSV); 0 until the first fix, not "in view"
    int32_t speed;   // ground speed, mm/s
    int32_t headMot; // heading of motion [deg * 1e-5], 0..360 deg; noisy at low speed
    // NAV-PVT's own verdict on the fix (flags.bits.gnssFixOK). siv alone is not
    // it: satellites can be in view without a usable fix, and a reader that
    // trusts speed has to know when speed means nothing.
    bool fixOk;
    // millis() when this NAV-PVT arrived. fixOk is the receiver's verdict at
    // that moment; if the UART stops, fixOk stays true, so readers must also
    // check this to tell a live fix from the last one received.
    uint32_t rxMillis;
};

struct GNSSTime {
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint16_t millisecond;  // 0-999, from UBX NAV-PVT nano field
    // validDate && validTime && fullyResolved. validTime alone can be set
    // while the receiver still has whole-second uncertainty (seen at startup
    // with tAcc = 0xFFFFFFFF), so the time base must not be anchored on it.
    bool valid;
    // millis() when this NAV-PVT was handed to us. The UTC fields above are the
    // epoch the receiver solved for, which is already in the past by the time we
    // read them; pairing them with this instead of a later millis() keeps the
    // UART transfer and our own polling delay out of the time base.
    uint32_t rxMillis;
};

class GNSSDriver {
public:
    /// Upper bound on the gap between update() calls. At 38400 baud the 64-byte
    /// UART RX buffer fills in ~17 ms, so anything that drives update() (the
    /// GNSS task, waitForValidTime) has to come back well inside that.
    static constexpr unsigned long UART_DRAIN_INTERVAL_MS = 5;

    struct Config {
        uint32_t baudRate = 38400;
        // NEO-F10N: max 20 Hz only with a single GNSS; with the default
        // multi-GNSS (+ L5) set 10 Hz is the safe rate. The cloud send rate is
        // 10 Hz as well, so nothing is lost.
        uint16_t measurementRateMs = 100;  // 10Hz
        bool enableL5 = true;
        int maxRetries = 30;
        uint8_t minSIV = 4;
        unsigned long retryDelayMs = 1000;
        unsigned long pollIntervalMs = 500;
    };

    bool begin(const Config& config);

    /// Call in GNSS task loop to parse incoming UART data and dispatch callbacks
    void update();

    /// Thread-safe read of latest GNSS position data
    GNSSData getData() const;

    /// Thread-safe read of latest GNSS time
    GNSSTime getTime() const;

    /// Wait for valid GNSS time with timeout (blocking). Call from a task only
    /// (after vTaskStartScheduler): it waits with vTaskDelay so lower-priority
    /// tasks keep running meanwhile.
    bool waitForValidTime(unsigned long timeoutMs = 300000);

    /// Diagnostics: bytes read from the GNSS UART and NAV-PVT frames parsed
    /// since boot. Both wrap; take differences.
    uint32_t rxByteCount() const;
    uint32_t pvtCount() const;

private:
    Config config_ = {};    
};