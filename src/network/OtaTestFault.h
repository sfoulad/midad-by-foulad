#pragma once

// Fault injection for the update-survivability matrix (docs/update-survivability-gate.md):
// parks an OTA install at a power-loss stage so the bench can hard-reset the chip
// there (US-10), or drops WiFi before or during the download (US-8, US-9). Armed
// only by the OTAFAULT serial test command; one-shot, consumed by the next install.
#if MIDAD_TEST_HOOKS

#include <cstdint>

namespace ota_test_fault {

// Power-loss stages P1..P5 from the gate document, section 6.
enum class Stage : uint8_t { None = 0, P1, P2, P3, P4, P5 };

// "HOLD P1".."HOLD P5", "DROP <0-99>" or "CLEAR". Returns false on a bad spec.
bool arm(const char* spec);

// Takes the armed fault for this install (clearing it) and logs what it is.
void beginInstall();

// Parks forever when this stage is the armed hold.
void atStage(Stage stage);

// Download progress: holds at P2 from 50%, and drops WiFi at the armed percentage.
// DROP 0 fires from atStage(P1), before the download is opened.
void onProgress(int percent);

}  // namespace ota_test_fault

#define OTA_TEST_FAULT_BEGIN() ota_test_fault::beginInstall()
#define OTA_TEST_FAULT_STAGE(s) ota_test_fault::atStage(ota_test_fault::Stage::s)
#define OTA_TEST_FAULT_PROGRESS(p) ota_test_fault::onProgress(p)

#else

#define OTA_TEST_FAULT_BEGIN() ((void)0)
#define OTA_TEST_FAULT_STAGE(s) ((void)0)
#define OTA_TEST_FAULT_PROGRESS(p) ((void)0)

#endif
