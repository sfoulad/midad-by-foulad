#pragma once

#include <Arduino.h>
#include <Rtc.h>

class HalClock;
extern HalClock halClock;  // Singleton

class HalClock {
  bool _available = false;
  mutable Rtc _sdkRtc;
  // The RTC keeps UTC; local time comes from newlib's localtime_r under the
  // POSIX TZ rule set via setTimezone(), so zones with DST are correct
  // year-round. Cached as a UTC epoch to keep the RTC bus quiet.
  mutable time_t _cachedUtc = 0;
  mutable bool _hasCachedTime = false;
  mutable unsigned long _lastPollMs = 0;

  static constexpr unsigned long CLOCK_POLL_MS = 10000;  // 10 seconds

 public:
  // Call after BoardConfig has selected the active device.
  void begin();

  // True if an RTC is present on this device
  bool isAvailable() const { return _available; }

  // Set the POSIX TZ rule (e.g. "CET-1CEST,M3.5.0,M10.5.0/3") applied to every
  // read. nullptr/empty falls back to UTC. Drops the read cache so the change
  // shows immediately.
  void setTimezone(const char* posixTz);

  // Current wall-clock time in the configured timezone.
  // Returns false if RTC is not available.
  bool localTime(struct tm& out) const;

  // Get current local hour (0-23) and minute (0-59).
  // Returns false if RTC is not available.
  bool getTime(uint8_t& hour, uint8_t& minute) const;

  // Format the local time into a caller-provided buffer.
  // 24h mode produces "HH:MM" (needs >=6 bytes); 12h mode produces "H:MM AM"/"HH:MM PM" (needs >=9 bytes).
  // Returns false if RTC is not available.
  bool formatTime(char* buf, size_t bufSize, bool use12Hour = false) const;

  // Sync the RTC from an NTP server. Requires WiFi to be connected.
  // Blocks for up to ~5s while waiting for SNTP response.
  // Returns true if the RTC was successfully updated.
  //
  // Debouncing (skip if already synced once) is enforced by the caller, not here,
  // so the HAL stays free of any app-layer settings dependency.
  bool syncFromNTP();

  // True if the system clock (time(nullptr)) looks like a real calendar date rather
  // than the ESP-IDF post-boot default (epoch 0 / Jan 1 1970). Device-independent --
  // works whether or not a DS3231 is present.
  static bool isSystemTimeValid();

  // Sets the system clock via SNTP, independent of any RTC hardware. Blocks for up
  // to ~5s while waiting for SNTP response. Requires WiFi to be connected.
  // Needed because neither the DS3231 (hour/minute only, no calendar date) nor X4
  // (no RTC at all) can preserve the date across a reboot -- without re-syncing,
  // mbedTLS certificate validation silently fails on every HTTPS request (OPDS,
  // OTA checks, font downloads) until something calls this. Safe/cheap to call
  // whenever isSystemTimeValid() is false; a no-op if WiFi isn't connected yet.
  static bool quickSyncSystemTime();

  // Non-blocking half of quickSyncSystemTime(): starts the SNTP client and returns at
  // once, so a caller that has nothing to do with the clock (WifiSelectionActivity, which
  // only needs it valid before its *consumers* make HTTPS requests) can poll
  // isSystemTimeSyncComplete() from its own loop instead of sitting in a 5s delay chain.
  // Returns false if WiFi isn't connected.
  static bool beginSystemTimeSync();

  // Whether the SNTP client started by beginSystemTimeSync() has landed a response.
  static bool isSystemTimeSyncComplete();

  // Stops the SNTP client in place, if running. A no-op otherwise. Used when tearing
  // down the network stack without a full chip reset (touch devices skip the reset
  // to keep externally powered peripherals from cycling) -- see
  // finishWifiSessionWithoutRestart() in main.cpp.
  static void stopSntp();

 private:
  // Stores the full UTC date: localTime() derives DST from it.
  bool writeUtcToRtc(const struct tm& utc);
};
