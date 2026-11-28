#include "HomeActivity.h"

#include <Epub.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <HeapTrace.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <LibraryIndexFile.h>
#include <Memory.h>
#include <Utf8.h>
#include <Xtc.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "HapticFeedback.h"
#include "HomeCoverBudget.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "SilentRestart.h"
#include "activities/network/BluetoothActivity.h"
#include "activities/stats/StatsActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "reading/ReadingStatsStore.h"
#include "util/CoverThumbs.h"

int HomeActivity::getMenuItemCount() const {
  int count = 4;  // eBooks, Stats, Files, Settings
  if (!recentBooks.empty()) {
    count += recentBooks.size();
  }
  return count;
}

void HomeActivity::loadRecentBooks(int maxBooks) {
  recentBooks.clear();
  const auto& books = RECENT_BOOKS.getBooks();
  recentBooks.reserve(coverGridUi ? maxBooks : std::min(static_cast<int>(books.size()), maxBooks));

  for (const RecentBook& book : books) {
    // Limit to maximum number of recent books
    if (recentBooks.size() >= maxBooks) {
      break;
    }

    // Skip if file no longer exists
    if (RecentBooksStore::isMissing(book)) {
      continue;
    }

    recentBooks.push_back(book);
  }
}

void HomeActivity::fillCoverGridFromLibrary() {
  if (recentBooks.size() >= CoverGridHomeUi::MAX_BOOKS) return;
  // Keep the index and record together off the task stack; reuse for every row.
  struct LibraryReader {
    library::LibraryIndexFile index;
    library::ClixRecord record;
  };
  auto reader = makeUniqueNoThrow<LibraryReader>();
  if (!reader) {
    LOG_ERR("HOME", "OOM: library index");
    return;
  }
  auto& index = reader->index;
  auto& record = reader->record;
  if (!index.open(library::libraryIndexPath())) {
    index.close();
    GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
    library::BuildStats stats;
    if (!library::buildLibraryIndex("/", stats, SETTINGS.libraryUseMetadata != 0) ||
        !index.open(library::libraryIndexPath())) {
      LOG_ERR("HOME", "Cannot populate cover grid from library");
      return;
    }
  }
  for (uint16_t row = 0; row < index.bookCount() && recentBooks.size() < CoverGridHomeUi::MAX_BOOKS; ++row) {
    RecentBook book;
    if (!index.readRecord(index.ordinalForRow(library::SortOrder::RecentDesc, row), record) ||
        !index.readPath(record, book.path))
      continue;
    if (std::any_of(recentBooks.begin(), recentBooks.end(),
                    [&](const RecentBook& existing) { return existing.path == book.path; }) ||
        RecentBooksStore::isMissing(book))
      continue;
    if (!index.readTitle(record, book.title) && !index.readName(record, book.title)) continue;
    index.readAuthor(record, book.author);
    if (index.ioFailed()) break;
    recentBooks.push_back(std::move(book));
  }
}

void HomeActivity::resolveGridCoverPaths() {
  for (auto& book : recentBooks) {
    if (!book.coverBmpPath.empty()) continue;
    // Constructors only derive cache paths; no metadata parsing or image generation.
    // Keep these large objects off the task stack and release each before the next book.
    if (FsHelpers::hasReflowableBookExtension(book.path)) {
      auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint");
      if (!epub) {
        LOG_ERR("HOME", "OOM: EPUB thumbnail path");
        continue;
      }
      book.coverBmpPath = epub->getThumbBmpPath();
    } else if (FsHelpers::hasXtcExtension(book.path)) {
      auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint");
      if (!xtc) {
        LOG_ERR("HOME", "OOM: XTC thumbnail path");
        continue;
      }
      book.coverBmpPath = xtc->getThumbBmpPath();
    }
  }
}

void HomeActivity::loadGridCover(RecentBook& book, int height, bool& showingLoading, Rect& popupRect) {
  if (!book.coverBmpPath.empty() && Storage.exists(UITheme::getCoverThumbPath(book.coverBmpPath, height).c_str()))
    return;
  // Only one parser lives at a time; EPUB/XTC objects exceed the stack budget.
  if (FsHelpers::hasReflowableBookExtension(book.path)) {
    auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint");
    if (!epub) {
      LOG_ERR("HOME", "OOM: cover EPUB");
      return;
    }
    book.coverBmpPath = epub->getThumbBmpPath();
    if (Storage.exists(epub->getThumbBmpPath(height).c_str())) return;
    if (!showingLoading) {
      showingLoading = true;
      popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
      GUI.fillPopupProgress(renderer, popupRect, 0);
    }
    if (epub->generateThumbBmpFromSource(height)) {
      return;
    }
  } else if (FsHelpers::hasXtcExtension(book.path)) {
    auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint");
    if (!xtc) {
      LOG_ERR("HOME", "OOM: cover XTC");
      return;
    }
    book.coverBmpPath = xtc->getThumbBmpPath();
    if (Storage.exists(xtc->getThumbBmpPath(height).c_str())) return;
    if (!showingLoading) {
      showingLoading = true;
      popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
      GUI.fillPopupProgress(renderer, popupRect, 0);
    }
    if (xtc->load() && xtc->generateThumbBmp(height)) {
      return;
    }
  }
  book.coverBmpPath.clear();
}

void HomeActivity::loadRecentCovers(int coverHeight) {
  recentsLoading = true;
  bool showingLoading = false;
  Rect popupRect;

  // If any cover actually needs generating, release the ~38KB home-cover frame
  // snapshot (storeCoverBuffer) first: the JPEG/PNG cover converters need large
  // contiguous heap blocks (the PNG inflate ring buffer alone is 32KB), and with
  // the snapshot held, generation reliably failed HERE while succeeding for the
  // SAME book at the SAME size from the My Books grid, which holds no such
  // buffer -- confirmed on device (Home blank -> open grid, covers appear ->
  // back Home, covers now show, because Home could then just read the files the
  // grid had converted). The snapshot is rebuilt on the next render from the
  // freshly cached thumb files.
  bool anyToGenerate = false;      // invalid thumb (missing or failure marker), not yet attempted this boot
  bool anyNeverAttempted = false;  // thumb file absent entirely -- never attempted since the cache was cleared
  for (const RecentBook& book : recentBooks) {
    if (book.coverBmpPath.empty()) continue;
    const std::string thumbPath = UITheme::getCoverThumbPath(book.coverBmpPath, coverHeight);
    // Same "is this cache usable?" decision as before, but it now names WHY a
    // thumb was rejected (missing / corrupt / marker / wrong size) in the log
    // instead of collapsing every cause into the same silent placeholder.
    if (CoverThumbs::isUsableThumb(thumbPath, coverHeight) || CoverThumbs::wasAttemptedThisBoot(thumbPath) ||
        CoverThumbs::isNoCoverMarker(thumbPath)) {
      continue;
    }
    anyToGenerate = true;
    if (!Storage.exists(thumbPath.c_str())) anyNeverAttempted = true;
  }

  if (anyToGenerate) {
    // Free the ~38KB frame snapshot and the reading-stats vectors before
    // converting: after a cache clear, generation means a FULL EPUB metadata
    // re-parse (content.opf/expat/BookMetadataCache) on top of the image decode
    // (PNG's inflate ring buffer alone is 32KB), and Home needs every spare
    // block for it. Both are rebuilt/reloaded on demand afterward.
    freeCoverBuffer();
    coverRendered = false;
    READING_STATS.releaseMemory();
    // The font decompressor's per-group glyph buffers (up to ~12KB for one group,
    // plus the whole-font aligned-offset table) are allocated lazily by the very
    // first glyph Home renders and then held for the process lifetime: nothing
    // outside the reader/dictionary screens runs a PrewarmScope, and those scopes
    // are the only thing that ever calls clearCache(). Release them here for the
    // same reason the snapshot and the stats vectors go: this is the one path on
    // Home that needs every spare block. They are rebuilt on demand afterwards.
    if (auto* fcm = renderer.getFontCacheManager()) fcm->clearCache();
    coverBufferDenied = false;
  }

  // Fresh-boot rule, learned the hard way across three on-device iterations:
  // generation in a used session fails on Home in ways no amount of freeing our
  // own caches fixed (a heap-threshold heuristic in v1.6.45 also missed), while
  // generation right after a silent reboot demonstrably succeeds for every book
  // ("go to Update [which reboots] and back -> covers load everywhere"). So:
  // never-attempted covers are only generated on a fresh boot -- reboot to get
  // one if needed. Freshness is TIME SINCE BOOT only -- an earlier version also
  // counted bootWasSilentRestart(), but that flag stays true for the whole boot,
  // so a session that STARTED as a silent restart (e.g. the post-download
  // auto-open-reader path) still counted as fresh after a long reading session
  // and generated inline in a used heap, failing until the grid rescued it.
  // Cycle guards: (a) the fresh boot's inline attempt writes the empty marker
  // BMP on genuine failure; (b) marker-bearing thumbs (attempted on a fresh heap
  // and truly impossible, e.g. no cover art in the EPUB) never justify a reboot,
  // only the cheap once-per-boot inline retry.
  constexpr unsigned long kFreshBootWindowMs = 60000;
  const bool freshBoot = millis() < kFreshBootWindowMs;
  if (anyToGenerate) {
    CoverThumbs::diagLog(std::string("HOME scan: neverAttempted=") + (anyNeverAttempted ? "1" : "0") + " fresh=" +
                         (freshBoot ? "1" : "0") + (anyNeverAttempted && !freshBoot ? " -> reboot" : " -> inline"));
  }
  if (anyNeverAttempted && !freshBoot) {
    silentRestart();  // does not return
  }

  int progress = 0;
  for (RecentBook& book : recentBooks) {
    // The cover grid shares one slot size; generating at any other height
    // would rescale the dithered thumb at draw time and alias badly.
    const int thumbHeight = coverGridUi ? coverGridUi->thumbHeightFor() : coverHeight;
    if (coverGridUi) {
      loadGridCover(book, thumbHeight, showingLoading, popupRect);
      ++progress;
      if (showingLoading) GUI.fillPopupProgress(renderer, popupRect, progress * 100 / recentBooks.size());
      continue;
    }
    if (!book.coverBmpPath.empty()) {
      std::string coverPath = UITheme::getCoverThumbPath(book.coverBmpPath, coverHeight);
      // isUsableThumb (not a plain existence check) so a PRIOR failed attempt
      // doesn't permanently block a retry once the underlying failure is fixed;
      // CoverThumbs bounds those retries to once per boot. A book with no cover
      // anywhere carries the empty no-cover marker and is skipped outright.
      if (!CoverThumbs::isUsableThumb(coverPath, coverHeight) && !CoverThumbs::wasAttemptedThisBoot(coverPath) &&
          !CoverThumbs::isNoCoverMarker(coverPath)) {
        CoverThumbs::markAttempted(coverPath);
        // If epub/txt/md, try to load the metadata for title/author and cover
        if (FsHelpers::hasReflowableBookExtension(book.path)) {
          Epub epub(book.path, "/.crosspoint");
          // Skip loading css since we only need metadata here. Only generate if
          // the metadata actually loaded (matching the My Books grid) --
          // generateThumbBmp can't do anything without it.
          bool loaded = epub.load(false, true);
          bool built = false;
          if (!loaded) {
            // No metadata cache: the book was downloaded but never opened, or
            // the user cleared the SD cache -- the confirmed "covers never come
            // back until each book is reopened" case from /cover_diag_log.txt.
            // Build it now: a one-time OPF/TOC indexing pass per book, behind
            // the same loading popup the thumb conversion already shows.
            if (!showingLoading) {
              showingLoading = true;
              popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
            }
            GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
            loaded = built = epub.load(true, true);
          }
          bool generated = false;
          if (loaded) {
            // Try to generate thumbnail image for Continue Reading card
            if (!showingLoading) {
              showingLoading = true;
              popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
            }
            GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
            // Failure leaves book.coverBmpPath untouched (not cleared to "") --
            // see the isUsableThumb comment above for why a retry must stay
            // possible instead of being disabled forever.
            generated = epub.generateThumbBmp(coverHeight);
            coverRendered = false;
            requestUpdate();
          }
          CoverThumbs::diagLog(std::string("HOME epub load=") + (loaded ? "1" : "0") + " built=" + (built ? "1" : "0") +
                               " gen=" + (generated ? "1" : "0") + " " + book.path);
        } else if (FsHelpers::hasXtcExtension(book.path)) {
          // Handle XTC file
          Xtc xtc(book.path, "/.crosspoint");
          const bool loaded = xtc.load();
          bool generated = false;
          if (loaded) {
            // Try to generate thumbnail image for Continue Reading card
            if (!showingLoading) {
              showingLoading = true;
              popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
            }
            GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
            generated = xtc.generateThumbBmp(coverHeight);
            coverRendered = false;
            requestUpdate();
          }
          CoverThumbs::diagLog(std::string("HOME xtc load=") + (loaded ? "1" : "0") +
                               " gen=" + (generated ? "1" : "0") + " " + book.path);
        }
      }
    }
    progress++;
  }

  recentsLoaded = true;
  recentsLoading = false;
}

void HomeActivity::onEnter() {
  HEAP_TRACE_SCOPE("HOME.onEnter");
  Activity::onEnter();

  // Drop entries whose files were deleted since the store was loaded, so the
  // "+N" stack badge and stack-tile logic count only books that still exist.
  if (RECENT_BOOKS.pruneMissing() && !RECENT_BOOKS.saveToFile()) {
    LOG_ERR("HOME", "Failed to persist pruned recent books");
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  if (UITheme::getInstance().hasCoverGridHome()) {
    // Screen-lifetime interaction tables and component properties exceed the stack budget.
    coverGridUi = makeUniqueNoThrow<CoverGridHomeUi>(renderer);
    if (!coverGridUi) LOG_ERR("HOME", "OOM: cover grid UI; using standard home");
  }
  loadRecentBooks(coverGridUi ? CoverGridHomeUi::MAX_BOOKS : metrics.homeRecentBooksCount);
  hasContinueReading = !recentBooks.empty();
  if (coverGridUi) {
    fillCoverGridFromLibrary();
    resolveGridCoverPaths();
    coverGridUi->begin(recentBooks, hasLibrarySlot(), hasContinueReading);
  }

  const auto base = static_cast<int>(recentBooks.size());
  selectorIndex = initialMenuItem == HomeMenuItem::NONE ? 0 : base + menuItemToIndex(initialMenuItem);

  // If Back was held while this activity opened (typical when a Back press in
  // another activity navigated here), ignore its release -- otherwise it would
  // immediately re-open the most recent book (see loop()).
  lockNextBackRelease = mappedInput.isPressed(MappedInputManager::Button::Back);

  lastIdleWhitenMs = millis();
  enterMs = lastIdleWhitenMs;
  coverBufferDenied = false;
#if defined(X3_HEAP_TRACE) && X3_HEAP_TRACE
  traceSnapshotAttempts = 0;
#endif

  // Trigger first update
  requestUpdate();
}

void HomeActivity::onExit() {
  Activity::onExit();

  coverGridUi.reset();

  // Free the stored cover buffer if any
  freeCoverBuffer();
}

bool HomeActivity::storeCoverBuffer() {
  // render() must have already set the cover rect; without it we'd be back to
  // cloning the whole framebuffer.
  if (coverRectW <= 0 || coverRectH <= 0) return false;
  if (coverBufferDenied) return false;
#if defined(X3_HEAP_TRACE) && X3_HEAP_TRACE
  // TEMP diagnostic: proves the latch. On an X3 this must print exactly once per
  // Home entry (attempt=1, followed by the "declined" line) and never again --
  // the pre-fix behaviour was one attempt, and one OOM line, per render.
  ++traceSnapshotAttempts;
  HEAP_TRACE_EVENT("HOME.snapshot", "attempt=%u", (unsigned)traceSnapshotAttempts);
#endif
  const size_t needed = renderer.getRegionByteSize(coverRectX, coverRectY, coverRectW, coverRectH);
  if (needed == 0) return false;

  const uint32_t freeHeap = ESP.getFreeHeap();
  const uint32_t maxAlloc = ESP.getMaxAllocHeap();

  // Total cost is the same whatever the split, so refuse on that first.
  if (!HomeCoverBudget::fitsTotal(needed, freeHeap)) {
    coverBufferDenied = true;
    LOG_ERR("HOME", "Cover snapshot declined: %u bytes, free %u, maxAlloc %u", (unsigned)needed, (unsigned)freeHeap,
            (unsigned)maxAlloc);
    return false;
  }

  // Fewest bands whose individual allocations fit the largest free block. One
  // block is preferred and usually impossible on an X3: the whole tile is ~42KB
  // against a largest block of about the same, which leaves the allocator nothing
  // and is refused by design. Two bands of ~21KB fit the same heap comfortably.
  int bands = 0;
  for (const int candidate : {1, 2, 4}) {
    const int bandH = (coverRectH + candidate - 1) / candidate;
    size_t worst = 0;
    for (int i = 0; i < candidate; i++) {
      const int y = coverRectY + i * bandH;
      const int h = std::min(bandH, coverRectY + coverRectH - y);
      if (h <= 0) continue;
      worst = std::max(worst, renderer.getRegionByteSize(coverRectX, y, coverRectW, h));
    }
    if (HomeCoverBudget::fitsBlock(worst, maxAlloc)) {
      bands = candidate;
      break;
    }
  }
  if (bands == 0) {
    coverBufferDenied = true;
    LOG_ERR("HOME", "Cover snapshot declined: %u bytes in <=%d bands, free %u, maxAlloc %u", (unsigned)needed,
            MAX_COVER_BANDS, (unsigned)freeHeap, (unsigned)maxAlloc);
    return false;
  }

  // Reuse before reallocating: the geometry only changes with orientation, so on
  // an ordinary redraw the bands already on hand are the right shape, and
  // free/malloc of tens of KB per repaint is pure fragmentation.
  const int bandH = (coverRectH + bands - 1) / bands;
  bool reusable = coverBandCount == bands;
  for (int i = 0; reusable && i < bands; i++) {
    const int y = coverRectY + i * bandH;
    const int h = std::min(bandH, coverRectY + coverRectH - y);
    reusable = coverBands[i] != nullptr && coverBandY[i] == y && coverBandH[i] == h;
  }
  if (!reusable) {
    freeCoverBuffer();
    for (int i = 0; i < bands; i++) {
      const int y = coverRectY + i * bandH;
      const int h = std::min(bandH, coverRectY + coverRectH - y);
      if (h <= 0) break;
      const size_t size = renderer.getRegionByteSize(coverRectX, y, coverRectW, h);
      auto* buf = static_cast<uint8_t*>(malloc(size));
      if (!buf) {
        LOG_ERR("HOME", "OOM: cover band %d (%u bytes)", i, (unsigned)size);
        freeCoverBuffer();
        coverBufferDenied = true;
        return false;
      }
      coverBands[i] = buf;
      coverBandSizes[i] = size;
      coverBandY[i] = y;
      coverBandH[i] = h;
      coverBandCount = i + 1;
    }
    LOG_DBG("HOME", "Cover snapshot: %u bytes in %d band(s), maxAlloc %u", (unsigned)needed, coverBandCount,
            (unsigned)maxAlloc);
  }

  for (int i = 0; i < coverBandCount; i++) {
    if (!renderer.copyRegionToBuffer(coverRectX, coverBandY[i], coverRectW, coverBandH[i], coverBands[i],
                                     coverBandSizes[i])) {
      freeCoverBuffer();
      return false;
    }
  }
  return true;
}

bool HomeActivity::restoreCoverBuffer() {
  if (coverBandCount == 0 || coverRectW <= 0 || coverRectH <= 0) return false;
  for (int i = 0; i < coverBandCount; i++) {
    if (!renderer.copyBufferToRegion(coverRectX, coverBandY[i], coverRectW, coverBandH[i], coverBands[i],
                                     coverBandSizes[i])) {
      return false;
    }
  }
  return true;
}

void HomeActivity::freeCoverBuffer() {
  for (int i = 0; i < MAX_COVER_BANDS; i++) {
    if (coverBands[i]) {
      free(coverBands[i]);
      coverBands[i] = nullptr;
    }
    coverBandSizes[i] = 0;
    coverBandY[i] = 0;
    coverBandH[i] = 0;
  }
  coverBandCount = 0;
  coverBufferStored = false;
}

void HomeActivity::loop() {
  // Anti-drift whitening: a static e-ink image slowly drifts gray over minutes
  // even with the Sunlight Fading Fix ON (confirmed on-device by photo) -- the
  // pigment relaxes regardless of the panel gate being powered down. A FAST
  // redraw of identical content drives NO pixels (FAST only pushes changed
  // ones), so the previous quiet-redraw version here did nothing for the
  // fade. Full-drive the panel instead (HALF refresh, ~1.7s blink). Only
  // fires after minutes of true idleness on this screen, never mid-use.
  constexpr unsigned long kIdleWhitenIntervalMs = 3UL * 60UL * 1000UL;
  if (millis() - lastIdleWhitenMs >= kIdleWhitenIntervalMs) {
    lastIdleWhitenMs = millis();
    idleWhitenPending = true;
    requestUpdate();
  }

  // After the BLE long-press has fired, swallow input until Up is physically
  // released (so the release doesn't ALSO act as a normal Up tap; re-arm only
  // once the button is up) -- same pattern RecentBooksActivity's long-press-to-
  // remove uses.
  if (bleLongPressFired) {
    if (!mappedInput.isPressed(MappedInputManager::Button::Up)) {
      bleLongPressFired = false;
    }
    return;
  }

  // Hold Up (side button) anywhere on Home to open BLE pairing -- BLE-R2's second
  // entry point (see BluetoothActivity's own header comment). BLE itself
  // starts/stops via that screen's own onEnter()/onExit(), never here. Confirm is
  // deliberately not used for this: it is Home's normal book/menu-item activation
  // button, and a short tap on it must never risk being mistaken for the start of
  // a long-press gesture.
  //
  // replaceActivity(), not startActivityForResult(): measured on real hardware
  // (BLE-R2 correction 3) that push-based entry left Home fully resident on
  // ActivityManager's stack -- onExit() never fires, so HomeActivity's cover bands
  // (~42KB) stays allocated for BluetoothActivity's entire lifetime, and the
  // radio's 70KB heap gate reliably failed to clear (measured: capped at ~62.6KB
  // free vs. the gate's 71.7KB). replaceActivity() destroys this HomeActivity
  // instance outright (onExit() -> freeCoverBuffer(), then the object is
  // dropped) before BluetoothActivity ever enters, measured to reliably clear
  // the gate with tens of KB to spare. Trade-off: replaceActivity() also clears
  // the navigation stack, so Back from BluetoothActivity finds it empty and
  // ActivityManager's existing pop-fallback (see loop()) recreates Home fresh --
  // i.e. this shortcut always returns to Home, which is the desired behavior for
  // a Home-launched shortcut. The Apps -> Midad BLE tile is deliberately NOT
  // changed to match: that path already clears the gate reliably as-is (Apps
  // itself has nothing comparable to Home's cover buffer retained), and
  // push/pop there correctly returns to Apps, not Home.
  if (mappedInput.isPressed(MappedInputManager::Button::Up) && mappedInput.getHeldTime() >= kBleLongPressMs) {
    bleLongPressFired = true;
    activityManager.replaceActivity(std::make_unique<BluetoothActivity>(renderer, mappedInput));
    return;
  }

  const int menuCount = getMenuItemCount();
  const auto& metrics = UITheme::getInstance().getMetrics();

  // Shared by the Confirm-release path below and by the touch-tap paths further
  // down (cover-row tap, menu-row tap): all three activate "whatever is
  // currently selected" the same way.
  auto activateSelection = [this] {
    if (selectorIndex < recentBooks.size()) {
      // The last recents tile becomes a "+N more" stack when the store holds more
      // books than the row shows (see FouladTheme); confirming it opens the full
      // Recent Books grid instead of silently opening one arbitrary book.
      const int totalRecents = static_cast<int>(RECENT_BOOKS.getBooks().size());
      const bool stackTile = selectorIndex == 3 && recentBooks.size() == 4 && totalRecents > 4;
      if (stackTile) {
        onRecentsOpen();
      } else {
        onSelectBook(recentBooks[selectorIndex].path);
      }
      return;
    }
    const int menuIndex = selectorIndex - static_cast<int>(recentBooks.size());
    switch (indexToMenuItem(menuIndex)) {
      case HomeMenuItem::FOULAD_EBOOKS:
        // Signed out is not a separate destination: goToFouladEbooks() sends an
        // unconfigured device straight to FouladQrLoginActivity, and a configured
        // one to the catalog.
        onFouladEbooksOpen();
        break;
      case HomeMenuItem::SETTINGS_MENU:
        onSettingsOpen();
        break;
      case HomeMenuItem::APPS:
        activityManager.goToApps();
        break;
      case HomeMenuItem::STATS:
        onStatsOpen();
        break;
      default:
        break;
    }
  };

  buttonNavigator.onNextPress([this, menuCount] {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
    requestUpdate();
  });
  buttonNavigator.onPreviousPress([this, menuCount] {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
    requestUpdate();
  });
  // Repeat-while-held scrolling is suppressed while the physical Up button
  // specifically is down: Up doubles as Home's BLE-pairing long-press (see
  // above), and NavNext/NavPrevious's continuous repeat firing during that
  // ~1s hold would visibly scroll the menu out from under the user right
  // before BLE launches. A single short tap still steps once via onNextPress/
  // onPreviousPress above; only the repeat is gated.
  if (!mappedInput.isPressed(MappedInputManager::Button::Up)) {
    buttonNavigator.onNextContinuous([this, menuCount] {
      selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
      requestUpdate();
    });
    buttonNavigator.onPreviousContinuous([this, menuCount] {
      selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
      requestUpdate();
    });
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }

  // Back is otherwise unused on the home menu: open the most recently read
  // book directly (recentBooks is most-recent-first and already pruned of
  // files missing from the SD card).
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    const bool locked = lockNextBackRelease;
    lockNextBackRelease = false;
    if (!locked && !recentBooks.empty()) {
      onSelectBook(recentBooks[0].path);
      return;
    }
  }

  // Match the rendered cover grid, which lays tiles inside getContentArea()
  // (origin content.x + contentSidePadding, span content.width). Using
  // screen-relative getScreenWidth()/contentSidePadding here offset the touch
  // targets from the drawn covers by content.x on bezel-inset panels (EEGO A4).
  const Rect content = UITheme::getInstance().getContentArea(renderer);
  const int coverColumnCount = std::max(1, metrics.homeRecentBooksCount);
  const int recentCount = std::min(static_cast<int>(recentBooks.size()), coverColumnCount);
  const int coverColumnWidth = (content.width - 2 * metrics.contentSidePadding) / coverColumnCount;
  int touchedBook = -1;
  const auto coverTouch = mappedInput.colTouch(touchedBook, content.x + metrics.contentSidePadding, coverColumnWidth,
                                               recentCount, metrics.homeTopPadding,
                                               metrics.homeTopPadding + metrics.homeCoverTileHeight, coverColumnWidth);
  if (coverTouch != MappedInputManager::RowTouch::None) {
    if (coverTouch == MappedInputManager::RowTouch::Down) {
      if (selectorIndex != touchedBook) {
        selectorIndex = touchedBook;
        requestUpdate();
      }
    } else {
      selectorIndex = touchedBook;
      haptic_feedback::touchAction();
      activateSelection();
    }
    return;
  }

  const int menuTop = metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset;
  const int renderedMenuCount =
      menuCount - (metrics.homeContinueReadingInMenu ? 0 : static_cast<int>(recentBooks.size()));
  // Hit-test through the theme, not a fixed row grid: FouladTheme draws this
  // as a horizontal icon bar (see FouladTheme::drawButtonMenu), and the touch
  // grid must match whatever the active theme actually drew.
  const Rect menuRect{0, menuTop, renderer.getScreenWidth(), renderer.getScreenHeight() - menuTop};
  int menuButton = -1;
  int touchX = 0;
  int touchY = 0;
  MappedInputManager::RowTouch menuTouch = MappedInputManager::RowTouch::None;
  if (mappedInput.wasScreenTouchDown(touchX, touchY) &&
      GUI.buttonMenuIndexFromPoint(renderer, menuRect, renderedMenuCount, touchX, touchY, menuButton)) {
    menuTouch = MappedInputManager::RowTouch::Down;
  } else if (mappedInput.wasScreenTapped(touchX, touchY) &&
             GUI.buttonMenuIndexFromPoint(renderer, menuRect, renderedMenuCount, touchX, touchY, menuButton)) {
    menuTouch = MappedInputManager::RowTouch::Tap;
  }
  if (menuTouch != MappedInputManager::RowTouch::None) {
    const int touchedIndex =
        metrics.homeContinueReadingInMenu ? menuButton : menuButton + static_cast<int>(recentBooks.size());
    if (menuTouch == MappedInputManager::RowTouch::Down) {
      if (selectorIndex != touchedIndex) {
        selectorIndex = touchedIndex;
        requestUpdate();
      }
    } else {
      selectorIndex = touchedIndex;
      haptic_feedback::touchAction();
      activateSelection();
    }
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateSelection();
  }
}

void HomeActivity::render(RenderLock&&) {
  HEAP_TRACE_SCOPE("HOME.render");
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  // Content columns clear the bezel insets on rounded panels. The header
  // self-insets in drawHeader, so only the cover/menu need it here.
  const Rect content = UITheme::getInstance().getContentArea(renderer);

  renderer.clearScreen();
  if (coverGridUi) {
    coverGridUi->setSelection(selectorIndex);
    UITheme::getInstance().drawCoverGridHome(*coverGridUi);
    // Front Left/Right walk the tabs, so their hints read Left/Right; the
    // side page buttons (unhinted) walk the covers.
    const auto labels = mappedInput.mapLabels(hasContinueReading ? tr(STR_RESUME) : "", tr(STR_SELECT),
                                              tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer(cleanInitialRefresh && !firstRenderDone ? HalDisplay::HALF_REFRESH
                                                                   : HalDisplay::FAST_REFRESH);
    // Slot heights are recorded during the draw above; a change (first layout
    // pass, orientation switch) means the paths must point at those sizes and
    // any missing thumbs must be generated. Refreshing the paths right away
    // lets the next pass draw already-cached thumbs before generation runs.
    const bool coverSpecChanged = coverGridUi->takeThumbHeightChanged();
    if (coverSpecChanged) {
      coverGridUi->refreshCoverPaths();
      recentsLoaded = false;
    }
    if (!firstRenderDone) {
      firstRenderDone = true;
      requestUpdate();
    } else if (!recentsLoaded && !recentsLoading) {
      loadRecentCovers(CoverGridHomeUi::THUMB_HEIGHT);
      coverGridUi->refreshCoverPaths();
      requestUpdate();
    }
    return;
  }
  bool bufferRestored = coverRendered && coverBufferStored && restoreCoverBuffer();

  // No GUI.drawHeader here: the Foulad theme draws its own status line (clock /
  // app name / battery) inside the cover tile. Drawing the standard header too
  // duplicated the battery indicator at the top of the screen.

  // Record the tile rect so storeCoverBuffer (called from the theme) knows
  // which sub-region of the framebuffer to snapshot. ~16 KB in Portrait
  // instead of the 48 KB full framebuffer the previous bind captured.
  coverRectX = content.x;
  coverRectY = metrics.homeTopPadding;
  coverRectW = content.width;
  coverRectH = metrics.homeCoverTileHeight;

  // TEMP diagnostic: with the snapshot declined, restored=0 on every render and the
  // covers are redrawn from the cached thumb BMPs instead -- the fallback path.
  // coverRendered flipping to 1 afterwards is the proof they actually drew.
  HEAP_TRACE_EVENT("HOME.cover", "draw restored=%d stored=%d rendered(before)=%d books=%u", bufferRestored ? 1 : 0,
                   coverBufferStored ? 1 : 0, coverRendered ? 1 : 0, (unsigned)recentBooks.size());
  GUI.drawRecentBookCover(renderer, Rect{0, metrics.homeTopPadding, pageWidth, metrics.homeCoverTileHeight},
                          recentBooks, selectorIndex, coverRendered, coverBufferStored, bufferRestored,
                          std::bind(&HomeActivity::storeCoverBuffer, this));
  HEAP_TRACE_EVENT("HOME.cover", "drawn rendered(after)=%d stored=%d", coverRendered ? 1 : 0,
                   coverBufferStored ? 1 : 0);

  // Order: eBooks, Stats, Files, Settings -- matches menuItemToIndex/indexToMenuItem.
  // Short labels chosen to fit the bottom icon bar tiles. Recent Books has no
  // menu entry anymore: the recents covers row (and its stacked +N tile, which
  // opens the full grid) took over that job.
  // Fixed, not login-dependent (user-specified). The slots used to swap on Foulad
  // eBooks login state -- eBooks/Files in slot 0, Files/Update in slot 2 -- which
  // moved two icons the moment an account was added or removed, and made eBooks
  // undiscoverable to exactly the people who had not signed in yet. Signed out,
  // eBooks now opens the QR sign-in (see loop()). Update keeps its permanent home
  // under Settings > System, where it already lived for signed-in devices.
  // Files gave up this slot to Apps and is now the first tile inside it. The apps
  // themselves were the reason: every one of them was off by default and, once
  // enabled, appeared inside My Books, so nobody could find them. Files is reached
  // constantly but is one press deeper rather than invisible, which is the trade.
  std::vector<const char*> menuItems = {tr(STR_EBOOKS), tr(STR_STATS), tr(STR_CAT_APPS), tr(STR_SETTINGS_TITLE)};
  std::vector<UIIcon> menuIcons = {Library, Stats, Apps, Settings};

  if (metrics.homeContinueReadingInMenu && !recentBooks.empty()) {
    // Insert Continue Reading at the top if enabled in theme
    menuItems.insert(menuItems.begin(), tr(STR_CONTINUE_READING));
    menuIcons.insert(menuIcons.begin(), Book);
  }

  GUI.drawButtonMenu(
      renderer,
      Rect{content.x, metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset, content.width,
           pageHeight - (metrics.headerHeight + metrics.homeTopPadding + metrics.verticalSpacing +
                         metrics.homeMenuTopOffset + metrics.buttonHintsHeight)},
      static_cast<int>(menuItems.size()),
      metrics.homeContinueReadingInMenu ? selectorIndex : selectorIndex - recentBooks.size(),
      [&menuItems](int index) { return std::string(menuItems[index]); },
      [&menuIcons](int index) { return menuIcons[index]; });

  // No button-hints bar on the home screen (matching aalu): the icon menu is
  // self-explanatory, and dropping the bar frees the bottom strip for the menu.

  if (idleWhitenPending) {
    // Idle anti-fade pass: full-drive every pixel (FAST would skip unchanged
    // ones and leave the gray drift in place) -- see loop().
    idleWhitenPending = false;
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  } else {
    renderer.displayBuffer(cleanInitialRefresh && !firstRenderDone ? HalDisplay::HALF_REFRESH
                                                                   : HalDisplay::FAST_REFRESH);
  }

  if (!firstRenderDone) LOG_INF("HOME", "first frame drawn %lums after enter", millis() - enterMs);
  // The first frame already draws every cached thumb, and loadRecentCovers()
  // requests its own redraw when it generates one, so it runs straight after the
  // first frame instead of behind a second, identical refresh (~0.6s on the X3).
  firstRenderDone = true;
  if (!recentsLoaded && !recentsLoading) {
    recentsLoading = true;
    const int themeThumbHeight = GUI.homeCoverThumbHeight(renderer);
    loadRecentCovers(themeThumbHeight > 0 ? themeThumbHeight : metrics.homeCoverHeight);
  }
}

void HomeActivity::onRecentsOpen() { activityManager.goToRecentBooks(); }

void HomeActivity::onFileBrowserOpen() { activityManager.goToFileBrowser(); }

void HomeActivity::onLibraryOpen() { activityManager.goToLibrary(); }

void HomeActivity::onStatsOpen() {
  startActivityForResult(std::make_unique<StatsActivity>(renderer, mappedInput), [](const ActivityResult&) {});
}

void HomeActivity::onSettingsOpen() { activityManager.goToSettings(); }

void HomeActivity::onFouladEbooksOpen() {
  // Reboot into the browser on a fresh heap (see SilentRestart.h): OPDS
  // browsing from a fragmented session heap ended in OOM aborts on-device.
  // Does not return.
  silentRestartToFouladEbooks();
}
