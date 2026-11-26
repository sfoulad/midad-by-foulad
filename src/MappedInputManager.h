#pragma once

#include <HalGPIO.h>

#include "X4ProPowerButtonGesture.h"
#include "util/HomeButtonInput.h"
#include "util/RemoteButtonInput.h"

class GfxRenderer;

class MappedInputManager {
 public:
  enum class Button {
    Back,
    Confirm,
    Left,
    Right,
    Up,
    Down,
    Power,
    PageBack,
    PageForward,
    NavNext,
    NavPrevious,
    // Like NavNext/NavPrevious, but for a purely VERTICAL up/down list-scroll
    // concept (front buttons doubling as list-scroll shortcuts alongside the
    // side Up/Down buttons, hinted with literal "Up"/"Down" labels) rather
    // than a generic left/right "next/previous item" -- see mapButton()'s
    // ScrollNext/ScrollPrevious cases for why these must NOT apply NavNext/
    // NavPrevious's RTL horizontal flip.
    ScrollNext,
    ScrollPrevious,
    ScreenLeft,
    ScreenRight,
    ScreenUp,
    ScreenDown
  };
  enum class SwipeDir { None, Left, Right, Up, Down };
  // Which physical screen edge an edge-anchored swipe is measured against.
  enum class ScreenEdge : uint8_t { Left, Top, Bottom };

  struct Labels {
    const char* btn1;
    const char* btn2;
    const char* btn3;
    const char* btn4;
  };

  MappedInputManager(HalGPIO& gpio, const GfxRenderer& renderer) : gpio(gpio), renderer(renderer) {}

  // Blocking transfer loops pump physical input themselves. Defer configured
  // Home-key actions so the next main-loop pass can dispatch them, while the
  // current action remains available for immediate Home cancellation.
  void update(bool deferHomeButtonAction = false) const;
  // Drives the X4 Pro power-button double-click gesture for one input frame;
  // a no-op on other boards. The main loop calls this once per iteration,
  // right after gpio.update(), every frame regardless of whether a release
  // happened -- double-click window expiry is itself a frame event. See
  // X4ProPowerButtonGesture for the state machine this wraps.
  void updateX4ProPowerGesture() const;
  // True for exactly one frame when the user's configured SHORT_PWRBTN action
  // should dispatch: the raw release on other boards, or X4 Pro's deferred
  // single-click event once the frontlight double-click window has resolved.
  // Callers gate this on the specific SETTINGS.shortPwrBtn value themselves.
  bool wasShortPowerClick() const;
  bool injectRemoteClick(RemoteButton button);
  bool hasRemoteClick() const { return remoteInput.button != RemoteButton::None; }
  bool wasPressed(Button button) const;
  bool wasReleased(Button button) const;
  bool wasTapInRect(int x, int y, int width, int height) const;
  bool wasAnyPressed() const;
  // One-shot threshold event while the button is down; consumes its release.
  bool wasLongPressed(Button button, unsigned long thresholdMs) const;
  bool consumeSuppressedRelease() const;
  bool isPressed(Button button) const;
  bool hasTouch() const;
  bool wasScreenTapped(int& x, int& y) const;
  // Immediate press edge for drag handles, without the row-selection dwell.
  bool wasScreenTouchPressed(int& x, int& y) const;
  bool wasScreenTouchDown(int& x, int& y) const;
  // One-shot long-press from the SDK touch classifier, fired WHILE the finger
  // is still down (stationary contact held past the SDK threshold). Consuming
  // it suppresses the remainder of the contact — its continued hold and its
  // release edge — so the ensuing finger lift can't also tap-dismiss the popup
  // the long-press opened. The SDK owns that latch and self-clears it once the
  // contact ends.
  bool wasScreenLongPress(int& x, int& y) const;
  bool isScreenTouchHeld(int& x, int& y) const;
  // Raw release edge, also true when the contact ended in a swipe or drag-off
  // (which wasScreenTapped never reports). InputSnapshot builders forward it
  // off-target so FreeInkUI routing clears its pressed-element state.
  bool wasScreenTouchReleased() const;

  // Combined touch interaction for a band of equal rows with caller-supplied
  // geometry — the shared hit-test for lists the theme helpers above do not
  // cover (custom row heights, option prompts, menus). Down = a held
  // tap-candidate is on a row (update the selection highlight); Tap = a tap
  // released on one (activate). rowHeight limits the hit to the top rowHeight
  // px of each step (0 = the full step, no gap band).
  enum class RowTouch : uint8_t { None, Down, Tap };
  RowTouch rowTouch(int& row, int top, int rowStep, int rowCount, int xStart = 0, int xEnd = INT32_MAX,
                    int rowHeight = 0) const;
  // Horizontal variant for side-by-side button pairs (confirmation prompts).
  RowTouch colTouch(int& col, int left, int colStep, int colCount, int yStart, int yEnd, int colWidth = 0) const;

  SwipeDir wasSwipe(int* startX = nullptr, int* startY = nullptr) const;
  // Back = left-to-right swipe anchored at the left edge. Public so swipe-mode
  // page turns (reader) can exclude it from a plain SwipeDir::Right.
  bool wasBackGesture() const;
  // Home-key boards use a short Home-key tap to exit; their bottom-edge swipe
  // is intentionally unused. Other boards retain the bottom-edge Home gesture.
  // The reader menu remains on its existing top-edge gesture and middle tap.
  bool wasHomeGesture() const;
  // Configured one-frame action, independent of the gesture that triggered it.
  HomeButtonAction homeButtonAction() const { return homeAction; }
  void resetHomeButtonInput() const {
    homeButtonInput.reset();
    deferredHomeAction = HomeButtonAction::Ignore;
  }
  bool wasMenuGesture() const;
  // Top-edge down-swipe opens the light panel when the active board actually
  // has a frontlight. ActivityManager consumes it before activity input.
  bool wasLightPanelGesture() const;
  unsigned long getHeldTime() const;
  const GfxRenderer& getRenderer() const { return renderer; }
  // rtlSwap: true for a genuinely horizontal previous/next pair (e.g. STR_DIR_LEFT/
  // STR_DIR_RIGHT) that should mirror sides under Arabic, matching NavNext/
  // NavPrevious's own RTL flip. Pass false for a vertical up/down pair (e.g.
  // STR_DIR_UP/STR_DIR_DOWN) paired with Button::ScrollNext/ScrollPrevious --
  // down is always down regardless of script direction, so only the
  // orientation-follow swap should apply, not the RTL one.
  Labels mapLabels(const char* back, const char* confirm, const char* previous, const char* next,
                   bool rtlSwap = true) const;
  // Maps four screen-direction labels onto the two physical front-button roles
  // using the same live-orientation transform as ScreenLeft/Right/Up/Down.
  Labels mapDirectionalLabels(const char* back, const char* confirm, const char* left, const char* right,
                              const char* up, const char* down) const;
  // Returns the raw front button index that was pressed this frame (or -1 if none).
  int getPressedFrontButton() const;

  // True when the control axis is flipped relative to the physical buttons: the user opted into
  // orientation-following front buttons AND the screen is *currently rendered* rotated (INVERTED /
  // LANDSCAPE_CCW). Keyed on the live renderer orientation rather than the persisted reader setting,
  // so portrait UI (home, settings) never swaps while the reader and its menus do.
  [[nodiscard]] bool isNavDirectionSwapped() const;

 private:
  HalGPIO& gpio;
  // Logical-to-physical button mapping depends on what the user is actually looking at: when the
  // screen is rendered rotated, the directional buttons must flip to match. The renderer is the only
  // authority on the *live* orientation (the reader rotates it and restores portrait on exit), so we
  // read it here instead of CrossPointSettings.orientation, which is just the persisted reader
  // preference and stays "rotated" even while portrait UI like home/settings is on screen.
  const GfxRenderer& renderer;

  Button mapScreenDirection(Button button) const;
  Labels mapFrontLabels(const char* back, const char* confirm, const char* left, const char* right) const;
  bool mapButton(Button button, bool (HalGPIO::*fn)(uint8_t) const) const;
  // Edge-anchored swipe classification + the shared decode/held-time
  // bookkeeping; the wrappers below give each edge its board meaning.
  bool wasEdgeSwipe(ScreenEdge edge) const;
  bool wasTopEdgeDownSwipe() const;
  bool wasBottomEdgeUpSwipe() const;
  // Fetch the pending swipe (if any) and map both endpoints to logical screen coords
  bool decodeSwipe(int& sx, int& sy, int& ex, int& ey) const;
#if FREEINK_CAP_TOUCH
  bool wasPowerConfirmClick() const;
#endif
  void rememberTouchHeldTime() const;
  void suppressNextRelease(Button button) const;

  mutable RemoteButtonInput remoteInput;
  mutable HomeButtonInput homeButtonInput;
  mutable HomeButtonAction homeAction = HomeButtonAction::Ignore;
  mutable HomeButtonAction deferredHomeAction = HomeButtonAction::Ignore;
  mutable bool touchHeldOverrideValid = false;
  mutable unsigned long touchHeldOverrideMs = 0;
  mutable unsigned long touchHeldOverrideAt = 0;
  // One bit per Button value. Button::ScreenDown must stay the highest
  // enumerator: both latch masks and the update()/consumeSuppressedRelease()
  // sweeps are sized from it. Inserting a Button without widening ButtonMask
  // would make `1u << value` truncate to 0, so the long-press latch could
  // never trip (wasLongPressed would fire every frame) and the release it
  // suppresses could never be consumed -- hence the static_assert.
  using ButtonMask = uint32_t;
  static constexpr uint8_t BUTTON_LAST = static_cast<uint8_t>(Button::ScreenDown);
  static_assert(BUTTON_LAST < sizeof(ButtonMask) * 8, "Button enum outgrew ButtonMask; widen ButtonMask");
  mutable ButtonMask longPressFiredButtons = 0;
  mutable ButtonMask suppressedReleaseButtons = 0;
  // X4 Pro's power-button gesture state; harmless, near-zero-cost on other
  // boards (never armed there since updateX4ProPowerGesture() no-ops for
  // !BoardConfig::isX4Pro()).
  mutable X4ProPowerButtonGesture x4ProPowerGesture;
  mutable bool x4ProShortClickPending = false;
};
