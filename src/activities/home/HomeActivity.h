#pragma once
#include <cstdint>
#include <functional>
#include <vector>

#include "./FileBrowserActivity.h"
#include "RecentBooksStore.h"
#include "activities/Activity.h"
#include "components/CoverGridHomeUi.h"
#include "util/ButtonNavigator.h"

struct Rect;

class HomeActivity final : public Activity {
  std::unique_ptr<CoverGridHomeUi> coverGridUi;
  ButtonNavigator buttonNavigator;
  int selectorIndex = 0;
  bool recentsLoading = false;
  bool recentsLoaded = false;
  bool firstRenderDone = false;
  // Last periodic anti-drift redraw; see the idle-whitening block in loop().
  unsigned long lastIdleWhitenMs = 0;
  unsigned long enterMs = 0;  // onEnter time, for the first-frame latency log
  // Set by loop()'s idle timer; makes the next render full-drive the panel
  // (HALF refresh) to clear accumulated e-ink fade instead of a FAST pass
  // that skips unchanged pixels. Cleared in render().
  bool idleWhitenPending = false;
  bool hasOpdsServers = false;
  bool hasPlugins = false;
  // The home "library" slot (index 2) shows Plugins when any plugin is
  // installed, otherwise OPDS. The index converters gate on its presence.
  bool hasLibrarySlot() const { return hasPlugins || hasOpdsServers; }
  bool hasContinueReading = false;
  bool coverRendered = false;      // Track if cover has been rendered once
  bool coverBufferStored = false;  // Track if cover buffer is stored
  // The snapshot is held as horizontal bands, not one block: the whole tile is
  // ~42KB on an X3, more than the largest free block even on a healthy heap, while
  // the same bytes split in two fit easily. See HomeCoverBudget.h.
  static constexpr int MAX_COVER_BANDS = 4;
  uint8_t* coverBands[MAX_COVER_BANDS] = {};
  size_t coverBandSizes[MAX_COVER_BANDS] = {};
  int coverBandY[MAX_COVER_BANDS] = {};
  int coverBandH[MAX_COVER_BANDS] = {};
  int coverBandCount = 0;
  // Latches once the snapshot has been refused or has failed, so the attempt is
  // made at most once per Home entry instead of once per render. Without it a
  // request the heap can never serve (42,768 bytes on an X3, whose largest free
  // block is 38,900 even at a clean boot) is re-issued on every redraw, because
  // coverRendered only latches when the snapshot succeeded -- an OOM line every
  // ~2s for as long as the screen is open. Covers are unaffected: they are
  // redrawn from the cached thumb BMPs exactly as they are on the first render.
  // Re-armed in onEnter() and wherever Home deliberately frees heap.
  bool coverBufferDenied = false;
#if defined(X3_HEAP_TRACE) && X3_HEAP_TRACE
  // TEMP diagnostic counter -- remove with the rest of the heap trace.
  uint32_t traceSnapshotAttempts = 0;
#endif
  // Logical rect last passed to drawRecentBookCover. The cover snapshot only
  // needs to cover this region, not the entire framebuffer, so we cache the
  // tile instead of all 48 KB. Set in render() before the call.
  int coverRectX = 0;
  int coverRectY = 0;
  int coverRectW = 0;
  int coverRectH = 0;
  std::vector<RecentBook> recentBooks;
  const HomeMenuItem initialMenuItem;
  const bool cleanInitialRefresh;

  // Holding Confirm anywhere on Home opens BluetoothActivity -- BLE-R2's second entry
  // point alongside Apps' "Midad BLE" tile, both landing on the exact same screen
  // (see BluetoothActivity's own header comment). This is only a navigation
  // shortcut: Home itself never touches BLE directly, only BluetoothActivity's
  // onEnter()/onExit() do. Confirmed free/unused on this screen before adding (grep
  // across HomeActivity.cpp found no existing getHeldTime()/hold logic). Same
  // threshold and fired-flag-swallows-the-release pattern as RecentBooksActivity's
  // long-press-to-remove (RecentBooksActivity.cpp).
  static constexpr unsigned long kBleLongPressMs = 1000;
  bool bleLongPressFired = false;

  // A Back press from SettingsActivity::loop() fires onGoHome() on the press
  // edge; Home is then entered fresh and would otherwise see the trailing
  // release of that SAME physical press and mistake it for "open the most
  // recent book" (see the Back handling in loop()). Same
  // held-on-entry-locks-the-release idiom as FileBrowserActivity's
  // lockNextConfirmRelease.
  bool lockNextBackRelease = false;

  // Convert HomeMenuItem to menu index (used in onEnter). Order matches render()'s
  // menuItems construction: eBooks, Stats, Files, Settings ("Continue Reading" isn't
  // a HomeMenuItem -- it's a prepended label tied to the recentBooks selection range,
  // handled separately in loop()). Every slot is one fixed destination; the pair that
  // used to swap on Foulad eBooks login state no longer does.
  static int menuItemToIndex(HomeMenuItem item) {
    int i = 0;
    if (item == HomeMenuItem::FOULAD_EBOOKS) return i;
    ++i;
    if (item == HomeMenuItem::STATS) return i;
    ++i;
    if (item == HomeMenuItem::APPS) return i;
    ++i;
    if (item == HomeMenuItem::SETTINGS_MENU) return i;
    return 0;
  }

  // Convert menu index to HomeMenuItem (used in loop)
  static HomeMenuItem indexToMenuItem(int idx) {
    int i = 0;
    if (idx == i++) return HomeMenuItem::FOULAD_EBOOKS;
    if (idx == i++) return HomeMenuItem::STATS;
    if (idx == i++) return HomeMenuItem::APPS;
    if (idx == i) return HomeMenuItem::SETTINGS_MENU;
    return HomeMenuItem::NONE;
  }
  void onRecentsOpen();
  void onStatsOpen();
  void onFileBrowserOpen();
  void onLibraryOpen();
  void onSettingsOpen();
  void onFouladEbooksOpen();

  int getMenuItemCount() const;
  bool storeCoverBuffer();    // Store frame buffer for cover image
  bool restoreCoverBuffer();  // Restore frame buffer from stored cover
  void freeCoverBuffer();     // Free the stored cover buffer
  void loadRecentBooks(int maxBooks);
  void loadRecentCovers(int coverHeight);
  void fillCoverGridFromLibrary();
  void resolveGridCoverPaths();
  void loadGridCover(RecentBook& book, int height, bool& showingLoading, Rect& popupRect);

 public:
  explicit HomeActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                        HomeMenuItem initialMenuItemValue = HomeMenuItem::NONE, bool cleanInitialRefresh = false)
      : Activity("Home", renderer, mappedInput),
        initialMenuItem(initialMenuItemValue),
        cleanInitialRefresh(cleanInitialRefresh) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isHomeActivity() const override { return true; }
};
