#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cassert>
#include <memory>
#include <string>
#include <vector>

#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "settings/SettingsSection.h"
#include "util/ScreenshotInfo.h"

class Activity;    // forward declaration
class RenderLock;  // forward declaration

// FILE_TRANSFER and CHECK_UPDATE are kept for source compatibility with any saved/serialized
// state, but Home no longer renders or navigates to them directly (both live under Settings ->
// System); see HomeActivity's menuItemToIndex/indexToMenuItem.
enum class HomeMenuItem {
  NONE,
  FILE_BROWSER,
  RECENTS,
  FOULAD_EBOOKS,
  // Upstream CrossPoint's name for the same destination -- Midad renamed the
  // catalog browser to Foulad eBooks. Alias keeps byte-identical upstream files
  // (OpdsServerListActivity) compiling and every value below its number.
  OPDS_BROWSER = FOULAD_EBOOKS,
  FILE_TRANSFER,
  SETTINGS_MENU,
  CHECK_UPDATE,
  STATS,
  APPS,
  // Appended rather than slotted in at upstream's position: the values above are
  // relied on by saved state, so none of them may shift.
  LIBRARY
};

/**
 * ActivityManager
 *
 * This mirrors the same concept of Activity in Android, where an activity represents a single screen of the UI. The
 * manager is responsible for launching activities, and ensuring that only one activity is active at a time.
 *
 * It also provides a stack mechanism to allow activities to launch sub-activities and get back the results when the
 * sub-activity is done. For example, the WebServer activity can launch a WifiSelect activity to let the user choose a
 * wifi network, and get back the selected network when the user is done.
 *
 * Main differences from Android's ActivityManager:
 * - No onPause/onResume, since we don't have a concept of background activities
 * - onActivityResult is implemented via a callback instead of a separate method, for simplicity
 */
class ActivityManager {
  friend class RenderLock;

 protected:
  GfxRenderer& renderer;
  MappedInputManager& mappedInput;
  std::vector<std::unique_ptr<Activity>> stackActivities;
  std::unique_ptr<Activity> currentActivity;

  void exitActivity(const RenderLock& lock);

  // Frees NimBLE's resident heap before a newly-constructed activity's onEnter()
  // runs, but only when BLE is actually active -- called from both places a fresh
  // activity's onEnter() is invoked (loop()'s pendingActivity path and
  // replaceActivity()'s no-current-activity path), so neither can bypass it. Not
  // needed when returning to an already-stacked activity (Pop), since that doesn't
  // call onEnter().
  void prepareForActivityEnter();

  // Pending activity to be launched on next loop iteration
  std::unique_ptr<Activity> pendingActivity;
  enum class PendingAction { None, Push, Pop, Replace, ReplaceForSleep };
  PendingAction pendingAction = PendingAction::None;

  // Task to render and display the activity
  TaskHandle_t renderTaskHandle = nullptr;
  static void renderTaskTrampoline(void* param);
  [[noreturn]] virtual void renderTaskLoop();

  // Set by requestUpdateAndWait(); read and cleared by the render task after render completes.
  // Note: only one waiting task is supported at a time
  TaskHandle_t waitingTaskHandle = nullptr;

  // Mutex to protect rendering operations from race conditions
  // Must only be used via RenderLock
  SemaphoreHandle_t renderingMutex = nullptr;

  // Whether to trigger a render after the current loop()
  // This variable must only be set by the main loop, to avoid race conditions
  std::atomic<bool> requestedUpdate{false};

  // Buttons that transitioned not-pressed -> pressed at any point during the most recent
  // requestUpdateAndWait() call -- see that method's own comment for why this exists.
  // Deliberately NOT surfaced through MappedInputManager::wasPressed()/wasAnyPressed(): those
  // are read non-destructively in several places today (e.g. EpubReaderActivity's per-iteration
  // "did anything happen" probe, SnakeActivity's own diagnostic logging) specifically so a later
  // real handler in the same loop() call can still see the same press. Folding this into that
  // same sticky state would make those non-destructive reads silently consume it before the
  // caller who actually wants it -- reproducing this exact bug via the fix meant to catch it.
  // This is a separate, opt-in, additive bitmask: nothing reads it unless it explicitly calls
  // consumePressesDuringLastWait(), so it can't interfere with anything existing.
  uint8_t pressesDuringLastWait = 0;
  [[nodiscard]] uint8_t sampleButtonLevel() const;
  // Counts screen changes, so the Bluetooth page turner can tell one visit of a book from the next.
  // Written by the main loop under RenderLock; the render task captures it under that lock.
  uint32_t screenVisit = 0;
  // The screen visit whose frame the render task painted last.
  std::atomic<uint32_t> paintedVisit{0};

 public:
  static constexpr uint8_t WAIT_BIT_LEFT = 1 << 0;
  static constexpr uint8_t WAIT_BIT_RIGHT = 1 << 1;
  static constexpr uint8_t WAIT_BIT_UP = 1 << 2;
  static constexpr uint8_t WAIT_BIT_DOWN = 1 << 3;
  static constexpr uint8_t WAIT_BIT_BACK = 1 << 4;
  static constexpr uint8_t WAIT_BIT_CONFIRM = 1 << 5;

  // Returns (and clears) which of Left/Right/Up/Down/Back/Confirm were newly pressed at any
  // point during the most recent requestUpdateAndWait() call. See that method's own comment:
  // while blocked there, gpio.update()'s own internal edge state can be wiped by this
  // function's repeated polling before the caller's normal wasPressed()/onPress() check ever
  // runs (confirmed on-device: a press-and-release entirely inside a slow render wait vanished
  // with no trace -- "buttons do nothing but the game keeps moving"). Callers that need to stay
  // responsive across a blocking wait (e.g. Snake's per-step render wait) should check this in
  // addition to their normal button handling.
  uint8_t consumePressesDuringLastWait() {
    const uint8_t result = pressesDuringLastWait;
    pressesDuringLastWait = 0;
    return result;
  }

  explicit ActivityManager(GfxRenderer& renderer, MappedInputManager& mappedInput);
  ~ActivityManager();

  void begin();
  void loop();

  // Will replace currentActivity and drop all activities on stack
  void replaceActivity(std::unique_ptr<Activity>&& newActivity);

  // goTo... functions are convenient wrapper for replaceActivity()
  void goToFileTransfer();
  void goToPairing();
  void goToBluetooth();
  void goToJoinNetwork();  // File Transfer straight into Join Network (post heap-defrag reboot)
  void goToUsbDrive();
  // openSection jumps straight into one group (End = the section list).
  void goToSettings(SettingsSection openSection = SettingsSection::End);
  void goToFileBrowser(std::string path = {});
  void goToRecentBooks();
  void goToApps();
  void goToLibrary();
  void goToBrowser();
  void goToFouladEbooks();
  // Apps -> News: the OPDS browser rooted at the account's feed subscriptions.
  // Entered only by silentRestartToLogout(), so the sign-out handshake gets a
  // fresh heap. Owns credential lookup and clearing, since there is no parent
  // activity to hand the result back to.
  void goToLogout();
  void goToGym();
  void goToDictionary();
  void goToPlugins(bool showOpds);
  void goToReader(std::string path, bool allowFastInitialRefresh = false);
  void goToSleep(bool fromTimeout = false);
  void goToBoot();
  void goToFullScreenMessage(std::string message, EpdFontFamily::Style style = EpdFontFamily::REGULAR);
  void goToCrashReport();
  void goHome(HomeMenuItem initialMenuItem = HomeMenuItem::NONE, bool cleanInitialRefresh = false);

  // This will move current activity to stack instead of deleting it
  void pushActivity(std::unique_ptr<Activity>&& activity);

  // Remove the currentActivity, returning the last one on stack
  // Note: if popActivity() on last activity on the stack, we will goHome()
  void popActivity();

  bool preventAutoSleep() const;
  bool requiresExclusiveStorageLoop() const;
  const char* currentActivityDebugName() const;
  // Name passed to the Activity constructor ("Home", "FileBrowser", ...).
  const char* currentActivityName() const;
  bool isReaderActivity() const;
  // Bluetooth page turner (lib/BlePageTurner): the book in front, whether it has painted a page, and
  // a page or chapter turn from a remote. False when no book in front took the turn.
  bool isForegroundReader() const;
  bool isRemoteReaderContext() const;
  bool remoteClick(RemoteButton button);
  // Home is in front and has painted a frame of its own (not one left from the screen before).
  bool isForegroundHomeShown() const;
  uint32_t visit() const { return screenVisit; }
  bool remoteTurn(bool forward, bool chapter);
  // A remote button mapped to the reader menu (true) or to a new clipping (false).
  bool remoteShortcut(bool readerMenu);
  bool handleForcedRefresh();
  bool skipLoopDelay() const;
  ScreenshotInfo getScreenshotInfo() const;
  void prepareForSleep();

  // If immediate is true, the update will be triggered immediately.
  // Otherwise, it will be deferred until the end of the current loop iteration.
  void requestUpdate(bool immediate = false);

  // Trigger a render and block until it completes.
  // Must NOT be called from the render task or while holding a RenderLock.
  void requestUpdateAndWait();
};

extern ActivityManager activityManager;  // singleton, to be defined in main.cpp
