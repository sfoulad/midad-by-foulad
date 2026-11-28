#include <Arduino.h>
#ifndef SIMULATOR
#include <BlePageTurner.h>
#include <BoardConfig.h>
#endif
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <HeapTrace.h>
#include <I18n.h>
#include <Logging.h>
#ifndef SIMULATOR
// No simulator-side counterpart exists for this brand-new HAL component (unlike
// HalStorage.h/HalGPIO.h/etc. above, which the simulator provides its own versions
// of under the same names) -- lib_ignore=hal for the simulator env means this
// wouldn't resolve there. See docs/ble-module-tasks.md.
#include <BlePeripheralManager.h>
#endif
#include <SPI.h>
#include <TrustedTime.h>
#include <VectorFontSupport.h>
#include <WiFi.h>
#include <XteinkDetect.h>
#include <builtinFonts/all.h>
#include <esp_heap_caps.h>
#include <esp_wifi.h>
#include <time.h>

#include <atomic>
#include <cstdarg>
#include <cstring>

#include "ArabicFontSystem.h"
#include "BleCommandDispatcher.h"
#include "BleWifiAutoConnectCache.h"
#include "BleWifiScanCache.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "FouladDeviceTracking.h"
#include "GameHighScoresStore.h"
#include "GymLogStore.h"
#include "GymPlanStore.h"
#include "KOReaderCredentialStore.h"
#include "KOReaderSyncClient.h"
#include "LcpPassphraseStore.h"
#include "MappedInputManager.h"
#include "MidadAppSettings.h"
#include "MidadArabicKeyboard.h"
#include "MidadSettingsExtension.h"
#include "OpdsServerStore.h"
#include "OpdsTokenStore.h"
#include "OtaRollbackDetection.h"
#include "OtaRollbackRecoveryPlan.h"
#include "QuranBook.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "TasbihStore.h"
#include "TestHooks.h"
#include "WifiCredentialStore.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/settings/OtaRollbackRecoveryActivity.h"
#include "activities/settings/OtaUpdateActivity.h"
#include "activities/settings/SdFirmwareUpdateActivity.h"
#include "components/UITheme.h"
#ifdef TLS_HEAP_MEASURE_HARNESS
#include "debug/TlsHeapMeasureActivity.h"
#endif
#include "fontIds.h"
#include "platform/UsbSerialJtagHandoff.h"
#include "util/BatteryDiagLog.h"
#include "util/BleDiagLog.h"
#include "util/ButtonNavigator.h"
#include "util/PluginEvents.h"
#include "util/ScreenshotUtil.h"
#include "util/SleepDiagLog.h"
#include "util/SlideSwitch.h"
#include "util/StackDiagLog.h"
#include "util/Timezones.h"

#if CROSSPOINT_VECTOR_FONTS
// Rendering (incl. FreeType TTF rasterization) runs on the Arduino loop task.
// The default 8 KB stack overflows inside FreeType's FT_Open_Face / variable-font
// parsing. This runtime override applies even with the prebuilt (dio_opi) core,
// where CONFIG_ARDUINO_LOOP_STACK_SIZE from sdkconfig is baked in and ignored.
// Vector-font boards only: without TTF the stock loop stack has always sufficed,
// and non-PSRAM boards need the 16KB back in DRAM.
SET_LOOP_TASK_STACK_SIZE(24 * 1024)
#endif

GfxRenderer renderer(display);
MappedInputManager mappedInputManager(gpio, renderer);
ActivityManager activityManager(renderer, mappedInputManager);
FontDecompressor fontDecompressor;
SdCardFontSystem sdFontSystem;
ArabicFontSystem arabicFontSystem;
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts(), renderer.getTtfFonts());
static unsigned long allowSleepAt = 0;

namespace {
constexpr unsigned long X4PRO_RECOVERY_SETTLE_MS = 20;
constexpr unsigned long DEFAULT_RECOVERY_SETTLE_MS = 500;
constexpr unsigned long X4PRO_POWER_DOUBLE_CLICK_MS = 500;
constexpr unsigned long X4PRO_POWER_CLICK_MAX_HOLD_MS = 300;
}  // namespace

// A wake hold must never become an in-app power-button action.  Boot may continue
// while the button is held; swallow the one release that ends that wake gesture.
static bool wakePowerReleasePending = false;

// Fonts
EpdFont lexenddeca14RegularFont(&lexenddeca_14_regular);
EpdFont lexenddeca14BoldFont(&lexenddeca_14_bold);
EpdFontFamily lexenddeca14FontFamily(14, &lexenddeca14RegularFont, &lexenddeca14BoldFont);
#ifndef OMIT_FONTS

// Digit-only 32pt font for the Tasbih app's counter -- none of the reader
// sizes above go this large. Registered as a single "regular" style; the
// font file itself is bold weight (see convert-builtin-fonts.sh).
EpdFont tasbih32BoldFont(&tasbih_32_bold);
EpdFontFamily tasbih32FontFamily(32, &tasbih32BoldFont);

// Digit+colon-only 32pt font for the Stop Watch app's MM:SS display.
EpdFont stopwatch32BoldFont(&stopwatch_32_bold);
EpdFontFamily stopwatch32FontFamily(32, &stopwatch32BoldFont);

EpdFont lexenddeca12RegularFont(&lexenddeca_12_regular);
EpdFont lexenddeca12BoldFont(&lexenddeca_12_bold);
EpdFontFamily lexenddeca12FontFamily(12, &lexenddeca12RegularFont, &lexenddeca12BoldFont);
EpdFont lexenddeca16RegularFont(&lexenddeca_16_regular);
EpdFont lexenddeca16BoldFont(&lexenddeca_16_bold);
EpdFontFamily lexenddeca16FontFamily(16, &lexenddeca16RegularFont, &lexenddeca16BoldFont);
EpdFont lexenddeca18RegularFont(&lexenddeca_18_regular);
EpdFont lexenddeca18BoldFont(&lexenddeca_18_bold);
EpdFontFamily lexenddeca18FontFamily(18, &lexenddeca18RegularFont, &lexenddeca18BoldFont);

#endif  // OMIT_FONTS

EpdFont smallFont(&notosans_8_regular);
EpdFontFamily smallFontFamily(8, &smallFont);

// UI_10_FONT_ID/UI_12_FONT_ID are backed by Inter (was Ubuntu) -- see
// lib/EpdFont/scripts/convert-builtin-fonts.sh for the swap rationale. Macro
// names kept unchanged so no other call site needs touching.
EpdFont ui10RegularFont(&inter_10_regular);
EpdFont ui10BoldFont(&inter_10_bold);
EpdFontFamily ui10FontFamily(10, &ui10RegularFont, &ui10BoldFont);

EpdFont ui12RegularFont(&inter_12_regular);
EpdFont ui12BoldFont(&inter_12_bold);
EpdFontFamily ui12FontFamily(12, &ui12RegularFont, &ui12BoldFont);

// Built-in default for ArabicFontSystem -- always present in flash so Arabic titles
// render out of the box with no SD card setup. Bundled at the three sizes actually
// used for Arabic-eligible UI text (SMALL_FONT_ID=8pt, UI_10_FONT_ID=10pt,
// UI_12_FONT_ID=12pt) so Arabic renders at the same size/baseline as the Latin text
// around it instead of one fixed size that overflows small rows/grid cells. Users can
// still override with a custom SD font family via Settings -> Reader -> Arabic Font.
EpdFont notonaskharabic12RegularFont(&notonaskharabic_12_regular);
EpdFontFamily notonaskharabic12FontFamily(12, &notonaskharabic12RegularFont);
EpdFont notonaskharabic14RegularFont(&notonaskharabic_14_regular);
EpdFontFamily notonaskharabic14FontFamily(14, &notonaskharabic14RegularFont);
EpdFont notonaskharabic16RegularFont(&notonaskharabic_16_regular);
EpdFontFamily notonaskharabic16FontFamily(16, &notonaskharabic16RegularFont);
EpdFont notonaskharabic18RegularFont(&notonaskharabic_18_regular);
EpdFontFamily notonaskharabic18FontFamily(18, &notonaskharabic18RegularFont);
EpdFont notosansarabic8RegularFont(&notosansarabic_8_regular);
EpdFontFamily notosansarabic8FontFamily(8, &notosansarabic8RegularFont);
EpdFont notosansarabic10RegularFont(&notosansarabic_10_regular);
EpdFontFamily notosansarabic10FontFamily(10, &notosansarabic10RegularFont);
EpdFont notosansarabic12RegularFont(&notosansarabic_12_regular);
EpdFontFamily notosansarabic12FontFamily(12, &notosansarabic12RegularFont);

// Arabic reading-text font family (Noto Naskh Arabic, OFL-licensed), bundled at the
// same four reading sizes as the Latin fonts above (12/14/16/18pt = Small/Medium/
// Large/X-Large) so Arabic body text can match the user's chosen size independently
// of the Latin reading font. Other families were trimmed from flash to keep OTA
// images small; custom families can still be loaded from the SD card (Settings ->
// Reader -> Arabic Font). See ArabicFontSystem.cpp for family/size -> font ID
// resolution.

// KFGQPC Uthmanic Hafs (King Fahd Complex; use/copy/distribute permitted,
// modification not permitted -- see conversion note in
// lib/EpdFont/builtinFonts/source/UthmanicHafs/): the Madinah Mushaf's own
// typeface, Hafs 'an 'Asim riwayah -- the built-in Quranic reading family (see
// QuranBook.h). Same four reading sizes as Naskh.
EpdFont uthmanichafs12RegularFont(&uthmanichafs_12_regular);
EpdFontFamily uthmanichafs12FontFamily(12, &uthmanichafs12RegularFont);
EpdFont uthmanichafs14RegularFont(&uthmanichafs_14_regular);
EpdFontFamily uthmanichafs14FontFamily(14, &uthmanichafs14RegularFont);
EpdFont uthmanichafs16RegularFont(&uthmanichafs_16_regular);
EpdFontFamily uthmanichafs16FontFamily(16, &uthmanichafs16RegularFont);
EpdFont uthmanichafs18RegularFont(&uthmanichafs_18_regular);
EpdFontFamily uthmanichafs18FontFamily(18, &uthmanichafs18RegularFont);

// Tajawal (Boutros International, OFL-licensed, from Google Fonts): a modern
// geometric-sans reading option, alongside the two traditional book-printing
// styles above. Same four reading sizes as Naskh/UthmanicHafs, plus 8/10pt so
// it can also serve as the Arabic UI-chrome font (see applyArabicMappings) --
// 12pt is shared with the reading tier, so only 8/10 need their own objects.
EpdFont tajawal8RegularFont(&tajawal_8_regular);
EpdFontFamily tajawal8FontFamily(8, &tajawal8RegularFont);
EpdFont tajawal10RegularFont(&tajawal_10_regular);
EpdFontFamily tajawal10FontFamily(10, &tajawal10RegularFont);
EpdFont tajawal12RegularFont(&tajawal_12_regular);
EpdFontFamily tajawal12FontFamily(12, &tajawal12RegularFont);
EpdFont tajawal14RegularFont(&tajawal_14_regular);
EpdFontFamily tajawal14FontFamily(14, &tajawal14RegularFont);
EpdFont tajawal16RegularFont(&tajawal_16_regular);
EpdFontFamily tajawal16FontFamily(16, &tajawal16RegularFont);
EpdFont tajawal18RegularFont(&tajawal_18_regular);
EpdFontFamily tajawal18FontFamily(18, &tajawal18RegularFont);

// Quran Common (same King Fahd Complex-adjacent provenance as UthmanicHafs above --
// see lib/EpdFont/builtinFonts/source/QuranCommon/): a tiny 1-glyph dedicated font
// carrying the real Bismillah ligature (U+FDFD), which UthmanicHafs itself lacks.
// Routed to via GfxRenderer::setBismillahFontId, not the general Arabic font map --
// see the Bismillah marker branch in GfxRenderer.cpp. Single fixed 18pt size, not
// one per reading tier: the glyph is a whole vocalized phrase baked into one wide
// glyph (241px at 18pt), and EpdGlyph::width is a uint8_t (255px cap) -- any size
// above ~18pt pushes the glyph past that ceiling. 18pt is the largest safe size, so
// it's used for every Arabic Font Size setting.
EpdFont quranCommon18RegularFont(&quran_common_18_regular);
EpdFontFamily quranCommon18FontFamily(18, &quranCommon18RegularFont);

// Surah banner (same King Fahd Complex-adjacent provenance -- see
// lib/EpdFont/builtinFonts/source/SurahNameV4/): 114 calligraphic surah-name
// glyphs baked from surah-name-v4.ttf via fontconvert.py's --glyph-map (this font
// has no cmap entries at all -- see the NOTICE.md there and
// tools/quran/gen_surah_banner_glyphmap.py). Routed to via
// GfxRenderer::parseSurahBannerMarker, not the general Arabic font map. Single
// fixed 24pt size, not one per reading tier -- this is a once-per-surah chrome
// element, not line-by-line reading text.
EpdFont surahBanner24RegularFont(&surah_banner_24_regular);
EpdFontFamily surahBanner24FontFamily(24, &surahBanner24RegularFont);

// measurement of power button press duration calibration value
unsigned long t1 = 0;
unsigned long t2 = 0;

// Definitions for SilentRestart.h. RTC_NOINIT survives ESP.restart() but not power loss.
RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
RTC_NOINIT_ATTR uint32_t silentRebootPayload;
constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;
constexpr uint32_t SILENT_REBOOT_TARGET_HOME = 0;
constexpr uint32_t SILENT_REBOOT_TARGET_READER = 1;
constexpr uint32_t SILENT_REBOOT_TARGET_OTA_INSTALL = 2;
constexpr uint32_t SILENT_REBOOT_TARGET_OTA_CHECK = 3;
constexpr uint32_t SILENT_REBOOT_TARGET_FILE_TRANSFER = 4;
constexpr uint32_t SILENT_REBOOT_TARGET_FOULAD_EBOOKS = 5;
constexpr uint32_t SILENT_REBOOT_TARGET_GYM = 6;
constexpr uint32_t SILENT_REBOOT_TARGET_SETTINGS = 7;
constexpr uint32_t SILENT_REBOOT_TARGET_DICTIONARY = 8;
constexpr uint32_t SILENT_REBOOT_TARGET_LOGOUT = 10;
constexpr uint32_t SILENT_REBOOT_TARGET_PAIRING = 11;
constexpr uint32_t SILENT_REBOOT_TARGET_BLUETOOTH = 12;
constexpr uint32_t SILENT_REBOOT_TARGET_APPS = 13;
constexpr uint32_t SILENT_REBOOT_TARGET_JOIN_NETWORK = 14;
constexpr uint32_t SILENT_REBOOT_TARGET_MAX = SILENT_REBOOT_TARGET_JOIN_NETWORK;
// Must always name the highest target above. The boot-time range check below uses it
// to reject uninitialised RTC memory on a cold boot, and a target outside the range
// is silently treated as 0 -- which is HOME. Adding a target without moving this
// makes the new one reboot to the home screen instead, with nothing logged: exactly
// what shipped when NEWS=9 was added while the check still read <= DICTIONARY (8).
// Flags carried across the reboot in silentRebootPayload.
constexpr uint32_t SILENT_REBOOT_LIGHT_ON = 1U << 0;

// How the device is coming back to life, resolved once at boot. Both resume
// flows suppress the splash and leave the panel holding its pre-boot frame; a
// plain boot shows the splash. See setup() for the resolution.
enum class BootResume : uint8_t {
  Splash,          // cold boot, flash, panic, or plain reboot
  Silent,          // heap-defrag ESP.restart() (RTC flag; lost on power loss)
  SplashlessWake,  // wake from deep sleep with the splash suppressed by the SD flag
};

// Latched true once enterDeepSleep() commits to sleeping, before it tears down
// the current activity. WiFi activities call silentRestart() in onExit() to
// clear heap fragmentation on the way out, but deep sleep is a full chip reset
// on wake and already clears the heap, so rebooting here would just power the
// device back up against the user's sleep gesture. Never cleared:
// startDeepSleep() does not return, so a set latch only ends at the wakeup reset.
static bool deepSleepInProgress = false;

// Set once in setup() from the RTC silent-reboot magic; see SilentRestart.h.
static bool gBootWasSilentRestart = false;
bool bootWasSilentRestart() { return gBootWasSilentRestart; }

#if FREEINK_CAP_TOUCH
static bool finishWifiSessionWithoutRestart() {
  if (!BoardConfig::hasTouch()) return false;

  // A software reset does not cycle externally powered touch/frontlight rails.
  // Shut down the network stack in place so those peripherals retain state.
  HalClock::stopSntp();
  WiFi.mode(WIFI_OFF);
  delay(100);
  LOG_DBG("MAIN", "WiFi stopped without restart on touch device");
  return true;
}
#endif

// A silent restart is internal maintenance, so the light must come back exactly
// as the user left it. SETTINGS.frontlightOn is the saved preference and
// legitimately diverges from the live state (a wake with Restore Light on Wake
// off leaves the light off while the saved "was on" preference is kept), so
// carry the live state across the reboot instead of re-deriving it from
// settings. Cleared with the magic in setup().
static void armSilentReboot(const uint32_t target) {
  silentRebootTarget = target;
  silentRebootPayload = Frontlight.isOn() ? SILENT_REBOOT_LIGHT_ON : 0;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
}

// Returns instead of rebooting when sleep supersedes the reboot; callers keep
// running in that case.
static void silentRestartTo(const uint32_t target, const char* targetName) {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(target);
  LOG_DBG("MAIN", "Silent restart (target=%s)", targetName);
  // E-ink retains the previous frame until the target's first paint lands
  // (~2-3s). Without an overlay, users don't see the reboot and fire input
  // through to the new activity. On Home, Select on the default
  // selectorIndex=0 opens the most-recent book, looking like a trampoline back
  // to the reader they just exited.
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestart() { silentRestartTo(SILENT_REBOOT_TARGET_HOME, "home"); }

void silentRestartToReader() { silentRestartTo(SILENT_REBOOT_TARGET_READER, "reader"); }

void silentRestartToJoinNetwork() {
  if (deepSleepInProgress) return;
#if FREEINK_CAP_TOUCH
  // A software reset would cycle touch/frontlight rails; those boards proceed
  // into Join Network without the fresh-heap reboot (return, don't stop WiFi —
  // this runs on the way *in*, unlike the exit-time silentRestart()).
  if (BoardConfig::hasTouch()) return;
#endif
  armSilentReboot(SILENT_REBOOT_TARGET_JOIN_NETWORK);
  LOG_DBG("MAIN", "Silent restart (target=join-network)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void restartToHomeAfterStorageHandoff() {
  if (deepSleepInProgress) return;  // sleeping supersedes the storage handoff reboot
  armSilentReboot(SILENT_REBOOT_TARGET_HOME);
  LOG_DBG("MAIN", "Restart after storage handoff (target=home)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  handoffUsbOtgToSerialJtag();
  ESP.restart();
}

void silentRestartToOtaInstall() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_OTA_INSTALL);
  LOG_DBG("MAIN", "Silent restart (target=ota_install)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToOtaCheck() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_OTA_CHECK);
  LOG_DBG("MAIN", "Silent restart (target=ota_check)");
  // Names the operation rather than showing the generic "Loading" popup: this frame is
  // what the panel retains for the whole reboot + WiFi + GitHub TLS wait, which is by
  // far the longest of the silent-restart targets. "Loading" for that long reads as a
  // hang; "Checking for update..." reads as progress.
  GUI.drawPopup(renderer, tr(STR_CHECKING_UPDATE));
  delay(50);
  ESP.restart();
}

void silentRestartToFileTransfer() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_FILE_TRANSFER);
  LOG_DBG("MAIN", "Silent restart (target=file_transfer)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToApps() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_APPS);
  LOG_DBG("MAIN", "Silent restart (target=apps)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToPairing() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_PAIRING);
  LOG_DBG("MAIN", "Silent restart (target=pairing)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

// Back to the Bluetooth screen after a WiFi service closes. BLE and WiFi cannot
// both be up on the C3 (NimBLE is ~57KB resident and the radio gate requires
// WIFI_MODE_NULL), so returning to BLE means tearing WiFi down -- and a reboot
// is the only way to get the heap back to a state where NimBLE's allocation
// reliably succeeds after a web-server session has run.
void silentRestartToBluetooth() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_BLUETOOTH);
  LOG_DBG("MAIN", "Silent restart (target=bluetooth)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToLogout() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_LOGOUT);
  LOG_DBG("MAIN", "Silent restart (target=logout)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToFouladEbooks() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_FOULAD_EBOOKS);
  LOG_DBG("MAIN", "Silent restart (target=foulad_ebooks)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToGym() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_GYM);
  LOG_DBG("MAIN", "Silent restart (target=gym)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToSettings() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_SETTINGS);
  LOG_DBG("MAIN", "Silent restart (target=settings)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToDictionary() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  armSilentReboot(SILENT_REBOOT_TARGET_DICTIONARY);
  LOG_DBG("MAIN", "Silent restart (target=dictionary)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void toggleFrontlight() {
  if (!Frontlight.present()) return;
  const bool lightOn = !Frontlight.isOn();
  Frontlight.setOn(lightOn);
  SETTINGS.frontlightOn = lightOn ? 1 : 0;
  SETTINGS.saveToFile();
  LOG_INF("LIGHT", "Frontlight toggled %s", lightOn ? "on" : "off");
}

// Applies the slide switch's position to the bound function at boot, on each
// change, and when its binding changes; the physical position stays the source
// of truth, as on stock.
void handleSlideSwitch() {
  static int appliedAction = -1;
  static int appliedOn = -1;
  if (!gpio.hasToggleSwitch()) return;
  // Compare the position, not the change edge: transfer loops poll input and
  // clear the edge before this runs.
  const bool on = gpio.isToggleSwitchOn();
  if (appliedAction == SETTINGS.slideSwitchAction && appliedOn == static_cast<int>(on)) return;
  appliedAction = SETTINGS.slideSwitchAction;
  appliedOn = on;
  switch (SETTINGS.slideSwitchAction) {
    case CrossPointSettings::SLIDE_SWITCH_NIGHT_MODE:
      if ((SETTINGS.screenInverted != 0) == on) return;
      SETTINGS.screenInverted = on ? 1 : 0;
      break;
    case CrossPointSettings::SLIDE_SWITCH_TOUCH_CONTROLS:
      if ((SETTINGS.touchReaderControls != CrossPointSettings::TOUCH_READER_OFF) == on) return;
      SETTINGS.touchReaderControls = on ? CrossPointSettings::TOUCH_READER_ON : CrossPointSettings::TOUCH_READER_OFF;
      break;
    default:
      // Also compare the saved state: setup() lit the light from the switch
      // without updating it.
      if (!Frontlight.present() || (Frontlight.isOn() == on && (SETTINGS.frontlightOn != 0) == on)) return;
      Frontlight.setOn(on);
      SETTINGS.frontlightOn = on ? 1 : 0;
      break;
  }
  SETTINGS.saveToFile();
  activityManager.requestUpdate();
  LOG_INF("SWITCH", "Slide switch %s", on ? "on" : "off");
}

// Verify power button press duration on wake-up from deep sleep
// Pre-condition: isWakeupByPowerButton() == true
void verifyPowerButtonDuration() {
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP) {
    // Fast path for short press
    // Needed because inputManager.isPressed() may take up to ~500ms to return the correct state
    return;
  }

  // Give the user up to 1000ms to start holding the power button, and must hold for SETTINGS.getPowerButtonDuration()
  const auto start = millis();
  bool abort = false;
  // Subtract the current time, because inputManager only starts counting the HeldTime from the first update()
  // This way, we remove the time we already took to reach here from the duration,
  // assuming the button was held until now from millis()==0 (i.e. device start time).
  const uint16_t calibration = start;
  const uint16_t calibratedPressDuration =
      (calibration < SETTINGS.getPowerButtonDuration()) ? SETTINGS.getPowerButtonDuration() - calibration : 1;

  gpio.update();
  // Needed because inputManager.isPressed() may take up to ~500ms to return the correct state
  while (!gpio.isPressed(HalGPIO::BTN_POWER) && millis() - start < 1000) {
    delay(10);  // only wait 10ms each iteration to not delay too much in case of short configured duration.
    gpio.update();
  }

  t2 = millis();
  if (gpio.isPressed(HalGPIO::BTN_POWER)) {
    do {
      delay(10);
      gpio.update();
    } while (gpio.isPressed(HalGPIO::BTN_POWER) && gpio.getPowerButtonHeldTime() < calibratedPressDuration);
    abort = gpio.getPowerButtonHeldTime() < calibratedPressDuration;
  } else {
    abort = true;
  }

  if (abort) {
    // Button released too early. Returning to sleep.
    // IMPORTANT: Re-arm the wakeup trigger before sleeping again
    powerManager.startDeepSleep(gpio);
  }
}
void waitForPowerRelease() {
  gpio.update();
  while (gpio.isPressed(HalGPIO::BTN_POWER)) {
    delay(50);
    gpio.update();
  }
}

// Bluetooth page turner (lib/BlePageTurner): what the module may ask of this firmware. The module
// owns the radio; loop() tells it what is on screen, and the screen changes and sleep ask it to stop.
namespace pageturner {
std::atomic<bool> holdsCpu{false};

bleturner::Heap heap() {
  const auto h = HalMemory::getInternalHeap();
  return {h.freeBytes, h.largestBlockBytes};
}

// Runs on the radio's start task. Only TRIES the render lock: the render task can hold it through a
// chapter build that is waiting for this very radio.
bool releaseCaches() {
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock()) return false;
  fontCacheManager.releaseSdFontCaches();
  return true;
}

bool deliver(const bleturner::Action action) {
  switch (action) {
    case bleturner::Action::NextPage:
      return activityManager.remoteTurn(true, false);
    case bleturner::Action::PrevPage:
      return activityManager.remoteTurn(false, false);
    case bleturner::Action::NextChapter:
      return activityManager.remoteTurn(true, true);
    case bleturner::Action::PrevChapter:
      return activityManager.remoteTurn(false, true);
    case bleturner::Action::Confirm:
      return activityManager.remoteClick(RemoteButton::Confirm);
    case bleturner::Action::Back:
      return activityManager.remoteClick(RemoteButton::Back);
    case bleturner::Action::ReaderMenu:
      return activityManager.remoteShortcut(true);
    case bleturner::Action::SaveQuote:
      return activityManager.remoteShortcut(false);
    case bleturner::Action::None:
      return false;
  }
  return false;
}

bool yieldForRadio() { return true; }        // the reader keeps no parser alive between pages
bool fileTransferActive() { return false; }  // file transfer is a screen of its own: the radio is off there
void restartIntoBook() { silentRestartToReader(); }

// The radio needs a steady clock while it is up or changing state.
void holdFullSpeed(const bool hold) {
  holdsCpu.store(hold);
  if (hold) powerManager.setPowerSaving(false);
}

void log(const bool error, const char* format, va_list args) {
#ifdef ENABLE_SERIAL_LOG
  if (!error && LOG_LEVEL < 1) return;
  char line[160];
  vsnprintf(line, sizeof(line), format, args);
  logPrintf(error ? "ERR" : "INF", "BLE", "%s", line);
#else
  (void)error;
  (void)format;
  (void)args;
#endif
}

const bleturner::Host host{heap,          releaseCaches, deliver, yieldForRadio, fileTransferActive, restartIntoBook,
                           holdFullSpeed, log,           nullptr};
}  // namespace pageturner

constexpr char SLEEP_FRAME_FILE[] = "/.crosspoint/sleep_frame.bin";

static void saveSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_FILE, file)) return;
  file.write(renderer.getFrameBuffer(), renderer.getBufferSize());
  file.close();
}

static bool loadSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;
  const size_t bufferSize = display.getBufferSize();
  const size_t bytesRead = file.read(display.getFrameBuffer(), bufferSize);
  file.close();
  if (bytesRead != bufferSize) {
    Storage.remove(SLEEP_FRAME_FILE);
    return false;
  }
  Storage.remove(SLEEP_FRAME_FILE);
  return true;
}

// Plugin-event delivery on the way into deep sleep. sleep.enter is delivered
// now — over the live connection, or by bringing WiFi up when a plugin
// subscribes (e.g. fetching a fresh /sleep.bmp so THIS sleep shows it — the
// drain runs before goToSleep() renders the sleep screen). The connect path
// is bounded (join deadline + drain event budget), skipped on low battery,
// and sleep is never blocked on the network: a failed join or delivery just
// sleeps with the previous image and the queued events retry on the next
// drain (at-least-once). The caller's WiFi shutdown tears the radio down
// either way. Deferrable events already queued (reader.exit) ride along in
// the same drain.
static void deliverSleepPluginEvents(const bool allowNetwork) {
  // Activity-owned state must be queued before sleep.enter and before this
  // same-sleep drain. The hook is idempotent with ordinary activity teardown.
  activityManager.prepareForSleep();

  // Sleeping straight out of a book is the common flow, but the reader's own
  // reader.exit only fires later, inside goToSleep() — after this drain. Carry
  // the book and progress on sleep.enter itself so a sync handler bound to it
  // pushes current progress on THIS connection, not the next one.
  pluginevents::Var vars[3];
  size_t varCount = 0;
  char percent[8];
  char endPercent[8];
  const ScreenshotInfo info = activityManager.getScreenshotInfo();
  if (info.readerType != ScreenshotInfo::ReaderType::None && !APP_STATE.openEpubPath.empty()) {
    snprintf(percent, sizeof(percent), "%d", info.progressPercent);
    snprintf(endPercent, sizeof(endPercent), "%d", info.endProgressPercent);
    vars[varCount++] = {"book", APP_STATE.openEpubPath.c_str()};
    vars[varCount++] = {"percent", percent};
    vars[varCount++] = {"end_percent", endPercent};
  }
  pluginevents::emit(pluginevents::Event::SleepEnter, vars, varCount);
  if (!allowNetwork) return;
  if (WiFi.status() == WL_CONNECTED) {
    pluginevents::drain(&renderer);
    return;
  }
  // Any connect-flagged queued event justifies the join, not only
  // sleep.enter: reader.session is queued while reading and delivered on this
  // same sleep, and a progress-sync plugin usually subscribes to it alone.
  if (!pluginevents::wantsConnectAny()) return;
  if (powerManager.getBatteryPercentage() < 20) return;
  // Sleep can be the first WiFi use since boot or deep-sleep wake.
  WIFI_STORE.loadFromFile();
  const auto cred = WIFI_STORE.findCredential(WIFI_STORE.getLastConnectedSsid());
  if (!cred) return;

  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  WiFi.mode(WIFI_STA);
  WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  const unsigned long joinDeadline = millis() + 10000;
  while (WiFi.status() != WL_CONNECTED && millis() < joinDeadline) {
    delay(100);
  }
  if (WiFi.status() == WL_CONNECTED) {
    trustedtime::startSync();  // snap the clock floor while the network is up
    pluginevents::drain(&renderer);
  } else {
    LOG_DBG("MAIN", "Sleep-event WiFi join timed out; deferring delivery");
  }
}

#if FREEINK_DEVICE_PICCO
// Charge strip along the bottom of the retained sleep screen.
static void drawSleepChargeStrip(const bool charging, const uint16_t percent) {
  RenderLock lock;
  const int h = renderer.getLineHeight(SMALL_FONT_ID) + 12;
  const int y = renderer.getScreenHeight() - h;
  renderer.fillRect(0, y, renderer.getScreenWidth(), h, false);
  char text[48];
  snprintf(text, sizeof(text), "%s  %u%%", charging ? tr(STR_CHARGING) : tr(STR_CHARGED), percent);
  renderer.drawCenteredText(SMALL_FONT_ID, y + 6, text);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

// Shows the charge strip while the power HAL holds sleep on USB power, and
// removes it again if USB goes away. Returns true when the power button ended
// the hold.
static bool holdSleepWhileUsbPowered() {
  if (!gpio.isUsbConnected()) return false;
  // Keep the sleep frame so unplugging can remove the strip. 48 KB of PSRAM,
  // freed when the hold ends.
  const size_t frameSize = renderer.getBufferSize();
  auto* const sleepFrame = static_cast<uint8_t*>(heap_caps_malloc(frameSize, MALLOC_CAP_SPIRAM));
  if (sleepFrame) memcpy(sleepFrame, renderer.getFrameBuffer(), frameSize);
  const bool buttonPressed = powerManager.holdWhileUsbPowered(gpio, drawSleepChargeStrip);
  if (sleepFrame) {
    if (!buttonPressed) {
      RenderLock lock;
      memcpy(renderer.getFrameBuffer(), sleepFrame, frameSize);
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    }
    heap_caps_free(sleepFrame);
  }
  return buttonPressed;
}
#endif

// Enter deep sleep mode
void enterDeepSleep(bool fromTimeout = false) {
  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for sleep preparation
  APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();

  // Sleep may end in a power-off (battery death, latch); persist the clock
  // floor now so a later cold boot resumes from it.
  trustedtime::note();

  // Stop Bluetooth before plugin delivery can start WiFi; a timeout defers delivery.
  deepSleepInProgress = true;
  const bool bluetoothStopped = bleturner::beforeSleep(2000);
  if (!bluetoothStopped) LOG_ERR("SLP", "Bluetooth did not stop; deferring sleep-event delivery");
  deliverSleepPluginEvents(bluetoothStopped);

  const bool isQuickResumeSleep =
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);
  // Every sleep mode leaves a complete retained frame on the e-ink panel. Keep
  // it visible until the first useful reader or home paint replaces it.
  APP_STATE.showBootScreen = false;

  APP_STATE.saveToFile();

  activityManager.goToSleep(fromTimeout);

  if (isQuickResumeSleep) {
    saveSleepFrameBuffer();
  } else if (Storage.exists(SLEEP_FRAME_FILE)) {
    // A stale Quick Resume frame must not replace the selected sleep screen during wake.
    Storage.remove(SLEEP_FRAME_FILE);
  }

  // Tear down WiFi so the modem power domain isn't held alive across deep sleep.
  // Wake from deep sleep is effectively a chip reset, so no state needs to survive.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    // This backstop firing means some activity's onExit() didn't disconnect WiFi
    // itself -- worth a permanent record since that's exactly the kind of leak a
    // "battery drains fast" report can't otherwise be traced to off-device.
    char wifiBuf[96];
    snprintf(wifiBuf, sizeof(wifiBuf), "%lu WiFi still on at sleep entry (mode=%d) -- backstop disconnect", millis(),
             static_cast<int>(WiFi.getMode()));
    BatteryDiagLog::append(wifiBuf);
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

#ifndef SIMULATOR
  // Leaving a BLE remote/central connected into device sleep crashes the device
  // (CrumBLE issue #44, see docs/ble-module-tasks.md) -- tear down here, before sleep,
  // not after sleep entry trips over it. The main loop's own bleAllowedNow check (see
  // loop() above) already stops advertising once the Sleep activity takes over, so this
  // firing at all means that didn't happen fast enough -- same "worth a permanent
  // record" reasoning as the WiFi backstop just above.
  if (BlePeripheral.isActive()) {
    char bleBuf[96];
    snprintf(bleBuf, sizeof(bleBuf), "%lu BLE still on at sleep entry -- backstop disconnect", millis());
    BatteryDiagLog::append(bleBuf);
    BlePeripheral.end();
  }
#endif

  {
    char buf[96];
    snprintf(buf, sizeof(buf), "%lu entering deep sleep battery=%u%% fromTimeout=%d", millis(),
             powerManager.getBatteryPercentage(), fromTimeout);
    BatteryDiagLog::append(buf);
  }
#if FREEINK_DEVICE_PICCO
  // The I2C LED driver keeps its state through deep sleep; switch it off here
  // (SETTINGS.frontlightOn keeps the preference for restore-on-wake).
  Frontlight.setOn(false);
  const bool wakeOnHeldButton = holdSleepWhileUsbPowered();
#else
  const bool wakeOnHeldButton = false;
#endif

  halTiltSensor.deepSleep();
  display.deepSleep();
  Storage.prepareForDeepSleep();
  LOG_DBG("MAIN", "Entering deep sleep");

  powerManager.startDeepSleep(gpio, wakeOnHeldButton);
}

// uiOnlyFonts: skip the SD-card reading-font discovery and the Quran self-heal, keeping
// only what firmware UI needs to paint. For boot paths whose target activity can never
// show book text and always ends in another reboot (the OTA screens) -- see setup()'s
// otaBoot. Everything skipped here is reachable on demand later (ensureLoaded /
// ensureExtracted), so this is a latency trade, not a functional one.
void setupDisplayAndFonts(bool seamless = false, bool uiOnlyFonts = false) {
#if !FREEINK_MCU_C3
  // C3 resolves its controller in HalGPIO::begin() before SPI claims the
  // display pins. X4 Pro skips that C3-only path, so probe here before
  // display.begin() selects and initializes its panel driver.
  static bool controllerResolved = false;
  if (!controllerResolved) {
    controllerResolved = true;
    if (freeink::applyXteinkDisplayController()) {
      LOG_DBG("MAIN", "Panel controller: UltraChip UC81xx variant detected");
    }
  }
#endif

  display.begin(seamless);
  renderer.begin();
  activityManager.begin();
  LOG_DBG("MAIN", "Display initialized");

  // Initialize font decompressor for compressed reader fonts
  if (!fontDecompressor.init()) {
    LOG_ERR("MAIN", "Font decompressor init failed");
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
  renderer.insertFont(LEXENDDECA_14_FONT_ID, lexenddeca14FontFamily);
#ifndef OMIT_FONTS
  renderer.insertFont(TASBIH_32_FONT_ID, tasbih32FontFamily);
  renderer.insertFont(STOPWATCH_32_FONT_ID, stopwatch32FontFamily);
  renderer.insertFont(LEXENDDECA_12_FONT_ID, lexenddeca12FontFamily);
  renderer.insertFont(LEXENDDECA_16_FONT_ID, lexenddeca16FontFamily);
  renderer.insertFont(LEXENDDECA_18_FONT_ID, lexenddeca18FontFamily);

#endif  // OMIT_FONTS
  renderer.insertFont(UI_10_FONT_ID, ui10FontFamily);
  renderer.insertFont(UI_12_FONT_ID, ui12FontFamily);
  renderer.insertFont(SMALL_FONT_ID, smallFontFamily);
  renderer.insertFont(NOTOSANSARABIC_8_FONT_ID, notosansarabic8FontFamily);
  renderer.insertFont(NOTOSANSARABIC_10_FONT_ID, notosansarabic10FontFamily);
  renderer.insertFont(NOTOSANSARABIC_12_FONT_ID, notosansarabic12FontFamily);
  renderer.insertFont(NOTONASKHARABIC_12_FONT_ID, notonaskharabic12FontFamily);
  renderer.insertFont(NOTONASKHARABIC_14_FONT_ID, notonaskharabic14FontFamily);
  renderer.insertFont(NOTONASKHARABIC_16_FONT_ID, notonaskharabic16FontFamily);
  renderer.insertFont(NOTONASKHARABIC_18_FONT_ID, notonaskharabic18FontFamily);
  renderer.insertFont(UTHMANICHAFS_12_FONT_ID, uthmanichafs12FontFamily);
  renderer.insertFont(UTHMANICHAFS_14_FONT_ID, uthmanichafs14FontFamily);
  renderer.insertFont(UTHMANICHAFS_16_FONT_ID, uthmanichafs16FontFamily);
  renderer.insertFont(UTHMANICHAFS_18_FONT_ID, uthmanichafs18FontFamily);
  renderer.insertFont(TAJAWAL_8_FONT_ID, tajawal8FontFamily);
  renderer.insertFont(TAJAWAL_10_FONT_ID, tajawal10FontFamily);
  renderer.insertFont(TAJAWAL_12_FONT_ID, tajawal12FontFamily);
  renderer.insertFont(TAJAWAL_14_FONT_ID, tajawal14FontFamily);
  renderer.insertFont(TAJAWAL_16_FONT_ID, tajawal16FontFamily);
  renderer.insertFont(TAJAWAL_18_FONT_ID, tajawal18FontFamily);
  renderer.insertFont(QURANCOMMON_18_FONT_ID, quranCommon18FontFamily);
  renderer.insertFont(SURAHBANNER_24_FONT_ID, surahBanner24FontFamily);

  if (uiOnlyFonts) {
    // Two SD directory walks (Latin + Arabic font roots) and a Quran integrity check
    // stand between the reboot and the first OTA paint, for fonts that screen cannot
    // draw. Arabic UI text still needs its mappings, so that much is kept.
    arabicFontSystem.beginUiOnly(renderer);
    LOG_DBG("MAIN", "UI-only font setup (SD font discovery and Quran self-heal skipped)");
    return;
  }

  // Discover and load SD card fonts
  sdFontSystem.begin(renderer);
  arabicFontSystem.begin(renderer);

  // Self-heal the extracted Quran (and its default-font sidecar) at boot for
  // devices where the toggle is already on -- covers SD swaps, torn writes,
  // and firmware upgrades that changed the embedded copy or sidecar format.
  if (MIDAD_APP_SETTINGS.quranEnabled) {
    QuranBook::ensureExtracted();
  }

  // Give KOSync this unit's real identity before anything can sync. The library
  // defaults are the historical compile-time constants, identical on every
  // device; the serial is stable, unique, and the same string sent as the
  // reading-position deviceId.
  KOReaderSyncClient::setDeviceIdentity(FouladDeviceTracking::getSerialNumber(),
                                        gpio.deviceIsX3() ? "Xteink X3" : "Xteink X4");

  LOG_DBG("MAIN", "Fonts setup");
}

void setup() {
#ifndef SIMULATOR
  BoardConfig::holdPowerRails();
#endif

#ifdef ENABLE_SERIAL_LOG
#ifdef CROSSPOINT_WAIT_FOR_USB_SERIAL
  // Development builds preserve reliable early CDC logs; release builds let
  // enumeration proceed asynchronously so users do not pay this startup cost.
  delay(250);
#endif
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);  // This is a load-bearing 1. Do not modify.
#endif
#endif

  // TEMP diagnostic: arms the failed-allocation callback before anything else
  // in setup() can allocate. No-op unless X3_HEAP_TRACE is defined.
  HEAP_TRACE_BEGIN();

  HalSystem::begin();
  // checkPanic() clears the watchdog capture marker after a successful SD
  // dump, so retain the boot classification for the later activity route.
  const bool rebootedFromPanic = HalSystem::isRebootFromPanic();

  // Flash-persisted signal (otadata), not a one-boot event -- see
  // OtaRollbackDetection.h. Captured here, unconditionally, so it's available
  // before the routing chain below decides whether to act on it.
  std::string lastInvalidOtaDigestHex;
  const bool hasLastInvalidOtaPartition = captureLastInvalidOtaPartitionDigest(lastInvalidOtaDigestHex);

  // Read-and-clear so a panic later in setup() doesn't loop into silent reboot.
  // Bound the target range too — RTC_NOINIT memory is uninitialized on cold boot.
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);
  const uint32_t snapshotTarget =
      (isSilentReboot && silentRebootTarget <= SILENT_REBOOT_TARGET_MAX) ? silentRebootTarget : 0;
  const bool silentRebootLightOn = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_LIGHT_ON) != 0;
  silentRebootMagic = 0;
  silentRebootTarget = 0;
  gBootWasSilentRestart = isSilentReboot;
  silentRebootPayload = 0;

  gpio.begin();
#if MIDAD_TEST_HOOKS
  testhooks::begin();
#endif
  powerManager.begin();

  // First of two USB samples (second below, before display bring-up): the SOF
  // verdict needs two samples a frame apart, and it must be settled before the
  // first refresh — the boot paint's light-sleep slices would otherwise kill a
  // live CDC link whenever the charge-based check reads false (full battery,
  // data-only cable). See HalGPIO::pollUsbState().
  gpio.pollUsbState();

  // Light-sleep through the render task's e-ink BUSY wait (0.3-2 s of pure pin
  // polling) in short slices, waking exactly on the BUSY pin's completion level
  // (falls back to plain polling when WiFi/USB blocks light sleep)
  display.setBusyWaitSliceHook(
      [](int8_t busyPin, uint8_t busyLevel) { return powerManager.onEinkBusyWaitSlice(busyPin, busyLevel); });
  // Board TX-power ceiling. It can only be set once WiFi has started, so it is
  // applied on every STA/AP start rather than at each place that brings WiFi up.
  if (BoardConfig::ACTIVE.wifiMaxTxPower != 0) {
    const auto applyTxCap = [](arduino_event_id_t, arduino_event_info_t) {
      const esp_err_t err = esp_wifi_set_max_tx_power(static_cast<int8_t>(BoardConfig::ACTIVE.wifiMaxTxPower));
      if (err != ESP_OK) LOG_ERR("WIFI", "TX power cap failed: %d", err);
    };
    WiFi.onEvent(applyTxCap, ARDUINO_EVENT_WIFI_STA_START);
    WiFi.onEvent(applyTxCap, ARDUINO_EVENT_WIFI_AP_START);
  }

  const auto wakeupReason = gpio.getWakeupReason();
  // Sample the wake hold now — a click wake is released within milliseconds of
  // boot — but defer the sleep-or-boot decision until SETTINGS is loaded below:
  // click-to-wake is a setting, and an X4 battery power-off cuts all power, so
  // only SD state survives to the next boot.
  // The Metalio boots after the button is released, so it skips the check.
  const bool wakeHoldVerified = wakeupReason != HalGPIO::WakeupReason::PowerButton || BoardConfig::isMetalioEInk4() ||
                                gpio.verifyPowerButtonWakeup();

  // X4 Pro and X4 Classic both map BTN_UP to GPIO0 — an ESP32-S3 boot strap — so
  // gate recovery on the non-strap Down key (GPIO7) to avoid a stuck-in-recovery loop.
  const auto recoveryButton = (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? MappedInputManager::Button::Down
                                                                                     : MappedInputManager::Button::Up;
  // The Picco has no second app slot to flash into (partitions_picco.csv).
  const bool recoveryFirmwareMode = wakeupReason == HalGPIO::WakeupReason::PowerButton && !BoardConfig::isPaperMono() &&
                                    !BoardConfig::isPicco() && mappedInputManager.isPressed(recoveryButton);

  halTiltSensor.begin();
  halClock.begin();

#if FREEINK_DEVICE_X4 || FREEINK_DEVICE_X3
  LOG_INF("MAIN", "Hardware detect: %s", gpio.deviceIsX3() ? "X3" : "X4");
#else
  LOG_INF("MAIN", "Device: %s", BoardConfig::ACTIVE.name);
#endif

  // SD Card Initialization
  // We need 6 open files concurrently when parsing a new chapter
  if (!Storage.begin()) {
    LOG_ERR("MAIN", "SD card initialization failed");
    gpio.pollUsbState();  // settle the USB verdict before the error paint (see above)
    setupDisplayAndFonts(isSilentReboot);
    activityManager.goToFullScreenMessage("SD card error", EpdFontFamily::BOLD);
    return;
  }

  HalSystem::checkPanic();

  SETTINGS.loadFromFile();
  MIDAD_APP_SETTINGS.loadFromFile();

  // Midad's Arabic keyboard layer, through CrossPoint's generic keyboard
  // extension point. Until this call the keyboard is exactly upstream's.
  midad_arabic_keyboard::install();
  APP_STATE.loadFromFile();
  const bool isSleepWake = wakeupReason == HalGPIO::WakeupReason::PowerButton;
  const bool isPersistedSleepWake = isSleepWake && !APP_STATE.showBootScreen;

  if (recoveryFirmwareMode) {
    LOG_INF("MAIN", "Recovery firmware mode (%s + POWER held at boot)",
            (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? "DOWN" : "UP");
  }

  // Touch boards default the reader menu to the toolbar overlay instead of the
  // full-screen list. Seeded before the load: fromJson() falls back to the
  // in-memory value only when the file carries no readerMenuStyle key, so a
  // user's saved choice (either style) still wins.
  if (gpio.hasTouch()) {
    SETTINGS.readerMenuStyle = CrossPointSettings::READER_MENU_TOOLBAR;
  }
  SETTINGS.loadFromFile();
  MIDAD_APP_SETTINGS.loadFromFile();

  // Midad's Arabic keyboard layer, through CrossPoint's generic keyboard
  // extension point. Until this call the keyboard is exactly upstream's.
  midad_arabic_keyboard::install();

  // Midad's Apps tab and its actions, contributed through CrossPoint's generic
  // Settings extension provider (PR #3274). Until this call SettingsActivity
  // shows exactly upstream's built-in categories.
  registerMidadSettingsExtension();
  // Push the saved timezone's POSIX rule into the clock (migrating the legacy
  // UTC-offset setting on first boot after the update).
  timezones::applyToClock();
  RECENT_BOOKS.loadFromFile();
  GAME_SCORES.loadFromFile();
  TASBIH.loadFromFile();
  GYM_PLAN.loadFromFile();
  GYM_LOG.loadFromFile();
  I18N.setLanguage(static_cast<Language>(SETTINGS.language));
  KOREADER_STORE.loadFromFile();
  OPDS_STORE.loadFromFile();
  OPDS_TOKENS.loadFromFile();
  LCP_PASSPHRASES.loadFromFile();
  UITheme::getInstance().reload();
  ButtonNavigator::setMappedInputManager(mappedInputManager);
  pluginevents::refreshSubscriptions();
  // Seed the system clock from the battery-backed RTC: on RTC boards it is the
  // only real clock across power-off, and time() is what plugin event
  // timestamps, TLS and file dates read. Placed before trustedtime::init(),
  // whose floor restore vetoes a lagging RTC and restores the floor instead.
  struct tm rtcLocal;
  if (halClock.localTime(rtcLocal)) {
    // localTime() renders the RTC's UTC epoch under the TZ rule applied above,
    // so mktime() inverts it exactly (tm_isdst included).
    trustedtime::adopt(static_cast<int64_t>(mktime(&rtcLocal)));
    LOG_INF("CLK", "RTC clock read: %04d-%02d-%02d %02d:%02d", rtcLocal.tm_year + 1900, rtcLocal.tm_mon + 1,
            rtcLocal.tm_mday, rtcLocal.tm_hour, rtcLocal.tm_min);
  }
  // Restore the monotonic clock floor before anything reads time() (event
  // timestamps, loan-expiry checks).
  trustedtime::init();
  bleturner::begin(pageturner::host, SETTINGS.ble);

  // Brightness and warmth are always restored. A normal wake starts with the
  // light off unless Restore Light on Wake is enabled; silent maintenance
  // reboots replay the live state captured at restart, so they neither go dark
  // nor light up against the user's wake preference. A slide switch bound to
  // the light decides it from its position instead.
  const bool restoreLightOn = isSilentReboot ? silentRebootLightOn
                              : slideSwitchOwnsLight()
                                  ? gpio.isToggleSwitchOn()
                                  : (SETTINGS.frontlightOn != 0 && SETTINGS.frontlightRestoreOnWake != 0);
  Frontlight.begin(SETTINGS.frontlightBrightness, SETTINGS.frontlightWarmth, restoreLightOn);

  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
      // With Short Power Button Press = Sleep, a single click wakes on any
      // device; otherwise the button must still be held (ghost-wake debounce).
      // Picco: plugging in USB pulses the wake line; power on, as stock does.
      if (!wakeHoldVerified && SETTINGS.shortPwrBtn != CrossPointSettings::SHORT_PWRBTN::SLEEP &&
          !(FREEINK_DEVICE_PICCO && gpio.isUsbConnected())) {
        LOG_DBG("MAIN", "Power-button wake not held through verification, sleeping");
        Storage.prepareForDeepSleep();
        powerManager.startDeepSleep(gpio);
      }
      wakePowerReleasePending = true;
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      // Most devices return to sleep after a USB-powered cold boot.
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
#if FREEINK_DEVICE_X4PRO || FREEINK_DEVICE_X4CLASSIC || FREEINK_DEVICE_PAPERMONO || FREEINK_DEVICE_EEGO_A4 || \
    FREEINK_DEVICE_METALIO_EINK4 || FREEINK_DEVICE_PICCO
      // X4 Pro must stay awake so USB Serial/JTAG remains available after leaving
      // USB Drive and reconnecting the cable. Paper Mono has no armable GPIO wake
      // (its button is behind the PMIC). Metalio also needs native USB available
      // after a USB-powered boot, as does the Picco. EEGO A4's post-flash reset reads as
      // POWERON (native-USB), so a flash would otherwise be misclassified as a
      // USB-power cold boot and sleep. Sleeping any of these here would strand
      // the device in a USB-replug boot loop (or sleep right after a flash).
      break;
#else
      Storage.prepareForDeepSleep();
      powerManager.startDeepSleep(gpio);
      break;
#endif
    case HalGPIO::WakeupReason::AfterFlash:
      // After flashing, just proceed to boot
    case HalGPIO::WakeupReason::Other:
    default:
      break;
  }

  LOG_DBG("MAIN", "Starting CrossPoint version %s", CROSSPOINT_VERSION);
  {
    // Record what the loaded auto-sleep timeout actually resolves to -- separates "the
    // saved setting is wrong" from "the setting is right but something keeps resetting
    // the inactivity timer" for a user reporting auto-sleep never triggers.
    char buf[96];
    snprintf(buf, sizeof(buf), "%lu boot sleepTimeoutMinutes=%u sleepTimeoutMs=%lu", millis(),
             (unsigned)SETTINGS.sleepTimeoutMinutes, SETTINGS.getSleepTimeoutMs());
    SleepDiagLog::append(buf);
  }

  // Apply a switch moved during sleep before the first paint, so the wake
  // screen does not draw in the old night mode and then repaint.
  handleSlideSwitch();

  // Resolve the single boot-presentation decision. Skipping the splash also
  // skips the panel-clearing pass and the X3 initial-full-sync arming (see
  // HalDisplay::begin), so the first paint is FAST_REFRESH (~500ms) over the
  // retained frame and input dispatches against a visible UI.
  // Only a verified deep-sleep wake may use the one-shot persisted flag.
  // Otherwise a stale flag could suppress the splash on a cold boot.
  const BootResume resume = isSilentReboot         ? BootResume::Silent
                            : isPersistedSleepWake ? BootResume::SplashlessWake
                                                   : BootResume::Splash;
  bool allowFastInitialReaderRefresh = false;
  bool needsWakeRefresh = false;

  // Second USB sample (first one right after powerManager.begin()): settles the
  // SOF host-link verdict before the first refresh can slice-sleep.
  gpio.pollUsbState();

  // The OTA boot targets only ever paint the update screen and then restart again --
  // every exit path out of OtaUpdateActivity ends in a reboot (success restarts into
  // the new firmware, back-out goes through onExit's silentRestart) -- so no reader
  // font loaded on this boot could ever be used. Skip that work to shorten the wait
  // between pressing "Check for updates" and the first OTA paint. Guarded on the two
  // routing conditions checked ahead of the OTA branch below, so a panic reboot or a
  // recovery-mode boot that happens to carry an OTA target still gets full fonts.
  const bool otaBoot =
      resume == BootResume::Silent && !recoveryFirmwareMode && !HalSystem::isRebootFromPanic() &&
      (snapshotTarget == SILENT_REBOOT_TARGET_OTA_CHECK || snapshotTarget == SILENT_REBOOT_TARGET_OTA_INSTALL);

  setupDisplayAndFonts(resume != BootResume::Splash, otaBoot);

#ifdef TLS_HEAP_MEASURE_HARNESS
  // Debug-only entry point (default_tls_measure env, see platformio.ini):
  // this build exists only to run the TLS heap measurement harness, so it
  // bypasses the normal home/reader/OTA routing below entirely.
  activityManager.replaceActivity(std::make_unique<TlsHeapMeasureActivity>(renderer, mappedInputManager));
  activityManager.requestUpdateAndWait();
  return;
#endif

  switch (resume) {
    case BootResume::Silent:
      // Splash skipped: the routing block below picks the target activity; the
      // panel keeps showing the pre-reboot popup until that first paint lands.
      break;
    case BootResume::SplashlessWake:
      // One-shot flag: re-arm the splash for the next ordinary boot. Save
      // before any painting so a hang in the blocking paint path can't strand
      // us in a splashless-with-no-frame loop on the next boot.
      APP_STATE.showBootScreen = true;
      APP_STATE.saveToFile();
      if (Storage.exists(SLEEP_FRAME_FILE) && loadSleepFrameBuffer()) {
        if (gpio.deviceIsX3()) {
          // begin() clears the X3 controller RAM, so restore the saved frame as
          // the baseline for the first reader paint without refreshing the panel.
          renderer.cleanupGrayscaleWithFrameBuffer();
          allowFastInitialReaderRefresh = true;
        }
      } else {
        // Clean the retained sleep image as part of the first Home paint.
        needsWakeRefresh = true;
      }
      break;
    case BootResume::Splash:
      activityManager.goToBoot();
      break;
  }

  // Output polarity is resolved per render by ActivityManager (night mode
  // inverts only the reading surfaces), so nothing to restore here.

  if (recoveryFirmwareMode) {
    // Skip normal home/reader routing: jump straight into the SD firmware picker.
    activityManager.replaceActivity(
        std::make_unique<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/true));
  } else if (rebootedFromPanic) {
    // If we rebooted from a panic, go to crash report screen to show the panic info
    activityManager.goToCrashReport();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_READER &&
             !APP_STATE.openEpubPath.empty()) {
    activityManager.goToReader(APP_STATE.openEpubPath);
  } else if (resume == BootResume::Silent &&
             (snapshotTarget == SILENT_REBOOT_TARGET_OTA_INSTALL || snapshotTarget == SILENT_REBOOT_TARGET_OTA_CHECK)) {
    // Land straight back in the OTA screen on this freshly-booted (unfragmented)
    // heap: OTA_CHECK is the flow's entry point (Home/Settings reboot before even
    // checking), OTA_INSTALL means the user already confirmed the update before
    // the reboot, so auto-install is armed -- see silentRestartToOtaCheck() /
    // silentRestartToOtaInstall().
    //
    // Gated on OtaRollbackRecoveryPlan: if the bootloader has ever rolled back to
    // an OTA slot the user hasn't explicitly acknowledged, this specific entry
    // point is blocked in favor of OtaRollbackRecoveryActivity -- see
    // OtaRollbackRecoveryPlan.h. Every other branch in this chain is untouched.
    if (hasLastInvalidOtaPartition &&
        planOtaRollbackRecovery(hasLastInvalidOtaPartition,
                                lastInvalidOtaDigestHex == APP_STATE.acknowledgedOtaRollbackDigestHex) ==
            OtaRollbackRecoveryPlan::EnterRestrictedRecovery) {
      activityManager.replaceActivity(
          std::make_unique<OtaRollbackRecoveryActivity>(renderer, mappedInputManager, lastInvalidOtaDigestHex));
    } else {
      activityManager.replaceActivity(std::make_unique<OtaUpdateActivity>(
          renderer, mappedInputManager, /*autoInstall=*/snapshotTarget == SILENT_REBOOT_TARGET_OTA_INSTALL));
    }
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_FILE_TRANSFER) {
    // Same fresh-heap treatment as OTA: the web server needs large contiguous
    // allocations for the WiFi driver and TCP buffers, and a fragmented heap
    // makes page loads crawl. Settings reboots here before starting it.
    activityManager.goToFileTransfer();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_APPS) {
    // Return-to-caller: the Bluetooth screen reboots here rather than restoring
    // WiFi in place, so the user lands back in Apps on a clean heap.
    activityManager.goToApps();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_PAIRING) {
    // Phone asked the reader to sign in (BLE account.register). The pairing code
    // is generated and displayed here, on the panel -- it is never carried over
    // BLE, so a peripheral impersonating this reader cannot mint one.
    activityManager.goToPairing();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_BLUETOOTH) {
    // A WiFi service was closed from the phone; hand the radio back to BLE so the
    // next service can be chosen -- see silentRestartToBluetooth().
    activityManager.goToBluetooth();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_LOGOUT) {
    // Fresh heap for the sign-out handshake -- see silentRestartToLogout().
    activityManager.goToLogout();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_FOULAD_EBOOKS) {
    // Same fresh-heap treatment: OPDS browsing stacks WiFi + feed parsing +
    // cover download/decode allocations; started from a fragmented session
    // heap it aborted with OOM twice on-device (crash reports 7 and 8).
    activityManager.goToFouladEbooks();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_GYM) {
    // Return-to-caller: Gym catalog/asset sync reboots here instead of Home
    // so the user lands back in the Gym app they were actually using.
    activityManager.goToGym();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_SETTINGS) {
    // Return-to-caller: the font download store reboots here instead of Home.
    activityManager.goToSettings();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_DICTIONARY) {
    // Return-to-caller: the dictionary download store reboots here instead of Home.
    activityManager.goToDictionary();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_JOIN_NETWORK) {
    // Rebooted on the way *into* File Transfer > Join Network for a fresh heap;
    // resume that flow directly instead of landing on home.
    activityManager.goToJoinNetwork();
  } else if (resume == BootResume::Silent) {
    // target == home (or reader with no open book): land on home — don't fall
    // through to the sleep-wake "resume reader" logic, which fires on stale
    // openEpubPath + lastSleepFromReader from a prior session.
    activityManager.goHome();
  } else if (APP_STATE.openEpubPath.empty() || !APP_STATE.lastSleepFromReader ||
             mappedInputManager.isPressed(MappedInputManager::Button::Back) || APP_STATE.readerActivityLoadCount > 0) {
    // Boot to home screen if no book is open, last sleep was not from reader, back button is held, or reader activity
    // crashed (indicated by readerActivityLoadCount > 0)
    activityManager.goHome(HomeMenuItem::NONE, needsWakeRefresh);
  } else {
    // Clear app state to avoid getting into a boot loop if the epub doesn't load
    const auto path = APP_STATE.openEpubPath;
    APP_STATE.openEpubPath = "";
    APP_STATE.readerActivityLoadCount++;
    APP_STATE.saveToFile();
    activityManager.goToReader(path, allowFastInitialReaderRefresh);
  }

  if (resume == BootResume::Silent) {
    // Block until the first paint physically completes. refreshDisplay()
    // waits on the panel BUSY pin so when this returns the user can see the
    // new activity. Without the wait, an edge captured by gpio.update()
    // during boot dispatches against an invisible Home and the default
    // selectorIndex=0 opens the most-recent book.
    activityManager.requestUpdateAndWait();
    // Absorb any button held at this point into currentState as a non-edge:
    // two gpio.update() calls separated by > InputManager's 5ms debounce
    // transition the held bit through lastDebounceTime into currentState
    // without setting pressedEvents, so the first loop()'s own gpio.update()
    // sees state == currentState and emits nothing.
    gpio.update();
    delay(10);
    gpio.update();
  }

  allowSleepAt = millis() + 2000;
}

// delay() counts ticks, and the tick stops while onEinkBusyWaitSlice() light-sleeps
// the chip (millis() is RTC-corrected on wake; the tick is not). A delay(10) mid-refresh
// would stretch to ~210 ms and starve button sampling. millis() stays honest.
static void delayWallClock(const unsigned long ms) {
  const unsigned long deadline = millis() + ms;
  while (static_cast<long>(millis() - deadline) < 0) {
    vTaskDelay(1);
  }
}

void loop() {
  static unsigned long maxLoopDuration = 0;
  const unsigned long loopStartTime = millis();
  static unsigned long lastMemPrint = 0;
  unsigned long lastHeapSample = 0;

  gpio.setSharedConfirmPowerShortPressEmitsPower(SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
  mappedInputManager.update();

  // Bluetooth page turner, before the USB drive's early return: a card handed to USB stops the radio
  // before anything else.
  bleturner::Scene scene{};
  // Home counts only for builds whose radio may start there (the S3 profile, RadioPolicy.h).
  const bool homeShown = activityManager.isForegroundHomeShown();
  const bool remoteContext = activityManager.isRemoteReaderContext();
  scene.where = remoteContext ? bleturner::Where::Reader
                : homeShown   ? bleturner::Where::Home
                              : bleturner::Where::Elsewhere;
  scene.visit = activityManager.visit();
  scene.pageShown = homeShown || remoteContext;
  scene.storageBusy = activityManager.requiresExclusiveStorageLoop();
  scene.wifiOn = WiFi.getMode() != WIFI_MODE_NULL;
  const bool remoteActed = bleturner::tick(scene);

  if (activityManager.requiresExclusiveStorageLoop()) {
    // USB Drive handed the raw SD card to the host. Do not run screenshots,
    // sleep, shortcuts, or normal navigation while its filesystem is detached.
    activityManager.loop();
    if (activityManager.preventAutoSleep()) {
      powerManager.setPowerSaving(false);
      delay(10);
    } else {
      // No host is active, so a slower loop is safe. The activity itself times
      // out the raw-storage handoff rather than entering deep sleep detached.
      powerManager.setPowerSaving(true);
      delay(50);
    }
    return;
  }

  // After the exclusive-storage return: it saves settings to the SD card.
  handleSlideSwitch();
  halTiltSensor.update(SETTINGS.tiltPageTurn, SETTINGS.orientation, activityManager.isReaderActivity());

#ifdef SIMULATOR
  // The simulator's S key requests a simulated deep sleep (see the simulator
  // library's HalGPIO); the firmware has to consume it -- exercises the real
  // SleepActivity render path on the desktop.
  if (gpio.consumeSimulatorSleepRequest()) {
    enterDeepSleep();
  }
#endif
  // Under the render lock, so a step never overlaps the themes' gauge reads.
  static bool gaugeCapacityPending = true;
  if (gaugeCapacityPending) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) gaugeCapacityPending = BatteryMonitor::loadDesignCapacity();
  }

  renderer.setFadingFix(SETTINGS.fadingFix);
  // Applied per tick like fadingFix, so flipping the toggle inverts the very
  // next refresh -- including the settings screen itself.
  renderer.setDarkMode(SETTINGS.darkModeEnabled != 0);

  // Sampled every second and unconditionally -- the LOG_INF below is gated on a
  // serial connection and a 10s interval, so on a device in someone's hands it never
  // runs, which is exactly the device whose crash report needs the number.
  if (millis() - lastHeapSample >= 1000) {
    HalSystem::noteHeap(ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    lastHeapSample = millis();
  }

#ifndef SIMULATOR
  // Midad BLE peripheral (phone control -- see docs/ble-module-tasks.md's device state
  // machine): only ever runs while BluetoothActivity is on screen (isUserRequested(),
  // set by that activity's onEnter()/onExit() -- BLE-R2 correction 2 moved this off a
  // persisted "keep BLE running in the background" setting; NimBLE's ~57-58KB resident
  // cost was competing with every other screen's own heap needs, see the Settings-
  // screen OOM abort this correction was written in response to) AND WiFi is
  // definitively off (the doc's mutual-exclusion design; checking WiFi.getMode() here
  // rather than hooking every WiFi-activation call site catches all of them uniformly)
  // AND not the reader (Reading state is reserved for Phase 4's BLE-central page-
  // turner). begin()/end() are cheap no-ops when already in the right state, so
  // polling this every tick is fine -- BlePeripheral.begin() itself enforces the heap
  // gate and cool-down.
  const bool bleAllowedNow =
      BlePeripheral.isUserRequested() && WiFi.getMode() == WIFI_MODE_NULL && !activityManager.isReaderActivity();
  if (bleAllowedNow) {
    BlePeripheral.begin();
  } else if (BlePeripheral.isActive()) {
    BlePeripheral.end();
  }
  // A request that the gate refuses used to be completely silent: the diagnostic
  // below only fires when bleAllowedNow CHANGES, and a refusal that holds from the
  // first tick never changes. That is what a user sees as "Starting Bluetooth..."
  // with nothing in the log at all. Latched on the reason so it says why once,
  // rather than every tick.
  {
    static int lastBlockReason = -1;
    const int reason = !BlePeripheral.isUserRequested()     ? 0
                       : WiFi.getMode() != WIFI_MODE_NULL   ? 1
                       : activityManager.isReaderActivity() ? 2
                                                            : 0;
    if (reason != lastBlockReason) {
      if (reason == 1) {
        LOG_ERR("BLEDIAG", "BLE requested but refused: WiFi is up (mode=%d); it must be off",
                static_cast<int>(WiFi.getMode()));
      } else if (reason == 2) {
        LOG_ERR("BLEDIAG", "BLE requested but refused: reader activity is active");
      }
      lastBlockReason = reason;
    }
  }
  BlePeripheral.poll();
  BleCommandDispatcher::pump();
  BleWifiScanCache::tick();
  BleWifiAutoConnectCache::tick();

  // Diagnostics + repaint nudge. The "BT" indicator in BaseTheme::drawHeader() reads
  // live BlePeripheral state, but e-ink screens don't repaint on a timer -- without an
  // explicit nudge here, a header already on screen when the radio finishes starting
  // (or stops) would sit stale until some unrelated repaint happened to occur.
  //
  // BleDiagLog is best-effort, not guaranteed: RollingSdLog::append() silently skips
  // the write below RollingSdLog::MIN_SAFE_HEAP_BYTES (32 KB) free heap, and NimBLE's
  // own resident cost can leave less than that free while BLE is up -- an Off ->
  // Advertising transition right after a successful begin() may not actually reach
  // /debug_log.txt. LOG_DBG alongside it is serial-only and stripped from RC builds
  // (LOG_LEVEL=1), so it doesn't fill that gap either. Not solved here: a low-heap
  // transition may simply go unlogged to SD. See BleDiagLog.h.
  static bool lastBleAllowedNow = false;
  if (bleAllowedNow != lastBleAllowedNow) {
    LOG_DBG("BLEDIAG", "bleAllowedNow %d -> %d (userRequested=%d wifiMode=%d isReader=%d)", lastBleAllowedNow,
            bleAllowedNow, BlePeripheral.isUserRequested(), static_cast<int>(WiFi.getMode()),
            activityManager.isReaderActivity());
    lastBleAllowedNow = bleAllowedNow;
  }
  static BlePeripheralManager::State lastBleDiagState = BlePeripheralManager::State::Off;
  static unsigned long lastBleRefusalLogMs = 0;
  const auto bleStateNow = BlePeripheral.state();
  if (bleStateNow != lastBleDiagState) {
    static const char* const kBleStateNames[] = {"off", "advertising", "connected", "paused_low_memory"};
    char bleBuf[96];
    snprintf(bleBuf, sizeof(bleBuf), "state %s -> %s, free heap=%u (gate=%u, floor=%u)",
             kBleStateNames[static_cast<int>(lastBleDiagState)], kBleStateNames[static_cast<int>(bleStateNow)],
             static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(BlePeripheralManager::kHeapGateBytes),
             static_cast<unsigned>(BlePeripheralManager::kRunningFloorBytes));
    BleDiagLog::append(bleBuf);
    LOG_DBG("BLEDIAG", "%s", bleBuf);
    lastBleDiagState = bleStateNow;
    activityManager.requestUpdate();
  } else if (bleAllowedNow && bleStateNow == BlePeripheralManager::State::Off &&
             millis() - lastBleRefusalLogMs >= 60000) {
    // Wanted to run for at least 60s straight but hasn't -- one line per minute while
    // stuck, not every tick, so this doesn't flood the shared log.
    lastBleRefusalLogMs = millis();
    char bleBuf[96];
    snprintf(bleBuf, sizeof(bleBuf), "still off after wanting to start: free heap=%u (gate=%u)",
             static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(BlePeripheralManager::kHeapGateBytes));
    BleDiagLog::append(bleBuf);
    LOG_DBG("BLEDIAG", "%s", bleBuf);
  }
#endif

  // The ROM console does not depend on Arduino USB CDC's connection state.
  if ((Serial || FREEINK_LOG_TRANSPORT == FREEINK_LOG_TRANSPORT_ROM_PRINTF) && millis() - lastMemPrint >= 10000) {
    const auto heap = HalMemory::getInternalHeap();
    LOG_INF("MEM", "Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes", heap.freeBytes,
            heap.totalBytes, heap.minFreeBytes, heap.largestBlockBytes);
#ifdef BOARD_HAS_PSRAM
    const auto psram = HalMemory::getPsramHeap();
    LOG_INF("MEM", "PSRAM: Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes",
            psram.freeBytes, psram.totalBytes, psram.minFreeBytes, psram.largestBlockBytes);
#endif
    lastMemPrint = millis();
  }

  // Handle incoming serial commands,
  // nb: we use logSerial from logging to avoid deprecation warnings
  if (logSerial.available() > 0) {
    String line = logSerial.readStringUntil('\n');
    if (line.startsWith("CMD:")) {
      String cmd = line.substring(4);
      cmd.trim();
      bool handled = true;
      if (cmd == "SCREENSHOT") {
        const uint32_t bufferSize = display.getBufferSize();
        logSerial.printf("SCREENSHOT_START:%d\n", bufferSize);
        uint8_t* buf = display.getFrameBuffer();
        logSerial.write(buf, bufferSize);
        logSerial.printf("SCREENSHOT_END\n");
        // BLE_STATUS/RESTART: permanent debug tooling alongside SCREENSHOT above,
        // added for inspecting BLE lifecycle state without physical button presses/
        // screen navigation -- same rationale (device-side testing that doesn't need
        // eyes on the e-ink panel or a phone in hand). No BLE_ON/BLE_OFF here on
        // purpose (BLE-R2 correction 4): the whole point of screen-scoped BLE is that
        // BluetoothActivity's onEnter()/onExit() are the ONLY place the radio is ever
        // requested -- a serial command that could drive setUserRequested()
        // independently of that screen would be exactly the background-BLE footgun
        // this design exists to close off.
      } else if (cmd == "BLE_STATUS") {
#ifndef SIMULATOR
        char advName[24];
        BlePeripheralManager::getAdvertisedName(advName, sizeof(advName));
        logSerial.printf(
            "BLE_STATUS: userRequested=%d activity=%s wifiMode=%d isReader=%d freeHeap=%u maxAlloc=%u gate=%u "
            "floor=%u bleState=%d name=%s bonds=%d\n",
            BlePeripheral.isUserRequested(), activityManager.currentActivityDebugName(),
            static_cast<int>(WiFi.getMode()), activityManager.isReaderActivity(),
            static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()),
            static_cast<unsigned>(BlePeripheralManager::kHeapGateBytes),
            static_cast<unsigned>(BlePeripheralManager::kRunningFloorBytes), static_cast<int>(BlePeripheral.state()),
            advName, BlePeripheralManager::getBondCount());
#endif
      } else if (cmd == "BLE_CLEAR_BONDS") {
#ifndef SIMULATOR
        // Debug tooling only, same rationale as BLE_STATUS above: exercises the
        // "forget device, re-pair from scratch" path from a USB test harness without
        // needing OS-level "forget this device" UI on the central side.
        const bool cleared = BlePeripheralManager::clearAllBonds();
        logSerial.printf("BLE_CLEAR_BONDS: %s, bonds=%d\n", cleared ? "ok" : "failed",
                         BlePeripheralManager::getBondCount());
#endif
      } else if (cmd == "RESTART") {
        // Lets a scripted USB test harness reboot the device to exercise boot-path
        // behavior (e.g. the boot-time BLE session) without physical access.
        // ESP.restart() is normally reserved for recovery paths (see CLAUDE.md), but a
        // serial debug command is an explicit operator request, same as the power
        // button.
        logSerial.printf("RESTART: rebooting now\n");
        logSerial.flush();
        ESP.restart();
#if MIDAD_TEST_HOOKS
      } else if (testhooks::handleCommand(cmd.c_str())) {
        // STATE / PRESS / GOTO / OPEN for scripts/device_test/
#endif
      } else {
        handled = false;
      }
      // Raw print, not LOG_*: debugging_monitor.py keys on this ack to report
      // command success, so it must survive LOG_LEVEL=0 builds. Commands
      // compiled out of this build report unknown.
      logSerial.printf(handled ? "CMDACK:%s\n" : "CMDERR:unknown:%s\n", cmd.c_str());
    }
  }

  // Check for any user activity (button press or release) or active background work
  static unsigned long lastActivityTime = millis();
  const bool anyPressed = gpio.wasAnyPressed();
  const bool anyReleased = gpio.wasAnyReleased();
  const bool touchActivity = gpio.wasTouchActivity();
  const bool tiltActivity = halTiltSensor.hadActivity();
  bool blockedByActivity = activityManager.preventAutoSleep();
#if MIDAD_TEST_HOOKS
  blockedByActivity = blockedByActivity || testhooks::keepAwake();
#endif
  if (anyPressed || anyReleased || touchActivity || tiltActivity || remoteActed || blockedByActivity) {
    lastActivityTime = millis();         // Reset inactivity timer
    powerManager.setPowerSaving(false);  // Restore normal CPU frequency on user activity

    // A user report of "auto-sleep never triggers" is otherwise unreproducible off-device
    // (no serial cable in hand) -- log which condition(s) actually kept resetting the
    // timer, throttled so a stuck/noisy button doesn't spam the bounded log every loop.
    static unsigned long lastSleepDiagLogMs = 0;
    const unsigned long nowMs = millis();
    if (nowMs - lastSleepDiagLogMs >= 3000) {
      lastSleepDiagLogMs = nowMs;
      char buf[160];
      snprintf(buf, sizeof(buf), "%lu pressed=%d released=%d touch=%d tilt=%d activityBlock=%d activity=%s", nowMs,
               anyPressed, anyReleased, touchActivity, tiltActivity, blockedByActivity,
               blockedByActivity ? activityManager.currentActivityDebugName() : "-");
      SleepDiagLog::append(buf);
    }
  }

  // Periodic battery/WiFi/CPU-frequency breadcrumb, independent of the sleep-diag
  // block above (which only fires on activity) -- a "battery drains fast" report has
  // no serial cable to show us whether the radio was left on or the CPU stuck at full
  // frequency; sampled every 5 minutes so a long session doesn't crowd out other
  // subsystems' entries in the shared debug log (DebugLog::MAX_LINES) in minutes.
  {
    static unsigned long lastBatteryDiagLogMs = 0;
    const unsigned long nowMs = millis();
    if (nowMs - lastBatteryDiagLogMs >= 300000) {
      lastBatteryDiagLogMs = nowMs;
      char buf[160];
      snprintf(buf, sizeof(buf), "%lu battery=%u%% wifiMode=%d wifiStatus=%d powerSaving=%d activity=%s", nowMs,
               powerManager.getBatteryPercentage(), static_cast<int>(WiFi.getMode()), static_cast<int>(WiFi.status()),
               millis() - lastActivityTime >= HalPowerManager::IDLE_DOWNCLOCK_MS,
               activityManager.currentActivityDebugName());
      BatteryDiagLog::append(buf);
    }
  }

  // Same cadence/rationale as the battery breadcrumb above, for the main loop task's own
  // stack margin -- see StackDiagLog.h.
  {
    static unsigned long lastStackDiagLogMs = 0;
    const unsigned long nowMs = millis();
    if (nowMs - lastStackDiagLogMs >= 300000) {
      lastStackDiagLogMs = nowMs;
      StackDiagLog::append("main", uxTaskGetStackHighWaterMark(nullptr));
    }
  }

  // Let wake continue as soon as its hold has been verified. The release can
  // arrive after setup, so consume that one input frame rather than making it
  // a page turn, refresh, or other short power-button action.
  if (wakePowerReleasePending && !gpio.isPressed(HalGPIO::BTN_POWER)) {
    wakePowerReleasePending = false;
    return;
  }

  static bool screenshotButtonsReleased = true;
  static bool screenshotComboActive = false;
  if (gpio.isPressed(HalGPIO::BTN_POWER) && gpio.isPressed(HalGPIO::BTN_DOWN)) {
    screenshotComboActive = true;
    if (screenshotButtonsReleased) {
      screenshotButtonsReleased = false;
      {
        RenderLock lock;
        ScreenshotUtil::takeScreenshot(renderer);
      }
    }
    return;
  }
  if (screenshotComboActive) {
    if (gpio.isPressed(HalGPIO::BTN_POWER)) return;
    if (gpio.wasReleased(HalGPIO::BTN_POWER)) {
      screenshotButtonsReleased = true;
      screenshotComboActive = false;
      return;
    }
    screenshotButtonsReleased = true;
    screenshotComboActive = false;
  }

  // Drive X4 Pro's power-button gesture for this frame: a short click is
  // deferred until the frontlight double-click window resolves, so a
  // configured short-power action (below) never fires ahead of a second
  // click that should instead toggle the frontlight. No-op on other boards.
  mappedInputManager.updateX4ProPowerGesture();

  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
  if (sleepTimeoutMs > 0 && millis() - lastActivityTime >= sleepTimeoutMs) {
    LOG_DBG("SLP", "Auto-sleep triggered after %lu ms of inactivity", sleepTimeoutMs);
    enterDeepSleep(true);
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // A hold that woke the device must be released before it can count as a new
  // in-app long press. Otherwise a user who keeps holding after wake would put
  // the device straight back to sleep once allowSleepAt expires.
  static bool powerReleasedSinceWake = false;
  if (!gpio.isPressed(HalGPIO::BTN_POWER)) powerReleasedSinceWake = true;

  // On X4 Pro with SLEEP, a press still within the click window is a
  // double-click candidate — let it be released and evaluated above instead
  // of sleeping on button-down.
  const bool x4ProDoubleClickPwrLight = BoardConfig::isX4Pro() && SETTINGS.doubleClickPwrLight;
  const bool x4ProAwaitingClickWindow = x4ProDoubleClickPwrLight &&
                                        SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP &&
                                        gpio.getPowerButtonHeldTime() <= X4PRO_POWER_CLICK_MAX_HOLD_MS;

  if (!x4ProAwaitingClickWindow && powerReleasedSinceWake && millis() >= allowSleepAt &&
      gpio.isPressed(HalGPIO::BTN_POWER) && gpio.getPowerButtonHeldTime() > SETTINGS.getPowerButtonDuration()) {
    // If the screenshot combination is potentially being pressed, don't sleep
    if (gpio.isPressed(HalGPIO::BTN_DOWN)) {
      return;
    }
    LOG_DBG("MAIN", "Power button held %lums, sleeping", gpio.getPowerButtonHeldTime());
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

#if FREEINK_DEVICE_PAPERMONO
  // Paper Mono reports the PMIC power button as a one-tick click, so the held
  // path above cannot fire. With the default Ignore action, retain the normal
  // power-button meaning and shut down; explicit alternate bindings still win.
  if ((SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP ||
       SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::IGNORE) &&
      millis() >= allowSleepAt && mappedInputManager.wasReleased(MappedInputManager::Button::Power)) {
    enterDeepSleep();
    return;
  }
#endif

  // Refresh screen when power button is short-pressed with FORCE_REFRESH setting.
  if (mappedInputManager.homeButtonAction() == HomeButtonAction::ToggleFrontlight) {
    toggleFrontlight();
  }
  if (mappedInputManager.homeButtonAction() == HomeButtonAction::Refresh ||
      (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH &&
       mappedInputManager.wasShortPowerClick())) {
    LOG_DBG("MAIN", "Manual screen refresh triggered");
    if (!activityManager.handleForcedRefresh()) {
      RenderLock lock;
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
  }

  // Refresh the battery icon when USB is plugged or unplugged.
  // Placed after sleep guards so we never queue a render that won't be processed.
  // Not while reading: there a repaint is a full page re-render (visible
  // flash, the AA pass re-running, and a frontlight dip under the refresh
  // load); the reader's status bar picks the charging state up on the next
  // page turn instead.
  if (gpio.wasUsbStateChanged() && !activityManager.isReaderActivity()) {
    activityManager.requestUpdate();
  }

  const unsigned long activityStartTime = millis();
  activityManager.loop();
  const unsigned long activityDuration = millis() - activityStartTime;

  // Body complete: releases the slice hook's yield (see onEinkBusyWaitSlice).
  powerManager.noteMainLoopIteration();

  const unsigned long loopDuration = millis() - loopStartTime;
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

  bool skipLoopDelay = false;
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) {
      // Let rendering advance without treating lock contention as idle.
      delay(10);
      return;
    }
    skipLoopDelay = activityManager.skipLoopDelay();
  }

  // Add delay at the end of the loop to prevent tight spinning
  // When an activity requests skip loop delay (e.g., webserver running), use yield() for faster response
  // Otherwise, use longer delay to save power
  if (skipLoopDelay) {
    powerManager.setPowerSaving(false);  // Make sure we're at full performance when skipLoopDelay is requested
    yield();                             // Give FreeRTOS a chance to run tasks, but return immediately
  } else {
    // NEVER downclock or light-sleep while BLE is up: HalPowerManager's low-power CPU
    // frequency (and light sleep, which stops the clock even harder) is below what
    // Espressif requires for BLE RF -- the controller keeps reporting advertising-active
    // while physically transmitting nothing at that frequency. A device would work fine
    // while the user is actively pressing buttons and silently go dark to real scanners
    // the moment it idles without this check.
#ifndef SIMULATOR
    const bool blePreventsLowPower = BlePeripheral.isActive() || pageturner::holdsCpu.load();
#else
    const bool blePreventsLowPower = pageturner::holdsCpu.load();
#endif
    const unsigned long idleMs = millis() - lastActivityTime;
    if (idleMs >= HalPowerManager::IDLE_LIGHT_SLEEP_MS) {
      // Idle: light-sleep between input polls instead of busy-delaying (same poll cadence).
      // Race-to-sleep: run the brief wake windows at normal clock, not LOW_POWER_FREQ.
      // The board's sleep-floor current is paid per-millisecond regardless of CPU
      // speed, so finishing the per-wake work ~16x faster and returning to sleep
      // costs less charge than stretching the window at 10 MHz (measured at 10 MHz:
      // 8.8 mA for 4.5 ms per wake). The downclock below only serves the pre-sleep
      // 100 Hz delay-poll phase. The lightSleep()-rejected fallback delay() then
      // also runs at normal clock, but that only happens when USB (externally
      // powered), WiFi, or a render Lock (full speed wanted anyway) is active.
      powerManager.setPowerSaving(false);
      if (blePreventsLowPower || gpio.isDebouncePending()) {
        // A raw button-state change is mid-debounce: commitment needs a second
        // matching sample, so poll again quickly instead of sleeping a slice —
        // a tap shorter than the 50 ms cadence would otherwise land in a single
        // sample and be dropped, and every press would commit a slice late.
        delayWallClock(10);
      } else if (!powerManager.lightSleep(gpio)) {
        // Light sleep declined = a render Lock, USB, or WiFi is active — the
        // chip is at full clock anyway, so poll at 100 Hz. A 50 ms cadence
        // here dropped sub-slice power taps (a press needs two samples >=5 ms
        // apart to commit), which made short-press sleep flaky during renders
        // — exactly when a render Lock forces this fallback.
        delayWallClock(10);
      }
    } else {
      // Response window after recent input: keep 100 Hz polling for snappy interaction,
      // but downclock once rapid-input bursts have settled — renders re-raise the clock
      // via HalPowerManager::Lock, so full speed only serves loop bookkeeping here
      if (!blePreventsLowPower && idleMs >= HalPowerManager::IDLE_DOWNCLOCK_MS) {
        powerManager.setPowerSaving(true);
      }
      delayWallClock(10);
    }
  }
}
