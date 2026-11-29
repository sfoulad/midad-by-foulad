#include "ActivityManager.h"

#include <BlePageTurner.h>
#include <BoardConfig.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HeapTrace.h>
#include <Memory.h>
#include <VectorFontSupport.h>

#include "SilentRestart.h"
#ifndef SIMULATOR
#include <BlePeripheralManager.h>
#endif

#include <algorithm>

#include "Activity.h"
#include "CrossPointSettings.h"
#include "FouladEbooksConfig.h"
#include "HapticFeedback.h"
#include "OpdsCoverCache.h"
#include "OpdsServerStore.h"
#include "SettingsList.h"
#include "apps/AppsActivity.h"
#include "apps/DictionaryActivity.h"
#include "apps/GymActivity.h"
#include "boot_sleep/BootActivity.h"
#include "boot_sleep/SleepActivity.h"
#include "browser/FouladLogoutActivity.h"
#include "browser/FouladQrLoginActivity.h"
#include "browser/OpdsBookBrowserActivity.h"
#include "components/HeaderBackTapTarget.h"
#include "home/CrashActivity.h"
#include "home/FileBrowserActivity.h"
#include "home/HomeActivity.h"
#include "home/RecentBooksActivity.h"
#include "library/LibraryListActivity.h"
#include "network/BluetoothActivity.h"
#include "network/CrossPointWebServerActivity.h"
#include "network/UsbDriveActivity.h"
#include "plugins/PluginCatalogActivity.h"
#include "reader/ReaderActivity.h"
#include "reader/RemoteTurnGate.h"
#include "settings/OpdsServerListActivity.h"
#include "settings/SettingsActivity.h"
#include "util/BmpViewerActivity.h"
#include "util/FrontlightPanelActivity.h"
#include "util/FullScreenMessageActivity.h"
#include "util/StackDiagLog.h"

static portMUX_TYPE activityManagerSpinlock = portMUX_INITIALIZER_UNLOCKED;

ActivityManager::ActivityManager(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : renderer(renderer), mappedInput(mappedInput), renderingMutex(xSemaphoreCreateMutex()) {
  assert(renderingMutex != nullptr && "Failed to create rendering mutex");
  stackActivities.reserve(10);
}

ActivityManager::~ActivityManager() { assert(false); /* should never be called */ }

void ActivityManager::begin() {
#if defined(configNUM_CORES) && configNUM_CORES > 1
  constexpr BaseType_t renderTaskCore = 1;
#else
  constexpr BaseType_t renderTaskCore = 0;
#endif
#if CROSSPOINT_VECTOR_FONTS
  // FreeType rasterization runs on this task, and the deepest observed chain
  // is a glyph fault DURING LAYOUT: expat + parser + line-layout frames
  // (~3.5KB on Xtensa) with the scan converter's FT_RENDER_POOL_SIZE (4KB)
  // stack-resident band pool on top — a measured ~8KB peak that trips the
  // canary on an 8KB stack. Vector-font boards all have PSRAM-class RAM.
  constexpr uint32_t renderTaskStackBytes = 16384;
#else
  constexpr uint32_t renderTaskStackBytes = 8192;
#endif
  xTaskCreatePinnedToCore(&renderTaskTrampoline, "ActivityManagerRender",
                          renderTaskStackBytes,  // Stack size
                          this,                  // Parameters
                          1,                     // Priority
                          &renderTaskHandle,     // Task handle
                          renderTaskCore  // Keep long renders/cover decodes off CPU 0's idle watchdog when available
  );
  assert(renderTaskHandle != nullptr && "Failed to create render task");
}

void ActivityManager::renderTaskTrampoline(void* param) {
  auto* self = static_cast<ActivityManager*>(param);
  self->renderTaskLoop();
}

void ActivityManager::renderTaskLoop() {
  while (true) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    // Acquire the lock before reading currentActivity to avoid a TOCTOU race
    // where the main task deletes the activity between the null-check and render().
    RenderLock lock;
    if (currentActivity) {
      HalPowerManager::Lock powerLock;  // Ensure we don't go into low-power mode while rendering
      // Night mode is a global output polarity applied to every activity.
      // The sleep screen forces normal polarity itself (SleepActivity).
      display.setInverted(SETTINGS.screenInverted != 0);
      const uint32_t renderingVisit = screenVisit;
      currentActivity->render(std::move(lock));
      paintedVisit.store(renderingVisit, std::memory_order_release);
    }

    // Same cadence/rationale as main.cpp's own main-task sample -- see StackDiagLog.h.
    {
      static unsigned long lastStackDiagLogMs = 0;
      const unsigned long nowMs = millis();
      if (nowMs - lastStackDiagLogMs >= 300000) {
        lastStackDiagLogMs = nowMs;
        StackDiagLog::append("render", uxTaskGetStackHighWaterMark(nullptr));
      }
    }

    // Notify any task blocked in requestUpdateAndWait() that the render is done.
    TaskHandle_t waiter = nullptr;
    taskENTER_CRITICAL(&activityManagerSpinlock);
    waiter = waitingTaskHandle;
    waitingTaskHandle = nullptr;
    taskEXIT_CRITICAL(&activityManagerSpinlock);
    if (waiter) {
      xTaskNotify(waiter, 1, eIncrement);
    }
  }
}

void ActivityManager::loop() {
  // Upstream gates the loop on consumeSuppressedRelease() here. This fork's
  // MappedInputManager has no suppressed-release register -- it suppresses the
  // post-long-press release per activity (ignoreNextConfirmRelease) instead --
  // so there is nothing to consume. Revisit if the input layers are unified.

  if (currentActivity && currentActivity->requiresExclusiveStorageLoop()) {
    currentActivity->loop();
    // An exclusive-storage activity must restart rather than navigate away:
    // processing a pending action here could re-enable filesystem users while
    // the USB host still owns the raw SD card.
    if (requestedUpdate.exchange(false) && renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
    return;
  }

  if (currentActivity) {
    if (!currentActivity->isHomeActivity() && mappedInput.wasHomeGesture()) {
      if (currentActivity->handleHomeGesture()) {
        return;
      }
      goHome();
      return;
    }

    // Tap-first control-center entry: a tap on the status-bar band of the
    // top-level tab screens opens it, mirroring the top-edge swipe (which some
    // panels' etched glass makes unreliable). The reader keeps its clean page
    // (no status bar there to tap). Touch boards only, like the swipe itself.
    bool statusBarTap = false;
    if (mappedInput.hasTouch() && (currentActivity->name == "Home" || currentActivity->name == "FileBrowser" ||
                                   currentActivity->name == "Settings" || currentActivity->name == "SettingsList" ||
                                   currentActivity->name == "NetworkModeSelection")) {
      int tx = 0;
      int ty = 0;
      // The header back button shares this band; its taps stay Back.
      statusBarTap = mappedInput.wasScreenTapped(tx, ty) && ty < 44 && !HeaderBackTapTarget::contains(tx, ty);
    }
    if (mappedInput.hasTouch() && currentActivity->name != "FrontlightPanel" &&
        (statusBarTap || mappedInput.wasLightPanelGesture())) {
      haptic_feedback::touchAction();
      auto panel = makeUniqueNoThrow<FrontlightPanelActivity>(renderer, mappedInput);
      if (!panel) {
        LOG_ERR("ACT", "OOM: FrontlightPanelActivity");
        return;
      }
      pushActivity(std::move(panel));
      return;
    }

    // Note: do not hold a lock here, the loop() method must be responsible for acquire one if needed
    currentActivity->loop();
  }

  while (pendingAction != PendingAction::None) {
    // The page turner's radio gives its heap back before the next screen allocates. Its teardown
    // can span loop passes and runs outside the render lock.
    if (pendingAction != PendingAction::ReplaceForSleep &&
        !bleturner::beforeScreenChange(0, pendingActivity && pendingActivity->isReaderActivity())) {
      return;
    }
    if (pendingAction == PendingAction::Pop) {
      RenderLock lock;

      if (!currentActivity) {
        // Should never happen in practice
        LOG_ERR("ACT", "Pop set but currentActivity is null; ignoring pop request");
        pendingAction = PendingAction::None;
        continue;
      }

      ++screenVisit;
      ActivityResult pendingResult = std::move(currentActivity->result);

      // Destroy the current activity
      exitActivity(lock);
      pendingAction = PendingAction::None;

      if (stackActivities.empty()) {
        LOG_DBG("ACT", "No more activities on stack, going home");
        lock.unlock();  // goHome may acquire its own lock
        goHome();
        continue;  // Will launch goHome immediately

      } else {
        currentActivity = std::move(stackActivities.back());
        stackActivities.pop_back();
        LOG_DBG("ACT", "Popped from activity stack, new size = %zu", stackActivities.size());
        // Handle result if necessary
        if (currentActivity->resultHandler) {
          LOG_DBG("ACT", "Handling result for popped activity");

          // Move it here to avoid the case where handler calling another startActivityForResult()
          auto handler = std::move(currentActivity->resultHandler);
          currentActivity->resultHandler = nullptr;
          lock.unlock();  // Handler may acquire its own lock
          handler(pendingResult);
        }

        // Request an update to ensure the popped activity gets re-rendered
        if (pendingAction == PendingAction::None) {
          requestUpdate();
        }

        // Handler may request another pending action, we will handle it in the next loop iteration
        continue;
      }

    } else if (pendingActivity) {
      // Current activity has requested a new activity to be launched
      const unsigned long switchStartMs = millis();
      RenderLock lock;

      if (pendingAction == PendingAction::Replace || pendingAction == PendingAction::ReplaceForSleep) {
        // Destroy the current activity
        exitActivity(lock);
        // Clear the stack
        while (!stackActivities.empty()) {
          stackActivities.back()->onExit();
          stackActivities.pop_back();
        }
      } else if (pendingAction == PendingAction::Push) {
        // Move current activity to stack
        stackActivities.push_back(std::move(currentActivity));
        // The parent's header back rect must not route taps on the pushed
        // screen (which may draw no header of its own).
        HeaderBackTapTarget::clear();
        LOG_DBG("ACT", "Pushed to activity stack, new size = %zu", stackActivities.size());
      }
      ++screenVisit;
      pendingAction = PendingAction::None;
      currentActivity = std::move(pendingActivity);

      lock.unlock();  // onEnter may acquire its own lock

      const unsigned long exitDoneMs = millis();
      prepareForActivityEnter();
      const unsigned long prepDoneMs = millis();
      currentActivity->onEnter();
      LOG_INF("ACT", "switch: exit %lums, prep %lums, enter %lums", exitDoneMs - switchStartMs, prepDoneMs - exitDoneMs,
              millis() - prepDoneMs);

      // onEnter may request another pending action, we will handle it in the next loop iteration
      continue;
    }
  }

  if (requestedUpdate.exchange(false)) {
    // Using direct notification to signal the render task to update
    // Increment counter so multiple rapid calls won't be lost
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  }
}

void ActivityManager::exitActivity(const RenderLock& lock) {
  // Note: lock must be held by the caller
  if (currentActivity) {
    currentActivity->onExit();
    currentActivity.reset();
  }
  // The outgoing screen's header back button must not eat taps on the next
  // screen; the next header draw re-records it.
  HeaderBackTapTarget::clear();
}

void ActivityManager::prepareForActivityEnter() {
#ifndef SIMULATOR
  // Free NimBLE's resident heap before the incoming activity allocates, but only if
  // BLE is actually running -- end() is cheap but not free (HalPowerManager lock,
  // NimBLE deinit sequence), so skip it entirely when there's nothing to tear down
  // (Off/PausedLowMemory). With BLE resident, a heavy onEnter() (Home's cover art
  // especially) could hit allocation failures before the main loop's poll() got a
  // chance to react -- poll() only runs after onEnter() returns. main.cpp's
  // bleAllowedNow logic restarts BLE on the new screen if its post-onEnter() heap
  // clears the pre-flight gate.
  if (BlePeripheral.isActive()) {
    BlePeripheral.end();
  }
#endif
}

void ActivityManager::replaceActivity(std::unique_ptr<Activity>&& newActivity) {
  mappedInput.resetHomeButtonInput();
  // Note: no lock here, this is usually called by loop() and we may run into deadlock
  if (currentActivity) {
    // Defer launch if we're currently in an activity, to avoid deleting the current activity
    // leading to the "delete this" problem
    pendingActivity = std::move(newActivity);
    pendingAction = PendingAction::Replace;
  } else {
    // No current activity, safe to launch immediately. Reachable e.g. after Pop
    // empties the activity stack and goHome() replaces straight into a fresh
    // HomeActivity -- same onEnter()-about-to-allocate concern as the loop() path.
    currentActivity = std::move(newActivity);
    prepareForActivityEnter();
    currentActivity->onEnter();
  }
}

void ActivityManager::goToFileTransfer() {
  replaceActivity(std::make_unique<CrossPointWebServerActivity>(renderer, mappedInput));
}

void ActivityManager::goToPairing() { replaceActivity(std::make_unique<FouladQrLoginActivity>(renderer, mappedInput)); }

void ActivityManager::goToBluetooth() { replaceActivity(std::make_unique<BluetoothActivity>(renderer, mappedInput)); }

// One Settings activity for every board. SettingsActivity carries the category
// landing grid itself (selectCategory/SettingsCategoryGridLayout), so touch
// boards need no second activity and no board-conditional dispatch here. The
// section argument (upstream's sectioned settings list) lands on that grid too.
void ActivityManager::goToSettings(const SettingsSection /*openSection*/) {
  replaceActivity(std::make_unique<SettingsActivity>(renderer, mappedInput));
}

void ActivityManager::goToJoinNetwork() {
  // Post heap-defrag reboot: enter the web-server activity straight in Join
  // Network mode (skips mode selection, does not reboot again).
  replaceActivity(std::make_unique<CrossPointWebServerActivity>(renderer, mappedInput, /*startInJoinNetwork=*/true));
}

void ActivityManager::goToUsbDrive() {
#if FREEINK_CAP_USB_MSC
  auto activity = makeUniqueNoThrow<UsbDriveActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: USB Drive activity");
    return;
  }
  replaceActivity(std::move(activity));
#else
  LOG_ERR("ACT", "USB Drive requested in a build without USB Drive capability");
#endif
}

void ActivityManager::goToGym() { replaceActivity(std::make_unique<GymActivity>(renderer, mappedInput)); }

void ActivityManager::goToDictionary() { replaceActivity(std::make_unique<DictionaryActivity>(renderer, mappedInput)); }

void ActivityManager::goToFileBrowser(std::string path) {
  replaceActivity(std::make_unique<FileBrowserActivity>(renderer, mappedInput, std::move(path)));
}

void ActivityManager::goToRecentBooks() {
  replaceActivity(std::make_unique<RecentBooksActivity>(renderer, mappedInput));
}

void ActivityManager::goToLibrary() {
  auto activity = makeUniqueNoThrow<LibraryListActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: library activity");
    return;
  }
  replaceActivity(std::move(activity));
}

void ActivityManager::goToApps() { replaceActivity(std::make_unique<AppsActivity>(renderer, mappedInput)); }

void ActivityManager::goToBrowser() {
  const auto& servers = OPDS_STORE.getServers();
  // Skip the server picker when there's only one server configured
  if (servers.size() == 1) {
    replaceActivity(std::make_unique<OpdsBookBrowserActivity>(renderer, mappedInput, servers[0]));
  } else {
    replaceActivity(std::make_unique<OpdsServerListActivity>(renderer, mappedInput, true));
  }
}

void ActivityManager::goToFouladEbooks() {
  const auto& servers = OPDS_STORE.getServers();
  const auto it = std::find_if(servers.begin(), servers.end(),
                               [](const OpdsServer& server) { return server.url == FOULAD_EBOOKS_URL; });
  if (it != servers.end()) {
    // Already set up on this device — skip straight to browsing.
    //
    // Clear the cover cache on every entry rather than requiring a manual Settings
    // action: a cover that downloaded successfully once is never re-validated against
    // the server afterward (ensureOpdsCoverCached's "already cached" fast path just
    // checks the BMP is well-formed, not that it's still current), so covers cached
    // from before a server-side URL/scheme change wouldn't otherwise self-heal even
    // after the underlying issue is fixed. Foulad eBooks specifically, not a
    // user-added OPDS server, since only this one has had server-side URL changes
    // during the beta.
    clearOpdsCoverCache();
    replaceActivity(std::make_unique<OpdsBookBrowserActivity>(renderer, mappedInput, *it));
    return;
  }
  // First time on this device — collect username/password before browsing.
  replaceActivity(std::make_unique<FouladQrLoginActivity>(renderer, mappedInput));
}

namespace {
// Runs when the top-level sign-out finishes. Clearing the stored credential is
// deliberately gated on the server having confirmed removal: the device must
// never believe it is signed out while the account still lists it.
void onLogoutFinished(const bool removed) {
  if (removed) {
    auto& servers = OPDS_STORE.getServers();
    for (size_t i = 0; i < servers.size(); i++) {
      if (servers[i].url == FOULAD_EBOOKS_URL) {
        OPDS_STORE.removeServer(i);
        break;
      }
    }
  }
  // Back where the user started the sign-out from -- via a restart, because
  // sign-out brings WiFi up and nothing after it needs the network. Navigating in
  // place left the radio initialised for the rest of the session, and the ~30KB it
  // holds puts Home under the 42,768 contiguous bytes its cover snapshot needs,
  // which turns every Home repaint into a full cover re-render (1,478 ms against
  // ~15). Same reason BluetoothActivity::onExit() restarts.
  silentRestartToSettings();  // does not return
}
}  // namespace

void ActivityManager::goToLogout() {
  std::string username;
  std::string password;
  for (const auto& server : OPDS_STORE.getServers()) {
    if (server.url == FOULAD_EBOOKS_URL) {
      username = server.username;
      password = server.password;
      break;
    }
  }
  if (username.empty() || password.empty()) {
    // Nothing to sign out of -- the entry was already removed, or never existed.
    goToSettings();
    return;
  }
  replaceActivity(std::make_unique<FouladLogoutActivity>(renderer, mappedInput, std::move(username),
                                                         std::move(password), &onLogoutFinished));
}

void ActivityManager::goToPlugins(bool showOpds) {
  replaceActivity(std::make_unique<PluginCatalogActivity>(renderer, mappedInput, showOpds, /*rootMode=*/true));
}

void ActivityManager::goToReader(std::string path, const bool allowFastInitialRefresh) {
  if (path.empty()) {
    goToFileBrowser("/");
    return;
  }

  if (FsHelpers::hasImageExtension(path)) {
    auto activity = makeUniqueNoThrow<BmpViewerActivity>(renderer, mappedInput, std::move(path));
    if (!activity) {
      LOG_ERR("ACT", "OOM: bitmap viewer activity");
      return;
    }
    replaceActivity(std::move(activity));
    return;
  }

  auto activity = ReaderActivity::create(renderer, mappedInput, std::move(path), allowFastInitialRefresh);
  if (activity) {
    replaceActivity(std::move(activity));
  }
}

void ActivityManager::goToSleep(bool fromTimeout) {
  replaceActivity(std::make_unique<SleepActivity>(renderer, mappedInput, fromTimeout));
  if (pendingAction == PendingAction::Replace) pendingAction = PendingAction::ReplaceForSleep;
  loop();  // Important: sleep screen must be rendered immediately, the caller will go to sleep right after this returns
}

void ActivityManager::goToBoot() { replaceActivity(std::make_unique<BootActivity>(renderer, mappedInput)); }

void ActivityManager::goToFullScreenMessage(std::string message, EpdFontFamily::Style style) {
  replaceActivity(std::make_unique<FullScreenMessageActivity>(renderer, mappedInput, std::move(message), style));
}

void ActivityManager::goHome(HomeMenuItem initialMenuItem, bool cleanInitialRefresh) {
  if (initialMenuItem == HomeMenuItem::NONE && currentActivity) {
    const auto& activityName = currentActivity->name;
    // CrossPointWebServer has no Home row to pre-select (it lives under Settings ->
    // System), so it falls through to NONE here.
    if (activityName == "RecentBooks") {
      initialMenuItem = HomeMenuItem::RECENTS;
    } else if (activityName == "Library") {
      initialMenuItem = HomeMenuItem::LIBRARY;
    } else if (activityName == "Settings" || activityName == "SettingsList") {
      initialMenuItem = HomeMenuItem::SETTINGS_MENU;
    } else if (activityName == "FileBrowser") {
      initialMenuItem = HomeMenuItem::FILE_BROWSER;
    } else if (activityName == "OpdsBookBrowser") {
      initialMenuItem = HomeMenuItem::FOULAD_EBOOKS;
    }
  }
  // TEMP diagnostic: brackets construction only. HomeActivity::onEnter/render carry
  // their own scopes, so the three appear nested in the log.
  HEAP_TRACE_MARK("HOME.construct", "BEGIN");
  replaceActivity(std::make_unique<HomeActivity>(renderer, mappedInput, initialMenuItem, cleanInitialRefresh));
  HEAP_TRACE_MARK("HOME.construct", "END");
}
void ActivityManager::goToCrashReport() { replaceActivity(std::make_unique<CrashActivity>(renderer, mappedInput)); }

void ActivityManager::pushActivity(std::unique_ptr<Activity>&& activity) {
  mappedInput.resetHomeButtonInput();
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while pushActivity is not expected");
    pendingActivity.reset();
  }
  pendingActivity = std::move(activity);
  pendingAction = PendingAction::Push;
}

void ActivityManager::popActivity() {
  mappedInput.resetHomeButtonInput();
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while popActivity is not expected");
    pendingActivity.reset();
  }
  pendingAction = PendingAction::Pop;
}

bool ActivityManager::preventAutoSleep() const { return currentActivity && currentActivity->preventAutoSleep(); }

bool ActivityManager::requiresExclusiveStorageLoop() const {
  return currentActivity && currentActivity->requiresExclusiveStorageLoop();
}

const char* ActivityManager::currentActivityDebugName() const {
  return currentActivity ? currentActivity->activityDebugName() : "none";
}

const char* ActivityManager::currentActivityName() const {
  return currentActivity ? currentActivity->name.c_str() : "none";
}

bool ActivityManager::isReaderActivity() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->isReaderActivity(); }) ||
         (currentActivity && currentActivity->isReaderActivity());
}

bool ActivityManager::isForegroundReader() const {
  return pendingAction == PendingAction::None && currentActivity && currentActivity->isReaderActivity();
}

bool ActivityManager::isRemoteReaderContext() const {
  return pendingAction == PendingAction::None && currentActivity && currentActivity->acceptsRemoteInput();
}

bool ActivityManager::remoteClick(const RemoteButton button) {
  if (!isRemoteReaderContext() || RenderLock::peek() || requestedUpdate.load()) return false;
  return mappedInput.injectRemoteClick(button);
}

bool ActivityManager::isForegroundHomeShown() const {
  return pendingAction == PendingAction::None && currentActivity && currentActivity->name == "Home" &&
         paintedVisit.load(std::memory_order_acquire) == screenVisit;
}

bool ActivityManager::remoteShortcut(const bool readerMenu) {
  if (!isForegroundReader()) return false;
  auto* reader = static_cast<ReaderActivity*>(currentActivity.get());
  if (!remoteTurnAccepted(reader->pageRendered.load(std::memory_order_acquire), RenderLock::peek(),
                          reader->inputOverPage())) {
    return false;
  }
  return reader->remoteShortcut(readerMenu);
}

bool ActivityManager::remoteTurn(const bool forward, const bool chapter) {
  if (!isRemoteReaderContext() || mappedInput.hasRemoteClick()) return false;
  auto* reader = isForegroundReader() ? static_cast<ReaderActivity*>(currentActivity.get()) : nullptr;
  if (!reader || reader->inputOverPage()) {
    return !chapter && remoteClick(forward ? RemoteButton::Next : RemoteButton::Previous);
  }
  if (!remoteTurnAccepted(reader->pageRendered.load(std::memory_order_acquire), RenderLock::peek(),
                          reader->inputOverPage())) {
    return false;
  }
  const bool turned = chapter ? reader->skipPages(forward ? 1 : -1) : reader->pageTurn(forward);
  if (turned) requestUpdate();
  return turned;
}

bool ActivityManager::handleForcedRefresh() { return currentActivity && currentActivity->handleForcedRefresh(); }

bool ActivityManager::skipLoopDelay() const { return currentActivity && currentActivity->skipLoopDelay(); }

ScreenshotInfo ActivityManager::getScreenshotInfo() const {
  if (currentActivity) {
    return currentActivity->getScreenshotInfo();
  }
  return {};
}

uint8_t ActivityManager::sampleButtonLevel() const {
  uint8_t level = 0;
  if (mappedInput.isPressed(MappedInputManager::Button::Left)) level |= WAIT_BIT_LEFT;
  if (mappedInput.isPressed(MappedInputManager::Button::Right)) level |= WAIT_BIT_RIGHT;
  if (mappedInput.isPressed(MappedInputManager::Button::Up)) level |= WAIT_BIT_UP;
  if (mappedInput.isPressed(MappedInputManager::Button::Down)) level |= WAIT_BIT_DOWN;
  if (mappedInput.isPressed(MappedInputManager::Button::Back)) level |= WAIT_BIT_BACK;
  if (mappedInput.isPressed(MappedInputManager::Button::Confirm)) level |= WAIT_BIT_CONFIRM;
  return level;
}

void ActivityManager::prepareForSleep() {
  RenderLock lock;
  for (const auto& activity : stackActivities) activity->prepareForSleep();
  if (currentActivity) currentActivity->prepareForSleep();
}

void ActivityManager::requestUpdate(bool immediate) {
  if (immediate) {
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  } else {
    // Deferring the update until current loop is finished
    // This is to avoid multiple updates being requested in the same loop
    requestedUpdate = true;
  }
}
void ActivityManager::requestUpdateAndWait() {
  if (!renderTaskHandle) {
    return;
  }

  // Atomic section to perform checks
  taskENTER_CRITICAL(&activityManagerSpinlock);
  auto currTaskHandler = xTaskGetCurrentTaskHandle();
  auto mutexHolder = xSemaphoreGetMutexHolder(renderingMutex);
  bool isRenderTask = (currTaskHandler == renderTaskHandle);
  bool alreadyWaiting = (waitingTaskHandle != nullptr);
  bool holdingRenderLock = (mutexHolder == currTaskHandler);
  bool registeredAsWaiter = false;
  if (!alreadyWaiting && !isRenderTask && !holdingRenderLock) {
    waitingTaskHandle = currTaskHandler;
    registeredAsWaiter = true;
  }
  taskEXIT_CRITICAL(&activityManagerSpinlock);

  // Render task cannot call requestUpdateAndWait() or it will cause a deadlock
  assert(!isRenderTask && "Render task cannot call requestUpdateAndWait()");

  // There should never be the case where 2 tasks are waiting for a render at the same time
  assert(!alreadyWaiting && "Already waiting for a render to complete");

  // Cannot call while holding RenderLock or it will cause a deadlock
  assert(!holdingRenderLock && "Cannot call requestUpdateAndWait() while holding RenderLock");

  if (!registeredAsWaiter) {
    // One of the guard conditions above tripped. In a debug build the assert already
    // caught it; in a release build (asserts compiled out) we must not fall through to
    // blocking below -- the render task only ever notifies whichever single handle is
    // recorded in waitingTaskHandle, and we were NOT recorded, so that block would wait
    // forever for a notification that will never arrive. Fall back to a fire-and-forget
    // update instead of deadlocking the caller -- almost always the single foreground
    // task that also processes button input, so a deadlock here reads as the whole
    // device being frozen with no recovery short of a battery pull.
    LOG_ERR("ACT",
            "requestUpdateAndWait: not registered as waiter (alreadyWaiting=%d isRenderTask=%d "
            "holdingRenderLock=%d), falling back to requestUpdate()",
            alreadyWaiting, isRenderTask, holdingRenderLock);
    requestUpdate(/*immediate=*/true);
    return;
  }

  xTaskNotify(renderTaskHandle, 1, eIncrement);
  // Bounded wait, not portMAX_DELAY: if the render task never comes back -- a hang or
  // crash inside the current screen's Activity::render() -- the caller must not block
  // forever, for the same reason as above (it's almost always the single foreground
  // task, so blocking forever here means every button press stops doing anything, with
  // no recovery short of a battery pull; user-reported as Snake "freezing completely" --
  // Snake calls this on every single step, ~every 300ms for as long as a game runs, the
  // most sustained caller of this primitive in the app and the most likely to expose a
  // rare stall). On timeout, drop the wait and let the caller continue -- worst case one
  // stale/missed frame, not a bricked UI.
  // 5000 ticks, not pdMS_TO_TICKS(5000): the host simulator's FreeRTOS shim doesn't
  // define TickType_t/pdMS_TO_TICKS, and on real hardware CONFIG_FREERTOS_HZ=1000
  // (1 tick = 1ms) makes the literal equivalent anyway.
  constexpr uint32_t kRenderWaitTimeoutTicks = 5000;
  // Poll in short slices instead of one big blocking wait. FAST_REFRESH alone
  // takes ~500ms on this hardware (see HalDisplay::begin's own comment) -- often
  // already longer than a caller's own step interval -- and while this task sits
  // blocked here, gpio.update() (button edge polling) never runs; it's only ever
  // called once per outer main.cpp loop() iteration, which this whole wait is
  // nested inside. A full button press+release entirely within that window was
  // silently lost with no trace (confirmed on-device via a diagnostic log: zero
  // presses registered across ~20s of continuous Snake play, every step blocked
  // ~800ms -- "buttons do nothing but the game keeps moving" was exactly what
  // that looks like from outside). Calling gpio.update() again here mid-wait is
  // not a new pattern -- main.cpp's own comment already documents
  // CrossPointWebServerActivity doing the same thing (polling input between
  // handleClient() bursts) for the identical reason.
  constexpr uint32_t kPollSliceTicks = 20;
  uint32_t waitedTicks = 0;
  bool notified = false;
  // Level-based (isPressed(), not wasPressed()) edge detection, entirely local to this
  // function: InputManager::wasPressed()'s edge flags (freeink-sdk, not this repo) get
  // reset on every single update() call and only repopulated on the specific call where a
  // debounced transition lands, so repeatedly polling gpio.update() here without ALSO
  // reading wasPressed() after each individual call would otherwise wipe out a press
  // before the caller ever sees it -- exactly the bug this loop exists to avoid. isPressed()
  // doesn't have that problem (it reflects current button state continuously), so comparing
  // consecutive samples for a 0->1 transition gives a reliable, self-contained edge detector
  // that survives however many polls happen before requestUpdateAndWait() returns.
  uint8_t previousLevel = sampleButtonLevel();
  while (waitedTicks < kRenderWaitTimeoutTicks) {
    if (ulTaskNotifyTake(pdTRUE, kPollSliceTicks) != 0) {
      notified = true;
      break;
    }
    waitedTicks += kPollSliceTicks;
    gpio.update();
    const uint8_t currentLevel = sampleButtonLevel();
    pressesDuringLastWait |= currentLevel & static_cast<uint8_t>(~previousLevel);
    previousLevel = currentLevel;
  }
  if (!notified) {
    LOG_ERR("ACT", "requestUpdateAndWait: timed out waiting for render task notification");
    // Clear our own registration (if it's still ours -- a very late notification could
    // have already done this) so a future call isn't permanently blocked by
    // alreadyWaiting once the render task does eventually come back, if ever.
    taskENTER_CRITICAL(&activityManagerSpinlock);
    if (waitingTaskHandle == currTaskHandler) {
      waitingTaskHandle = nullptr;
    }
    taskEXIT_CRITICAL(&activityManagerSpinlock);
  }
}

// RenderLock

RenderLock::RenderLock(Mode mode) {
  isLocked = xSemaphoreTake(activityManager.renderingMutex, mode == Mode::Try ? 0 : portMAX_DELAY) == pdTRUE;
  assert((mode == Mode::Try || isLocked) && "Blocking render lock acquisition failed");
}

RenderLock::RenderLock(Activity&) : RenderLock(Mode::Blocking) {}

RenderLock::~RenderLock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

void RenderLock::unlock() {
  if (isLocked) {
    xSemaphoreGive(activityManager.renderingMutex);
    isLocked = false;
  }
}

/**
 *
 * Checks if renderingMutex is busy.
 *
 * @return true if renderingMutex is busy, otherwise false.
 *
 */
bool RenderLock::peek() { return xQueuePeek(activityManager.renderingMutex, NULL, 0) != pdTRUE; };
