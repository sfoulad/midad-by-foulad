#include "OtaTestFault.h"

#if MIDAD_TEST_HOOKS

#include <Arduino.h>
#include <Logging.h>
#include <WiFi.h>
#include <esp_attr.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ota_test_fault {
namespace {

// Survives the software restart the OTA flow takes before installing
// (silentRestartToOtaInstall), so a fault armed on the update screen reaches the
// install. Power-on leaves it random; the magic rejects that.
constexpr uint32_t MAGIC = 0x4F544146;  // "OTAF"
struct Armed {
  uint32_t magic;
  uint8_t holdStage;
  int8_t dropPercent;  // -1 = no drop
};
RTC_NOINIT_ATTR Armed armed;

// This install's fault, taken from `armed` by beginInstall().
Stage hold = Stage::None;
int dropAt = -1;
bool dropped = false;

[[noreturn]] void park(const Stage stage) {
  logSerial.printf("OTAFAULT: holding at P%u -- reset the chip now\n", static_cast<unsigned>(stage));
  logSerial.flush();
  for (;;) {
    delay(1000);
    logSerial.printf("OTAFAULT: still holding at P%u\n", static_cast<unsigned>(stage));
  }
}

void dropWifi(const int percent) {
  dropped = true;
  logSerial.printf("OTAFAULT: dropping WiFi at %d%%\n", percent);
  WiFi.disconnect(true);
}

}  // namespace

bool arm(const char* spec) {
  if (strcmp(spec, "CLEAR") == 0) {
    armed.magic = 0;
    return true;
  }
  if (strncmp(spec, "HOLD P", 6) == 0 && spec[6] >= '1' && spec[6] <= '5' && spec[7] == '\0') {
    armed = Armed{MAGIC, static_cast<uint8_t>(spec[6] - '0'), -1};
    return true;
  }
  if (strncmp(spec, "DROP ", 5) == 0) {
    char* end = nullptr;
    const long pct = strtol(spec + 5, &end, 10);
    if (end == spec + 5 || *end != '\0' || pct < 0 || pct > 99) return false;
    armed = Armed{MAGIC, 0, static_cast<int8_t>(pct)};
    return true;
  }
  return false;
}

void beginInstall() {
  hold = Stage::None;
  dropAt = -1;
  dropped = false;
  if (armed.magic == MAGIC && armed.holdStage <= 5) {
    hold = static_cast<Stage>(armed.holdStage);
    dropAt = armed.dropPercent;
  }
  armed.magic = 0;  // one-shot
  if (hold != Stage::None || dropAt >= 0) {
    logSerial.printf("OTAFAULT: armed hold=P%u drop=%d\n", static_cast<unsigned>(hold), dropAt);
  }
}

void atStage(const Stage stage) {
  logSerial.printf("OTAFAULT: reached P%u\n", static_cast<unsigned>(stage));
  if (stage == Stage::P1 && dropAt == 0 && !dropped) dropWifi(0);
  if (stage == hold) park(stage);
}

void onProgress(const int percent) {
  if (hold == Stage::P2 && percent >= 50) park(Stage::P2);
  if (dropAt > 0 && !dropped && percent >= dropAt) dropWifi(percent);
}

}  // namespace ota_test_fault

#endif
