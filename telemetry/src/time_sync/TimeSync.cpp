#include "TimeSync.h"
#include <Arduino.h>
#include <STM32FreeRTOS.h>

// Shared state. baseEpochMs_ is 64-bit, which Cortex-M4 cannot read or write in
// one instruction, so every access goes through a critical section.
static uint64_t baseEpochMs_ = 0;
static uint32_t baseMillis_  = 0;
static bool     synced_      = false;

int64_t TimeSync::utcToEpoch(int y, int m, int d, int h, int min, int sec) {
    // Howard Hinnant's days_from_civil.
    if (m <= 2) { y--; m += 12; }
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (unsigned)(m - 3) + 2u) / 5u + (unsigned)d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    const int64_t days = (int64_t)era * 146097 + (int64_t)doe - 719468;
    return days * 86400 + (int64_t)h * 3600 + (int64_t)min * 60 + sec;
}

// Signed so a millis value captured just before a re-sync (slightly older than
// the new base) still converts correctly instead of wrapping to +49 days.
static uint64_t project(uint64_t baseEpoch, uint32_t baseMillis, uint32_t ms) {
    const int32_t delta = (int32_t)(ms - baseMillis);
    return (uint64_t)((int64_t)baseEpoch + delta);
}

bool TimeSync::syncFromGnss(const GNSSTime& t, int32_t* correctionMs) {
    if (!t.valid) {
        return false;
    }

    const uint64_t newEpoch =
        (uint64_t)utcToEpoch(t.year, t.month, t.day, t.hour, t.minute, t.second) * 1000
        + t.millisecond;

    bool hadBase;
    uint64_t predicted = 0;
    taskENTER_CRITICAL();
    hadBase = synced_;
    if (hadBase) {
        predicted = project(baseEpochMs_, baseMillis_, t.rxMillis);
    }
    baseEpochMs_ = newEpoch;
    baseMillis_  = t.rxMillis;
    synced_      = true;
    taskEXIT_CRITICAL();

    if (correctionMs != nullptr && hadBase) {
        *correctionMs = (int32_t)((int64_t)newEpoch - (int64_t)predicted);
    }
    return true;
}

bool TimeSync::isSynced() {
    bool s;
    taskENTER_CRITICAL();
    s = synced_;
    taskEXIT_CRITICAL();
    return s;
}

uint64_t TimeSync::toEpochMs(uint32_t millisValue) {
    uint64_t epoch;
    uint32_t base;
    bool s;
    taskENTER_CRITICAL();
    epoch = baseEpochMs_;
    base  = baseMillis_;
    s     = synced_;
    taskEXIT_CRITICAL();
    return s ? project(epoch, base, millisValue) : 0;
}

uint64_t TimeSync::nowEpochMs() {
    return toEpochMs(millis());
}
