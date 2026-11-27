#pragma once

// Serial test hooks for scripts/device_test/: injected button presses, direct
// screen navigation and a state report. Enabled in every firmware build (see
// MIDAD_TEST_HOOKS in platformio.ini) so the RC that passes the device suite is
// the code that ships. Anyone with the USB cable can already reflash the
// device, so these grant no access beyond that.
#if MIDAD_TEST_HOOKS

namespace testhooks {

// Installs the InputManager button hook. Call after gpio.begin().
void begin();

// Handles one CMD: line (without the "CMD:" prefix). Returns false if the
// command isn't a test-hook command.
bool handleCommand(const char* cmd);

// True after AWAKE ON until AWAKE OFF or a restart: the main loop treats it as
// activity, so a device on the test bench never auto-sleeps mid-run.
bool keepAwake();

}  // namespace testhooks

#endif
