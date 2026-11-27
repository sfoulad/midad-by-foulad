#include "TestHooks.h"

#if MIDAD_TEST_HOOKS

#include <Arduino.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <InputManager.h>
#include <Logging.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "MappedInputManager.h"
#include "Memory.h"
#include "QuranBook.h"
#include "activities/ActivityManager.h"
#include "activities/apps/GymActivity.h"
#include "activities/apps/StopwatchActivity.h"
#include "activities/apps/TasbihActivity.h"
#include "activities/games/GamesMenuActivity.h"
#include "activities/stats/StatsActivity.h"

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
  logSerial.printf(
      "STATE: activity=%s heap=%u maxAlloc=%u minHeap=%u w=%u h=%u sw=%d sh=%d touch=%d uptime=%lu "
      "mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
      activityManager.currentActivityName(), static_cast<unsigned>(ESP.getFreeHeap()),
      static_cast<unsigned>(ESP.getMaxAllocHeap()), static_cast<unsigned>(ESP.getMinFreeHeap()),
      static_cast<unsigned>(display.getDisplayWidth()), static_cast<unsigned>(display.getDisplayHeight()),
      renderer.getScreenWidth(), renderer.getScreenHeight(), mappedInputManager.hasTouch() ? 1 : 0, millis(),
      static_cast<unsigned>(mac & 0xFF), static_cast<unsigned>((mac >> 8) & 0xFF),
      static_cast<unsigned>((mac >> 16) & 0xFF), static_cast<unsigned>((mac >> 24) & 0xFF),
      static_cast<unsigned>((mac >> 32) & 0xFF), static_cast<unsigned>((mac >> 40) & 0xFF));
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

}  // namespace

void begin() {
  if (InputManager::hasButtonHook()) {
    // A board button hook (LilyGo T5S3 expander key) is already installed and
    // can't be chained; skip injection rather than break that button.
    LOG_ERR("TEST", "Button hook in use; PRESS disabled");
    return;
  }
  InputManager::setButtonHook(&injectedButtons);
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
  return false;
}

}  // namespace testhooks

#endif
