#include "TestHooks.h"

#if MIDAD_TEST_HOOKS

#include <Arduino.h>
#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <InputManager.h>
#include <Logging.h>
#include <esp_ota_ops.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "Memory.h"
#include "QuranBook.h"
#include "activities/ActivityManager.h"
#include "activities/apps/GymActivity.h"
#include "activities/apps/StopwatchActivity.h"
#include "activities/apps/TasbihActivity.h"
#include "activities/games/GamesMenuActivity.h"
#include "activities/settings/OtaUpdateActivity.h"
#include "activities/settings/SdFirmwareUpdateActivity.h"
#include "activities/stats/StatsActivity.h"
#include "network/OtaTestFault.h"

extern GfxRenderer renderer;
extern ActivityManager activityManager;
extern MappedInputManager mappedInputManager;

namespace testhooks {
namespace {

constexpr uint8_t BUTTON_COUNT = 7;  // InputManager::BTN_BACK .. BTN_POWER
constexpr unsigned long MIN_PRESS_MS = 20;
constexpr unsigned long MAX_PRESS_MS = 10000;
constexpr const char* BUTTON_NAMES[BUTTON_COUNT] = {"BACK", "CONFIRM", "LEFT", "RIGHT", "UP", "DOWN", "POWER"};

// millis() at which each injected button releases; 0 = not held. Written by
// handleCommand() and read by the hook, both on the main loop task.
unsigned long releaseAt[BUTTON_COUNT] = {};

bool awake = false;

// One synthetic finger: moves linearly from (x0,y0) to (x1,y1) over
// [startMs, endMs], then reports "no finger" for RELEASE_FRAMES frames so the
// release edge is processed, then hands the controller back.
struct TouchScript {
  bool active = false;
  unsigned long startMs = 0;
  unsigned long endMs = 0;
  uint16_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
  uint8_t releaseFrames = 0;
};
TouchScript touchScript;
constexpr uint8_t RELEASE_FRAMES = 3;
constexpr unsigned long MIN_TOUCH_MS = 30;
constexpr unsigned long MAX_TOUCH_MS = 5000;

int8_t injectedTouch(uint16_t& x, uint16_t& y) {
  if (!touchScript.active) return -1;
  const unsigned long now = millis();
  if (static_cast<long>(touchScript.endMs - now) > 0) {
    const unsigned long span = touchScript.endMs - touchScript.startMs;
    const float t = span ? static_cast<float>(now - touchScript.startMs) / static_cast<float>(span) : 1.0f;
    x = static_cast<uint16_t>(touchScript.x0 + (static_cast<float>(touchScript.x1) - touchScript.x0) * t);
    y = static_cast<uint16_t>(touchScript.y0 + (static_cast<float>(touchScript.y1) - touchScript.y0) * t);
    return 1;
  }
  if (touchScript.releaseFrames > 0) {
    touchScript.releaseFrames--;
    return 0;
  }
  touchScript.active = false;
  return -1;
}

// Inverse of GfxRenderer::tapToLogical: a logical (screen) point to the touch
// controller's calibrated native frame.
void logicalToTouch(const int lx, const int ly, uint16_t& tx, uint16_t& ty) {
  const int pw = display.getDisplayWidth();
  const int ph = display.getDisplayHeight();
  int phyX = lx;
  int phyY = ly;
  switch (renderer.getOrientation()) {
    case GfxRenderer::Portrait:
      phyY = ph - 1 - lx;
      phyX = ly;
      break;
    case GfxRenderer::PortraitInverted:
      phyY = lx;
      phyX = pw - 1 - ly;
      break;
    case GfxRenderer::LandscapeClockwise:
      phyX = pw - 1 - lx;
      phyY = ph - 1 - ly;
      break;
    default:
      break;
  }
  const auto& t = BoardConfig::ACTIVE.touch;
  const float spanX = static_cast<float>(t.rawMaxX - t.rawMinX);
  const float spanY = static_cast<float>(t.rawMaxY - t.rawMinY);
  tx = static_cast<uint16_t>((static_cast<float>(phyX) + 0.5f) / pw * spanX);
  ty = static_cast<uint16_t>((static_cast<float>(phyY) + 0.5f) / ph * spanY);
}

// TAP x y [ms] and SWIPE x0 y0 x1 y1 [ms], in screen coordinates.
bool handleTouch(const char* args, const bool swipe) {
  if (!mappedInputManager.hasTouch()) {
    logSerial.printf("TOUCH: no touch on this board\n");
    return true;
  }
  long v[5] = {0, 0, 0, 0, 0};
  int n = 0;
  const char* p = args;
  char* endp = nullptr;
  while (n < 5) {
    const long value = strtol(p, &endp, 10);
    if (endp == p) break;
    v[n++] = value;
    p = endp;
  }
  const int needed = swipe ? 4 : 2;
  if (n < needed) {
    logSerial.printf("TOUCH: bad args\n");
    return true;
  }
  unsigned long ms = static_cast<unsigned long>(n > needed ? v[needed] : (swipe ? 300 : 80));
  if (ms < MIN_TOUCH_MS) ms = MIN_TOUCH_MS;
  if (ms > MAX_TOUCH_MS) ms = MAX_TOUCH_MS;
  TouchScript script;
  logicalToTouch(static_cast<int>(v[0]), static_cast<int>(v[1]), script.x0, script.y0);
  if (swipe) {
    logicalToTouch(static_cast<int>(v[2]), static_cast<int>(v[3]), script.x1, script.y1);
  } else {
    script.x1 = script.x0;
    script.y1 = script.y0;
  }
  script.startMs = millis();
  script.endMs = script.startMs + ms;
  script.releaseFrames = RELEASE_FRAMES;
  script.active = true;
  touchScript = script;
  logSerial.printf("TOUCH: %s %ldms\n", swipe ? "swipe" : "tap", static_cast<long>(ms));
  return true;
}

// Reader orientation (SETTINGS.orientation, 0..3); takes effect on the next book open.
bool handleOrient(const char* arg) {
  const long value = strtol(arg, nullptr, 10);
  if (value < 0 || value > 3) {
    logSerial.printf("ORIENT: 0..3\n");
    return true;
  }
  SETTINGS.orientation = static_cast<uint8_t>(value);
  SETTINGS.saveToFile();
  logSerial.printf("ORIENT: %ld\n", value);
  return true;
}

// ORed into the raw button state by InputManager::update(), so an injected
// press is debounced, timed and long-pressed exactly like a physical one.
uint8_t injectedButtons() {
  const unsigned long now = millis();
  uint8_t mask = 0;
  for (uint8_t i = 0; i < BUTTON_COUNT; i++) {
    if (releaseAt[i] == 0) continue;
    if (static_cast<long>(releaseAt[i] - now) > 0) {
      mask |= static_cast<uint8_t>(1U << i);
    } else {
      releaseAt[i] = 0;
    }
  }
  return mask;
}

int buttonIndex(const char* name, const size_t len) {
  for (uint8_t i = 0; i < BUTTON_COUNT; i++) {
    if (strlen(BUTTON_NAMES[i]) == len && strncmp(BUTTON_NAMES[i], name, len) == 0) return i;
  }
  return -1;
}

bool handlePress(const char* args) {
  const char* space = strchr(args, ' ');
  const size_t nameLen = space ? static_cast<size_t>(space - args) : strlen(args);
  const int button = buttonIndex(args, nameLen);
  if (button < 0) {
    logSerial.printf("PRESS: unknown button\n");
    return true;
  }
  unsigned long ms = space ? strtoul(space + 1, nullptr, 10) : 80;
  if (ms < MIN_PRESS_MS) ms = MIN_PRESS_MS;
  if (ms > MAX_PRESS_MS) ms = MAX_PRESS_MS;
  releaseAt[button] = millis() + ms;
  if (releaseAt[button] == 0) releaseAt[button] = 1;  // 0 means idle
  logSerial.printf("PRESS: %s %lums\n", BUTTON_NAMES[button], ms);
  return true;
}

void printState() {
  const uint64_t mac = ESP.getEfuseMac();
  const esp_partition_t* running = esp_ota_get_running_partition();
  logSerial.printf(
      "STATE: activity=%s heap=%u maxAlloc=%u minHeap=%u w=%u h=%u sw=%d sh=%d touch=%d uptime=%lu "
      "mac=%02x:%02x:%02x:%02x:%02x:%02x ver=%s slot=%s\n",
      activityManager.currentActivityName(), static_cast<unsigned>(ESP.getFreeHeap()),
      static_cast<unsigned>(ESP.getMaxAllocHeap()), static_cast<unsigned>(ESP.getMinFreeHeap()),
      static_cast<unsigned>(display.getDisplayWidth()), static_cast<unsigned>(display.getDisplayHeight()),
      renderer.getScreenWidth(), renderer.getScreenHeight(), mappedInputManager.hasTouch() ? 1 : 0, millis(),
      static_cast<unsigned>(mac & 0xFF), static_cast<unsigned>((mac >> 8) & 0xFF),
      static_cast<unsigned>((mac >> 16) & 0xFF), static_cast<unsigned>((mac >> 24) & 0xFF),
      static_cast<unsigned>((mac >> 32) & 0xFF), static_cast<unsigned>((mac >> 40) & 0xFF), CROSSPOINT_VERSION,
      running ? running->label : "?");
}

// Opens a screen that is normally pushed from Apps or Home. With no parent on
// the stack, its Back pops straight to Home.
template <typename T, typename... Args>
void openStandalone(Args&&... args) {
  auto activity = makeUniqueNoThrow<T>(renderer, mappedInputManager, std::forward<Args>(args)...);
  if (!activity) {
    LOG_ERR("TEST", "OOM opening screen");
    return;
  }
  activityManager.replaceActivity(std::move(activity));
}

bool handleGoto(const char* screen) {
  if (strcmp(screen, "Home") == 0) {
    activityManager.goHome();
  } else if (strcmp(screen, "Apps") == 0) {
    activityManager.goToApps();
  } else if (strcmp(screen, "FileBrowser") == 0) {
    activityManager.goToFileBrowser("/");
  } else if (strcmp(screen, "Settings") == 0) {
    activityManager.goToSettings();
  } else if (strcmp(screen, "Library") == 0) {
    activityManager.goToLibrary();
  } else if (strcmp(screen, "RecentBooks") == 0) {
    activityManager.goToRecentBooks();
  } else if (strcmp(screen, "Dictionary") == 0) {
    activityManager.goToDictionary();
  } else if (strcmp(screen, "Plugins") == 0) {
    activityManager.goToPlugins(false);
  } else if (strcmp(screen, "Ebooks") == 0) {
    // Home's Library tile: the Midad account catalog, or sign-in if not paired.
    activityManager.goToFouladEbooks();
  } else if (strcmp(screen, "Quran") == 0) {
    // Same extraction the Apps tile does, without flipping the Quran toggle.
    if (!QuranBook::ensureExtracted()) {
      logSerial.printf("GOTO: Quran extraction failed\n");
      return true;
    }
    activityManager.goToReader(QuranBook::PATH);
  } else if (strcmp(screen, "Games") == 0) {
    openStandalone<GamesMenuActivity>();
  } else if (strcmp(screen, "Tasbih") == 0) {
    openStandalone<TasbihActivity>();
  } else if (strcmp(screen, "Stopwatch") == 0) {
    openStandalone<StopwatchActivity>();
  } else if (strcmp(screen, "Pomodoro") == 0) {
    openStandalone<StopwatchActivity>(StopwatchActivity::Mode::Pomodoro);
  } else if (strcmp(screen, "Gym") == 0) {
    openStandalone<GymActivity>();
  } else if (strcmp(screen, "Stats") == 0) {
    openStandalone<StatsActivity>();
  } else if (strcmp(screen, "FileTransfer") == 0) {
    activityManager.goToFileTransfer();
  } else if (strcmp(screen, "Update") == 0) {
    openStandalone<OtaUpdateActivity>();
  } else {
    logSerial.printf("GOTO: unknown screen %s\n", screen);
    return true;
  }
  logSerial.printf("GOTO: %s\n", screen);
  return true;
}

bool handleOpen(const char* path) {
  if (path[0] != '/' || !Storage.exists(path)) {
    logSerial.printf("OPEN: not found %s\n", path);
    return true;
  }
  activityManager.goToReader(path);
  logSerial.printf("OPEN: %s\n", path);
  return true;
}

// The SD install flow with the picker skipped: validation, confirmation (PRESS
// CONFIRM) and flashing are the real code paths.
bool handleFirmwareSd(const char* path) {
  if (path[0] != '/' || !Storage.exists(path)) {
    logSerial.printf("FWSD: not found %s\n", path);
    return true;
  }
  openStandalone<SdFirmwareUpdateActivity>(false, std::string(path));
  logSerial.printf("FWSD: %s\n", path);
  return true;
}

bool handleOtaFault(const char* spec) {
  logSerial.printf("OTAFAULT: %s %s\n", ota_test_fault::arm(spec) ? "armed" : "bad spec", spec);
  return true;
}

}  // namespace

void begin() {
  if (InputManager::hasButtonHook()) {
    // A board button hook (LilyGo T5S3 expander key) is already installed and
    // can't be chained; skip injection rather than break that button.
    LOG_ERR("TEST", "Button hook in use; PRESS disabled");
    return;
  }
  InputManager::setButtonHook(&injectedButtons);
  if (!InputManager::hasTouchHook()) InputManager::setTouchHook(&injectedTouch);
}

bool keepAwake() { return awake; }

bool handleCommand(const char* cmd) {
  if (strcmp(cmd, "AWAKE ON") == 0 || strcmp(cmd, "AWAKE OFF") == 0) {
    awake = cmd[7] == 'N';
    logSerial.printf("AWAKE: %s\n", awake ? "on" : "off");
    return true;
  }
  if (strcmp(cmd, "STATE") == 0) {
    printState();
    return true;
  }
  if (strncmp(cmd, "PRESS ", 6) == 0) return handlePress(cmd + 6);
  if (strncmp(cmd, "GOTO ", 5) == 0) return handleGoto(cmd + 5);
  if (strncmp(cmd, "OPEN ", 5) == 0) return handleOpen(cmd + 5);
  if (strncmp(cmd, "TAP ", 4) == 0) return handleTouch(cmd + 4, false);
  if (strncmp(cmd, "SWIPE ", 6) == 0) return handleTouch(cmd + 6, true);
  if (strncmp(cmd, "ORIENT ", 7) == 0) return handleOrient(cmd + 7);
  if (strncmp(cmd, "FWSD ", 5) == 0) return handleFirmwareSd(cmd + 5);
  if (strncmp(cmd, "OTAFAULT ", 9) == 0) return handleOtaFault(cmd + 9);
  return false;
}

}  // namespace testhooks

#endif
