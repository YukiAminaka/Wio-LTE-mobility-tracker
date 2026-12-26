#pragma once
#include <cstdint>
#include "../gnss/Gnss.h"

// Wall-clock time for the whole firmware, built from millis() and anchored to
// GNSS UTC.
//
//   epochMs = baseEpochMs + (millis() - baseMillis)
//
// millis() is monotonic and fine-grained, so every sample gets its own time,
// while GNSS supplies the absolute offset and periodically corrects the drift
// of millis() (measured at ~0.1 % slow on this board, hence a short re-sync
// interval in telemetry.ino). No RTC is involved:
// setup() refuses to start without GNSS time, and if GNSS drops out later,
// counting millis() from the last anchor is as good as an RTC would be.
//
// Thread-safe: syncFromGnss() is called from the GNSS task, the readers from any
// task. Not ISR-safe.
namespace TimeSync {

    /// Re-anchor the time base on one NAV-PVT epoch. Uses t.rxMillis, the
    /// moment the PVT arrived, rather than the time of this call.
    /// @param correctionMs  if non-null and a base already existed, receives how
    ///                      far the base moved (new - predicted) in ms: the drift
    ///                      accumulated since the last sync.
    /// @return false if t is not valid (base left unchanged).
    bool syncFromGnss(const GNSSTime& t, int32_t* correctionMs = nullptr);

    /// True once syncFromGnss() has succeeded at least once.
    bool isSynced();

    /// Current UTC time in ms since the Unix epoch, or 0 if never synced.
    uint64_t nowEpochMs();

    /// Convert a millis() value captured earlier (e.g. right after a sensor
    /// read) to UTC epoch ms. Valid for timestamps within ~24 days of the last
    /// sync, which periodic re-sync keeps true. 0 if never synced.
    uint64_t toEpochMs(uint32_t millisValue);

    /// UTC calendar date/time to seconds since 1970-01-01T00:00:00Z.
    /// Pure arithmetic, independent of the TZ setting (unlike mktime).
    int64_t utcToEpoch(int y, int m, int d, int h, int min, int sec);
}
