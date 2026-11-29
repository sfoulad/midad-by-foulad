#pragma once

#include <EpdFontFamily.h>
#include <HalDisplay.h>

namespace BidiUtils {
// Paragraph base direction for the Unicode BiDi algorithm (UAX#9).
// AUTO: scan text for first strong directional character (P2/P3 rules)
// LTR:  force left-to-right paragraph embedding level
// RTL:  force right-to-left paragraph embedding level
enum class BidiBaseDir : signed char { AUTO = -1, LTR = 0, RTL = 1 };
}  // namespace BidiUtils

namespace ArabicTextMarkers {
// True if `text` is exactly the Bismillah marker sequence drawn by
// GfxRenderer::drawArabicText's dedicated Bismillah branch. Exposed so
// ParsedText::extractLine can force center alignment on the Bismillah's own
// paragraph regardless of the reader's paragraph-alignment setting -- every
// printed Mushaf centers it, and CSS text-align alone can't win that fight
// since BlockStyle::fromCssStyle lets the user's setting override the book's
// CSS unless "Book's Style" is explicitly selected (see its comment).
bool isBismillah(const char* text);
}  // namespace ArabicTextMarkers

class FontCacheManager;
class SdCardFont;
class TtfEpdFont;

#include <array>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "Bitmap.h"
#include "FontVariantProvider.h"

namespace glyphBitmap {
struct Frame;
}

// Color representation: uint8_t mapped to 4x4 Bayer matrix dithering levels
// 0 = transparent, 1-16 = gray levels (white to black)
enum Color : uint8_t { Clear = 0x00, White = 0x01, LightGray = 0x05, DarkGray = 0x0A, Black = 0x10 };

class GfxRenderer {
 public:
  enum RenderMode { BW, GRAYSCALE_LSB, GRAYSCALE_MSB };

  // Logical screen orientation from the perspective of callers
  enum Orientation {
    Portrait,                  // 480x800 logical coordinates (current default)
    LandscapeClockwise,        // 800x480 logical coordinates, rotated 180° (swap top/bottom)
    PortraitInverted,          // 480x800 logical coordinates, inverted
    LandscapeCounterClockwise  // 800x480 logical coordinates, native panel orientation
  };

 private:
  static constexpr size_t BW_BUFFER_CHUNK_SIZE = 8000;  // 8KB chunks to allow for non-contiguous memory

  HalDisplay& display;
  RenderMode renderMode;
  mutable bool absoluteGrayPlanes = false;
  bool ditherImagesInBw = false;
  Orientation orientation;
  bool fadingFix;
  bool darkMode_ = false;
  uint8_t* frameBuffer = nullptr;
  uint32_t frameBufferLoans = 0;
  uint16_t panelWidth = HalDisplay::DISPLAY_WIDTH;
  uint16_t panelHeight = HalDisplay::DISPLAY_HEIGHT;
  uint16_t panelWidthBytes = HalDisplay::DISPLAY_WIDTH_BYTES;
  uint32_t frameBufferSize = HalDisplay::BUFFER_SIZE;
  std::vector<uint8_t*> bwBufferChunks;
  std::map<int, EpdFontFamily> fontMap;
  int arabicFontId_ = 0;  // 0 = no Arabic font loaded; see setArabicFontId()
  // Per-caller-fontId Arabic font overrides (e.g. SMALL_FONT_ID -> the 8pt Arabic
  // font), so Arabic text renders at the same size/baseline as whatever Latin font
  // the caller requested instead of always falling back to arabicFontId_'s single
  // fixed size. See setArabicFontIdForFontId()/resolveArabicFontId().
  std::map<int, int> arabicFontIdByFontId_;
  // Font to source Arabic-Indic digit glyphs (U+0660-0669) from for the code-drawn
  // ayah-end marker in drawArabicText/getArabicTextWidth, INSTEAD of whatever the
  // active reading font is. 0 = none set (falls back to the active font). See
  // setArabicDigitFallbackFontId() for why this needs to be independent of
  // arabicFontId_.
  int arabicDigitFallbackFontId_ = 0;
  // Font to source the real Bismillah ligature glyph (U+FDFD) from, for the
  // Bismillah marker in drawArabicText/getArabicTextWidth -- UthmanicHafs itself
  // lacks this glyph (see QuranCommon's font-registration comment in main.cpp).
  // 0 = none set (marker falls through to the plain-text path, which has no
  // glyph for U+FDFD and silently renders nothing -- matches the "missing glyph"
  // behavior used everywhere else in this file rather than special-casing it).
  int bismillahFontId_ = 0;
  // Font to source the calligraphic surah-name glyphs from, for the surah-banner
  // marker in drawArabicText/getArabicTextWidth -- surah-name-v4.ttf has no cmap
  // entries at all (see SurahNameV4's NOTICE.md), so no reading font could ever
  // supply these regardless of which one is active. 0 = none set (marker falls
  // through to the plain-text path, same missing-glyph behavior as bismillahFontId_).
  int surahBannerFontId_ = 0;
  // Font to source the surah banner's two small caption labels (ayah count,
  // revelation order) from, deliberately smaller/independent of both the
  // active reading font and surahBannerFontId_ -- a genuinely small font
  // rasterized at its own size, not the reading font runtime-scaled down (that
  // was tried first: renderCharScaled's half-scale rounding accumulates enough
  // error across a whole shaped, letter-joining word to visibly overlap
  // strokes -- fine for the isolated 1-3 digit runs it was designed for
  // elsewhere in this file, not for a multi-letter word). 0 = none set (falls
  // back to the resolved reading font, same as before this existed).
  int surahBannerLabelFontId_ = 0;
  // fontIds (keys of arabicFontIdByFontId_) whose Arabic text should sit on the
  // REQUESTED Latin font's baseline (baseline = y + Latin ascender) instead of the
  // Arabic font's own, much taller, nominal ascender. The Noto Arabic fonts reserve
  // enormous headroom above baseline for stacked diacritics (10pt: ascender 29px vs
  // the UI font's 21px at 10pt -- Inter; was Ubuntu's 20px), so anchoring by the
  // Arabic ascender pushes every Arabic string ~8px lower than the Latin text the
  // fixed UI geometry (30px list rows, 40px button hints, 45px header) was sized
  // for -- clipping the bottom of the glyphs. Plain, undiacritized UI labels never
  // use that headroom (measured worst-case ink above baseline across all shaped
  // presentation forms at 10pt: 21px, exactly at Inter's own 21px ascender; was
  // barely above Ubuntu's 20px), so sharing the Latin baseline both fits the
  // existing geometry and vertically aligns mixed Arabic/Latin strings.
  // Reading-text mappings deliberately stay unmatched: EPUB body rows are already
  // sized for the full Arabic line height and real book text does carry
  // diacritics that need the taller headroom.
  std::set<int> arabicBaselineMatchFontIds_;
  // Mutable because ensureSdCardFontReady() is const (called from layout code
  // that holds a const GfxRenderer&) but triggers SD card reads and heap
  // allocation inside the SdCardFont objects. Same pragmatic compromise as
  // fontCacheManager_ below.
  mutable std::map<int, SdCardFont*> sdCardFonts_;
  mutable std::map<int, uint16_t> sdCardFontScales_;  // fontId -> 8.8 fixed point scale (256=1.0x)
  // TTF (vector) fonts: rebuilt per page by ensureSdCardFontReady(). Mutable for
  // the same reason as sdCardFonts_ (const layout path triggers a rebuild).
  mutable std::map<int, TtfEpdFont*> ttfFonts_;

  // Mutable because drawText() is const but needs to delegate scan-mode
  // recording to the (non-const) FontCacheManager. Same pragmatic compromise
  // as before, concentrated in a single pointer instead of four fields.
  mutable FontCacheManager* fontCacheManager_ = nullptr;

  // One-shot refresh promotion (see promoteNextRefresh). Mutable because
  // Display entry points are const but must consume the flag.
  mutable bool promotedRefreshPending_ = false;
  mutable HalDisplay::RefreshMode promotedRefresh_ = HalDisplay::FAST_REFRESH;
  // Swap in (and clear) the promoted mode, if one is pending.
  HalDisplay::RefreshMode applyPromotedRefresh(HalDisplay::RefreshMode refreshMode) const;

  // Tiled grayscale strip target. When active, drawPixel()/clearScreen()
  // operate on a caller-owned scratch holding one horizontal band of physical
  // rows [_stripY0, _stripY0 + _stripRows) (panelWidthBytes wide) instead of
  // the shared framebuffer, clipping pixels outside the band. Lets grayscale
  // planes render band-by-band straight to the controller without destroying
  // the BW framebuffer (no storeBwBuffer). Mutable because the render path is
  // const. See beginStripTarget()/endStripTarget().
  mutable uint8_t* _stripBuf = nullptr;
  mutable int _stripY0 = 0;
  mutable int _stripRows = 0;
  mutable bool _stripActive = false;
  mutable int clipLeft_ = 0;
  mutable int clipTop_ = 0;
  mutable int clipRight_ = 32767;
  mutable int clipBottom_ = 32767;

  // Shared implementation of drawCenteredTextWrapped() and measureWrappedTextHeight():
  // one greedy word-wrap loop, with drawing switched off for the measuring caller, so the
  // measured height and the drawn height cannot drift apart.
  int layoutCenteredTextWrapped(int fontId, int y, int maxWidth, const char* text, int maxLines, bool black,
                                EpdFontFamily::Style style, bool draw) const;

  // CJK UI font fallback map: primary (built-in, Latin-only) UI font id -> a
  // size-matched SD-card font id that carries CJK glyphs. When a string drawn
  // or measured with a mapped primary font contains a CJK codepoint the primary
  // cannot render, the whole string is routed to the mapped fallback so it
  // appears at the same point size as the surrounding UI text. Populated by the
  // app-level SD font setup when an SD family is loaded. See resolveTextFontId().
  std::map<int, int> fallbackFontMap_;
  FontVariantProvider fontVariantProvider_;

  // If `text` contains a CJK codepoint that `fontId` cannot render and `fontId`
  // has a registered fallback, returns the fallback id; otherwise returns
  // fontId unchanged. The whole string is routed as a unit so each draw/measure
  // call stays single-font (consistent bit depth, metrics, wrapping).
  int resolveTextFontId(int fontId, const char* text, EpdFontFamily::Style style) const;

  // Batch-load `text`'s glyphs into an SD-card font's resident mini tables
  // before a per-glyph measure/draw loop runs. Called when resolveTextFontId
  // redirected a string to the SD fallback: UI screens (file browser, home)
  // draw those strings without the reader's PrewarmScope, and every glyph
  // would otherwise fault through SdCardFont::onGlyphMiss — one .cpfont file
  // open + seek + read per glyph, per redraw, through an 8-slot overflow ring
  // (#2725). One prewarm per string costs a single file open; re-measuring or
  // re-drawing resident glyphs is a RAM-only subset check. No-op for built-in
  // fonts.
  void ensureSdGlyphsResident(int fontId, const char* text, EpdFontFamily::Style style, bool metadataOnly) const;

  void renderChar(const EpdFontFamily& fontFamily, uint32_t cp, int* x, int* y, bool pixelState,
                  EpdFontFamily::Style style) const;
  // Arabic font to actually use for a caller-requested fontId: the specific
  // per-fontId override if one was registered via setArabicFontIdForFontId(),
  // otherwise the single default arabicFontId_.
  int resolveArabicFontId(int fontId) const {
    const auto it = arabicFontIdByFontId_.find(fontId);
    return it != arabicFontIdByFontId_.end() ? it->second : arabicFontId_;
  }
  void freeBwBufferChunks();
  template <Color color>
  void drawPixelDither(int x, int y) const;
  template <Color color>
  void fillArc(int maxRadius, int cx, int cy, int xDir, int yDir) const;
  // Byte-aligned, orientation-specialized rectangle fill. Rotates the rect's
  // two opposing corners into physical-framebuffer space once, then walks each
  // physical row with head-mask / middle memset / tail-mask byte writes — no
  // per-pixel rotation, no per-pixel RMW.
  template <Color color>
  void fillRectImpl(int x, int y, int width, int height) const;

 public:
  explicit GfxRenderer(HalDisplay& halDisplay)
      : display(halDisplay), renderMode(BW), orientation(Portrait), fadingFix(false) {}
  ~GfxRenderer() { freeBwBufferChunks(); }

  // Public view of resolveArabicFontId() for cache-key purposes: the Arabic
  // font that Arabic text drawn with this fontId actually renders in. Section
  // layout caches must include it -- changing the Arabic reading font/size
  // otherwise leaves the Latin fontId untouched and stale layouts keep loading.
  int getArabicFontIdFor(const int fontId) const { return resolveArabicFontId(fontId); }

  static constexpr int VIEWABLE_MARGIN_TOP = 9;
  static constexpr int VIEWABLE_MARGIN_RIGHT = 3;
  static constexpr int VIEWABLE_MARGIN_BOTTOM = 3;
  static constexpr int VIEWABLE_MARGIN_LEFT = 3;

  // Setup
  void begin();  // must be called right after display.begin()
  void insertFont(int fontId, EpdFontFamily font);
  // Clears both the flash-font map and any SD-font registration for fontId.
  // Coupled to avoid dangling SdCardFont* in sdCardFonts_ when callers free
  // the underlying SdCardFont and forget the SD-side unregister.
  void removeFont(int fontId) {
    fontMap.erase(fontId);
    sdCardFonts_.erase(fontId);
    sdCardFontScales_.erase(fontId);
  }
  void setFontCacheManager(FontCacheManager* m) { fontCacheManager_ = m; }
  FontCacheManager* getFontCacheManager() const { return fontCacheManager_; }
  // Batch-prewarm CJK fallback glyphs for a screenful of static strings in ONE
  // SD pass. List screens redraw every visible row on each repaint; without an
  // up-front batch each row's draw prewarms per-string, and under heap
  // pressure (union merge disabled) each string evicts the previous one — SD
  // reads on every repaint forever. Call once when the screen's strings are
  // known (data load); later measures/draws become RAM-only subset hits.
  // No-op when nothing routes to an SD fallback.
  // The getter form fetches strings one at a time (allocation-free — callers
  // must NOT build a concatenated std::string: its bare-new growth aborts on
  // the heap-tight screens this exists for). A null getter result skips that
  // index.
  using TextGetter = const char* (*)(const void* ctx, uint32_t index);
  void prewarmFallbackText(int fontId, TextGetter getter, const void* ctx, uint32_t textCount,
                           EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  void prewarmFallbackText(int fontId, const char* text, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  bool isFontCacheScanning() const;
  const std::map<int, EpdFontFamily>& getFontMap() const { return fontMap; }
  // Default Arabic font (0 = none loaded), used for any fontId with no specific
  // override registered via setArabicFontIdForFontId() below. Set by ArabicFontSystem
  // once an Arabic font is loaded via insertFont(); drawArabicText/getArabicTextWidth
  // render from this font for callers with no per-fontId mapping, since none of the
  // built-in Latin fonts carry Arabic glyphs.
  void setArabicFontId(int fontId) { arabicFontId_ = fontId; }
  // Font to source Arabic-Indic digit glyphs from for the ayah-end marker, always,
  // regardless of which font is active for reading. Reading fonts are free to omit
  // decorative/rare glyphs -- a previous built-in reading face lacked Arabic-Indic
  // digits entirely (real-device evidence: the marker rendered as an empty numberless
  // circle) -- but the marker must look the same on every single page no matter which
  // reading font a book requests, so its digits deliberately don't come from
  // arabicFontId_/resolveArabicFontId() at all. Callers should pass a font guaranteed
  // to always be registered (e.g. a built-in UI-tier Arabic font set once at boot),
  // not something that depends on user configuration.
  void setArabicDigitFallbackFontId(int fontId) { arabicDigitFallbackFontId_ = fontId; }
  // Font to source the Bismillah ligature glyph (U+FDFD) from. Same "independent of
  // arabicFontId_/whatever reading font is active" reasoning as
  // setArabicDigitFallbackFontId() above -- the Bismillah must render as the real
  // ligature glyph regardless of which font the current book/Quran is using to read.
  void setBismillahFontId(int fontId) { bismillahFontId_ = fontId; }
  // Font to source the calligraphic surah-name glyphs from. Same "independent of
  // arabicFontId_" reasoning as setBismillahFontId() above.
  void setSurahBannerFontId(int fontId) { surahBannerFontId_ = fontId; }
  // Font to source the surah banner's small caption labels from. Same
  // "independent of arabicFontId_" reasoning as setBismillahFontId() above.
  void setSurahBannerLabelFontId(int fontId) { surahBannerLabelFontId_ = fontId; }
  // Registers an Arabic font to use specifically when the caller requests `fontId`
  // (e.g. SMALL_FONT_ID -> the 8pt Arabic font), so Arabic text matches the size and
  // baseline of whatever Latin font the caller asked for instead of always rendering
  // at arabicFontId_'s single fixed size. ArabicFontSystem registers these for the
  // built-in default; cleared when an SD-card Arabic font override is active so that
  // override applies uniformly via arabicFontId_ instead.
  // matchLatinBaseline=true additionally anchors the Arabic text on the requested
  // Latin font's baseline so it fits fixed Latin-sized UI geometry -- see
  // arabicBaselineMatchFontIds_ above. Use for UI-font mappings only, never for
  // reading-text mappings.
  void setArabicFontIdForFontId(int fontId, int arabicFontId, bool matchLatinBaseline = false) {
    arabicFontIdByFontId_[fontId] = arabicFontId;
    if (matchLatinBaseline) {
      arabicBaselineMatchFontIds_.insert(fontId);
    } else {
      arabicBaselineMatchFontIds_.erase(fontId);
    }
  }
  void clearArabicFontIdMappings() {
    arabicFontIdByFontId_.clear();
    arabicBaselineMatchFontIds_.clear();
  }
  // Public wrapper so callers (e.g. a Settings preview pane) can see which Arabic
  // font a given caller fontId currently resolves to, without duplicating the
  // per-fontId-override-vs-catch-all lookup logic.
  int getResolvedArabicFontId(int fontId) const { return resolveArabicFontId(fontId); }
  void registerSdCardFont(int fontId, SdCardFont* font) { sdCardFonts_[fontId] = font; }
  void unregisterSdCardFont(int fontId) { removeFont(fontId); }
  void clearSdCardFonts() {
    sdCardFonts_.clear();
    sdCardFontScales_.clear();
  }
  void registerSdCardFontScale(int fontId, uint16_t scale) { sdCardFontScales_[fontId] = scale; }
  void clearSdCardFontScales() { sdCardFontScales_.clear(); }
  uint16_t getSdCardFontScale(int fontId) const {
    auto it = sdCardFontScales_.find(fontId);
    return (it != sdCardFontScales_.end()) ? it->second : 256;
  }
  const std::map<int, SdCardFont*>& getSdCardFonts() const { return sdCardFonts_; }
  bool isSdCardFont(int fontId) const { return sdCardFonts_.count(fontId) > 0; }
  // TTF (vector) fonts rendered via TtfEpdFont/FreeInkFont. Registered like an
  // ordinary EpdFontFamily (insertFont), plus tracked here so ensureSdCardFontReady()
  // rebuilds their per-page glyph set on demand — the eager analogue of the SD
  // font prewarm. The TtfEpdFont is owned by the caller (SdCardFontSystem).
  void registerTtfFont(int fontId, TtfEpdFont* font) { ttfFonts_[fontId] = font; }
  void unregisterTtfFont(int fontId) { ttfFonts_.erase(fontId); }
  const std::map<int, TtfEpdFont*>& getTtfFonts() const { return ttfFonts_; }
  // Register/clear size-matched CJK UI fallbacks (see fallbackFontMap_).
  // setFallbackFont maps a primary UI font id to an SD font id of the same size.
  void setFallbackFont(int primaryFontId, int fallbackFontId) { fallbackFontMap_[primaryFontId] = fallbackFontId; }
  void clearFallbackFonts() { fallbackFontMap_.clear(); }

  void setFontVariantProvider(const FontVariantProvider& provider) { fontVariantProvider_ = provider; }
  int resolveFontVariant(const int fontId, const float scale) const {
    return fontVariantProvider_.resolveFont(fontId, scale);
  }
  // True when fontId is registered, loading it through the variant provider if needed.
  bool ensureFontLoaded(const int fontId) const {
    if (fontMap.count(fontId) != 0) return true;
    return fontVariantProvider_.load && fontVariantProvider_.load(fontVariantProvider_.ctx, fontId) &&
           fontMap.count(fontId) != 0;
  }
  // Ensure SD card font glyph data is loaded for the given text. Called from layout code
  // (which holds a const GfxRenderer&) before measuring word widths. Safe to call on non-SD fonts (no-op).
  // styleMask: bitmask of styles to prepare (bit 0=regular, 1=bold, 2=italic, 3=bold-italic).
  void ensureSdCardFontReady(int fontId, const char* utf8Text, uint8_t styleMask = 0x0F) const;
  // Packed variant for the paragraph layout path: each segment holds
  // consecutive NUL-terminated words (WordStore chunks), so a whole paragraph
  // is scanned without materializing per-word strings.
  void ensureSdCardFontReady(int fontId, const char* const* segments, const size_t* segmentLens, size_t segmentCount,
                             bool includeSpace, bool includeHyphen, uint8_t styleMask = 0x0F,
                             bool includeSmallCaps = false) const;

  // Orientation control (affects logical width/height and coordinate transforms)
  void setOrientation(const Orientation o) { orientation = o; }
  Orientation getOrientation() const { return orientation; }

  // Fading fix control
  void setFadingFix(const bool enabled) { fadingFix = enabled; }
  // Global dark mode: the framebuffer (and grayscale planes) are inverted at
  // the moment pixels are pushed to the panel, then restored -- so EVERY
  // consumer (reader incl. Arabic shaping/markers, games, home theme, status
  // bar) flips with zero per-activity code, and anything that reads the
  // framebuffer (screenshots, sleep-frame save, region cache, grayscale
  // re-sync) still sees normal polarity. Grays invert symmetrically (2-bit
  // planes are bitwise-NOTed, so AA edges stay correct around white-on-black
  // text); photos render as negatives -- accepted v1 tradeoff.
  void setDarkMode(const bool enabled) { darkMode_ = enabled; }
  bool isDarkMode() const { return darkMode_; }

  // Screen ops
  int getScreenWidth() const;
  int getScreenHeight() const;
  void tapToLogical(float nx, float ny, int& outX, int& outY) const;
  // forceCleanBaseOnHalf: see HalDisplay::displayBuffer's own comment. Defaults
  // to true (existing behavior); the reader's periodic ghost-cleanup refresh
  // is the one caller that passes false.
  void displayBuffer(HalDisplay::RefreshMode refreshMode = HalDisplay::FAST_REFRESH,
                     bool forceCleanBaseOnHalf = true) const;
  // One-shot: the next displayBuffer(), displayBufferAsync(), or
  // displayGrayscaleBase() call uses `mode`
  // instead of what its caller asked for, then the override clears itself.
  // Lets a closing overlay (the control center's refresh tile) hand a
  // ghost-cleanup waveform to the repaint of whatever screen is underneath,
  // which it cannot reach directly.
  void promoteNextRefresh(const HalDisplay::RefreshMode mode) const {
    promotedRefreshPending_ = true;
    promotedRefresh_ = mode;
  }
  // Non-blocking form: starts the panel waveform and returns so CPU work (the
  // grayscale plane render) can overlap the panel's refresh time. The
  // framebuffer must stay untouched until waitRefreshComplete() -- safe to
  // read/invert again once this call itself returns (the SDK's "push" step is
  // synchronous; the panel refreshes afterward from its own RAM copy, not by
  // re-reading ours). Falls back to the blocking displayBuffer() when fading
  // fix is active: the async SDK primitive has no turnOffScreen hook, which
  // the fix relies on.
  void displayBufferAsync(HalDisplay::RefreshMode refreshMode = HalDisplay::FAST_REFRESH,
                          bool forceCleanBaseOnHalf = true) const;
  // Block until a pending async refresh completes (no-op when none is).
  void waitRefreshComplete() const;
  // True when displayBufferAsync() genuinely overlaps (panel driver defers
  // the wait); false where it silently falls back to blocking. Callers can
  // skip overlap scaffolding (e.g. whole-plane grayscale buffers) when there
  // is nothing to overlap. Also false whenever fading fix is active, since
  // displayBufferAsync() always takes the blocking fallback in that case.
  bool supportsAsyncRefresh() const;
  // True when the display can overlap an ordinary B/W refresh with grayscale
  // composition without bypassing a required grayscale base waveform.
  HalDisplay::GrayscaleCapabilities grayscaleCapabilities(
      HalDisplay::GrayscaleMode mode = HalDisplay::GrayscaleMode::Overlay) const;
  // Compatibility queries for Overlay mode.
  bool supportsAsyncGrayscaleBase() const;
  // EXPERIMENTAL: Windowed update - display only a rectangular region
  // void displayWindow(int x, int y, int width, int height) const;
  void invertScreen() const;
  void clearScreen(uint8_t color = 0xFF) const;
  void getOrientedViewableTRBL(int* outTop, int* outRight, int* outBottom, int* outLeft) const;

  // Tiled grayscale strip target. While active, drawPixel() and clearScreen()
  // operate on `scratch` (panelWidthBytes * stripRows bytes, holding physical
  // rows [stripY0, stripY0 + stripRows)) instead of the framebuffer; pixels
  // whose physical row falls outside the band are clipped. The clip is applied
  // after the orientation rotate, so it is orientation-agnostic. Used to render
  // grayscale planes band-by-band without a full second buffer.
  void beginStripTarget(uint8_t* scratch, int stripY0, int stripRows) const;
  void endStripTarget() const;

  // Band culling for tiled grayscale. Takes a glyph bounding box in logical
  // screen coords and returns false only when a strip is active AND the box's
  // physical y-extent lies entirely outside the active band, letting callers
  // skip an expensive bitmap decode. Returns true when no strip is active.
  // Corners are rotated to physical, so it is orientation-aware.
  bool glyphIntersectsStrip(int x0, int y0, int x1, int y1) const;

  // Active pixel-write target for raw writers (DirectPixelWriter) that bypass
  // drawPixel for speed. When a strip target is active these return the band
  // scratch plus its physical-row origin and extent; otherwise the full
  // framebuffer ([0, panelHeight)). Writers subtract the origin and clip to the
  // extent, so they honor tiled-grayscale banding without per-pixel method calls.
  uint8_t* getWriteTarget() const { return _stripActive ? _stripBuf : frameBuffer; }
  int getWriteOriginY() const { return _stripActive ? _stripY0 : 0; }
  int getWriteRows() const { return _stripActive ? _stripRows : panelHeight; }

  // Drawing
  // UI drawing clip in logical coordinates; independent of panel orientation.
  std::array<int, 4> getClipRect() const {
    return {clipLeft_, clipTop_, clipRight_ - clipLeft_, clipBottom_ - clipTop_};
  }
  void setClipRect(int x, int y, int width, int height) const {
    clipLeft_ = x;
    clipTop_ = y;
    clipRight_ = x + width;
    clipBottom_ = y + height;
  }
  void drawPixel(int x, int y, bool state = true) const;
  // Draw glyph ink with clipping and orientation resolved once per glyph.
  void drawGlyphBitmap(const uint8_t* bitmap, int width, int height, const glyphBitmap::Frame& frame, bool twoBit,
                       RenderMode mode, bool state) const;
  void drawLine(int x1, int y1, int x2, int y2, bool state = true) const;
  void drawLine(int x1, int y1, int x2, int y2, int lineWidth, bool state) const;
  void drawArc(int maxRadius, int cx, int cy, int xDir, int yDir, int lineWidth, bool state) const;
  void drawRect(int x, int y, int width, int height, bool state = true) const;
  void drawRect(int x, int y, int width, int height, int lineWidth, bool state) const;
  void drawRoundedRect(int x, int y, int width, int height, int lineWidth, int cornerRadius, bool state) const;
  void drawRoundedRect(int x, int y, int width, int height, int lineWidth, int cornerRadius, bool roundTopLeft,
                       bool roundTopRight, bool roundBottomLeft, bool roundBottomRight, bool state) const;
  void maskRoundedRectOutsideCorners(int x, int y, int width, int height, int radius, Color color = Color::White) const;
  void fillRect(int x, int y, int width, int height, bool state = true) const;
  void fillRectDither(int x, int y, int width, int height, Color color) const;
  void fillRoundedRect(int x, int y, int width, int height, int cornerRadius, Color color) const;
  void fillRoundedRect(int x, int y, int width, int height, int cornerRadius, bool roundTopLeft, bool roundTopRight,
                       bool roundBottomLeft, bool roundBottomRight, Color color) const;
  void drawImage(const uint8_t bitmap[], int x, int y, int width, int height) const;
  void drawIcon(const uint8_t bitmap[], int x, int y, int size) const;
  // Return false when NOTHING was painted -- a font-cache scan is in progress, a row
  // buffer could not be allocated, or a row read failed. Callers that have a
  // placeholder must use this instead of assuming a parseable bitmap reached the
  // panel; an empty outlined box otherwise looks identical to a drawn white cover.
  bool drawBitmap(const Bitmap& bitmap, int x, int y, int maxWidth, int maxHeight, float cropX = 0, float cropY = 0,
                  bool whiteAsTransparent = false) const;
  bool drawBitmap1Bit(const Bitmap& bitmap, int x, int y, int maxWidth, int maxHeight) const;
  // Counter-invert content images in the logical framebuffer so output-level
  // dark mode leaves their original polarity unchanged.
  void preserveImagePolarity(int x, int y, int width, int height) const;
  void fillPolygon(const int* xPoints, const int* yPoints, int numPoints, bool state = true) const;

  // Snapshot / restore a screen-coordinate framebuffer region (byte-aligned in
  // panel memory). readFramebufferRegion returns the bytes written to dst, or
  // 0 when the region is empty, offscreen, or exceeds dstCapacity. Pass the
  // same rectangle to writeFramebufferRegion to restore the saved pixels.
  // Enables partial-repaint patterns (e.g. moving a selection highlight)
  // without re-rendering the whole page.
  size_t readFramebufferRegion(int x, int y, int w, int h, uint8_t* dst, size_t dstCapacity) const;
  void writeFramebufferRegion(int x, int y, int w, int h, const uint8_t* src);

  // Text
  // Layout may use advance-only SD font tables; rendered measurement includes kerning and ligatures.
  enum class TextMeasureMode { Layout, Rendered };
  int getTextWidth(int fontId, const char* text, EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                   BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
  void drawCenteredText(int fontId, int y, const char* text, bool black = true,
                        EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                        BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO) const;
  /// Greedy word-wrap of `text` to `maxWidth`, drawn centered, one line per row from `y`
  /// down. Returns the total height consumed, so a caller can lay out whatever follows
  /// without assuming a line count.
  ///
  /// The wrapping counterpart to truncatedText(): use that when a label must stay on one
  /// row (list rows, grid captions), this when losing the tail would lose meaning -- a
  /// sentence telling the user what went wrong and what to do about it. drawCenteredText()
  /// alone does neither and simply overruns the panel, which clips the text at *both*
  /// edges once it is wider than the screen, since the draw is centered.
  ///
  /// Breaks on ASCII spaces only, so it can never split a UTF-8 sequence. A single word
  /// too wide to fit is ellipsized via truncatedText() rather than dropped. On reaching
  /// `maxLines` the remaining text is ellipsized into the final line, so overflow is
  /// always visible as "..." instead of silently vanishing.
  int drawCenteredTextWrapped(int fontId, int y, int maxWidth, const char* text, int maxLines, bool black = true,
                              EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// The height drawCenteredTextWrapped() would consume, without drawing anything. For
  /// callers that must vertically center a wrapped block: the block's height is not known
  /// until the wrap is computed, so the alternative is drawing it twice.
  ///
  /// Shares the wrap loop with the draw path, so the two can never disagree about where
  /// the line breaks fall.
  int measureWrappedTextHeight(int fontId, int maxWidth, const char* text, int maxLines,
                               EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// kashidaExtraPx: extra width (already floored to a whole tatweel-glyph multiple by
  /// the caller) to insert via kashida when this call ends up on the Arabic path --
  /// see ParsedText::computeJustifyPlan. Ignored on the non-Arabic path; Latin
  /// justification keeps using inter-word gap stretching exclusively.
  void drawText(int fontId, int x, int y, const char* text, bool black = true,
                EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO, int kashidaExtraPx = 0,
                int8_t tracking = 0) const;
  // Draws one glyph at scale256/256 of its size with its baseline at baselineY (drop caps).
  // Outlines are bilinearly resampled from the font bitmap, so no larger font is loaded.
  // Returns the scaled advance in pixels.
  int drawScaledCodepoint(int fontId, uint32_t cp, EpdFontFamily::Style style, int x, int baselineY,
                          int scale256) const;
  // Unscaled metrics for laying out drawScaledCodepoint: advance (12.4 fixed point) and top bearing.
  bool getCodepointMetrics(int fontId, uint32_t cp, EpdFontFamily::Style style, int32_t& advanceFP, int& top) const;
  /// Draws a single line within the box [x, x+width): left-aligned as normal, but
  /// right-aligned when the text is Arabic (ScriptDetector::containsArabic), matching
  /// the natural reading direction instead of always anchoring at the box's left edge.
  /// For titles/labels drawn into a fixed-width row or grid cell (list rows, cover grid
  /// captions) where the caller doesn't otherwise track alignment itself.
  void drawTextInWidth(int fontId, int x, int y, int width, const char* text, bool black = true,
                       EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// Arabic-script text path: contextual shaping (isolated/initial/medial/final forms) +
  /// Lam-Alef ligatures via ArabicShaper, then rendered in the already-visual-order the
  /// shaper returns (bypasses MiniBidi entirely -- shaping already reorders). Glyphs come
  /// from a dedicated Arabic font (ArabicFontSystem), not the fontId passed in, since none
  /// of the built-in fonts carry Arabic glyphs. drawText/getTextWidth dispatch here
  /// automatically via ScriptDetector::containsArabic() -- not normally called directly.
  int getArabicTextWidth(int fontId, const char* text, EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                         int kashidaExtraPx = 0) const;
  void drawArabicText(int fontId, int x, int y, const char* text, bool black = true,
                      EpdFontFamily::Style style = EpdFontFamily::REGULAR, int kashidaExtraPx = 0) const;
  int getSpaceWidth(int fontId, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// The active Arabic font's own U+0640 TATWEEL glyph width in pixels, or 0 if it has
  /// none. Layout-time query for kashida justification (ParsedText::computeJustifyPlan).
  int getKashidaGlyphWidth(int fontId, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// Does this single word contain a legal kashida (tatweel) insertion point in the
  /// active Arabic font? See ArabicShaper::hasKashidaPoint.
  bool wordHasKashidaPoint(int fontId, const char* word, EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// Returns the total inter-word advance: fp4::toPixel(spaceAdvance + kern(leftCp,' ') + kern(' ',rightCp)).
  /// Using a single snap avoids the +/-1 px rounding error that arises when space advance and kern are
  /// snapped separately and then added as integers.
  int getSpaceAdvance(int fontId, uint32_t leftCp, uint32_t rightCp, EpdFontFamily::Style style) const;
  /// Returns kerning plus optional tracking between two adjacent codepoints.
  int getKerning(int fontId, uint32_t leftCp, uint32_t rightCp, EpdFontFamily::Style style, int8_t tracking = 0) const;
  int getTextAdvanceX(int fontId, const char* text, EpdFontFamily::Style style, int8_t tracking = 0,
                      BidiUtils::BidiBaseDir baseDir = BidiUtils::BidiBaseDir::AUTO,
                      TextMeasureMode mode = TextMeasureMode::Layout) const;
  int getFontAscenderSize(int fontId) const;
  int getLineHeight(int fontId) const;
  // Explicit line spacing scales font size; the one-argument form returns font metrics.
  int getLineHeight(int fontId, float compression) const;
  std::string truncatedText(int fontId, const char* text, int maxWidth,
                            EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  /// Word-wrap \p text into at most \p maxLines lines, each no wider than
  /// \p maxWidth pixels. Overflowing words and excess lines are UTF-8-safely
  /// truncated with an ellipsis (U+2026).
  std::vector<std::string> wrappedText(int fontId, const char* text, int maxWidth, int maxLines,
                                       EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;

  // Helper for drawing rotated text (90 degrees clockwise, for side buttons)
  void drawTextRotated90CW(int fontId, int x, int y, const char* text, bool black = true,
                           EpdFontFamily::Style style = EpdFontFamily::REGULAR) const;
  int getTextHeight(int fontId) const;

  // Grayscale functions
  void setRenderMode(RenderMode mode);
  RenderMode getRenderMode() const { return renderMode; }
  // Grayscale preconditioning settle pass (no-op on X4). The rect overload
  // takes the gray region in LOGICAL screen coordinates and rotates it to the
  // panel; the no-arg overload settles the full frame. Call after the BW base
  // frame is displayed and before the grayscale planes are written.
  void preconditionGrayscale() const;
  void preconditionGrayscale(int x, int y, int w, int h) const;
  // Display the framebuffer as the base frame for a grayscale overlay that
  // follows (X3: OEM differential base waveform; others: plain display with
  // `fallback`).
  void displayGrayscaleBase(HalDisplay::RefreshMode fallback = HalDisplay::HALF_REFRESH) const;
  bool displayGrayscaleBase(HalDisplay::GrayscaleMode mode,
                            HalDisplay::RefreshMode fallback = HalDisplay::HALF_REFRESH) const;
  void copyGrayscaleLsbBuffers() const;
  void copyGrayscaleMsbBuffers() const;
  void displayGrayBuffer() const;
  // Active input encoding, used when drawing monochrome overlays into planes.
  bool grayPlanesAreAbsolute() const { return absoluteGrayPlanes; }
  // B/W pass: draw 2-bit image pixels as a 2x2 ordered dither instead of
  // "any ink is black". Only for pages that get no image grayscale pass,
  // because overlay gray planes expect every gray pixel black in the base.
  void setDitherImagesInBw(bool enabled) { ditherImagesInBw = enabled; }
  bool imagesDitheredInBw() const { return ditherImagesInBw; }

  // Tiled grayscale (X4): stream one band of a plane straight to controller RAM
  // from `scratch` (panelWidthBytes * numRows, physical rows [yStart, yStart+
  // numRows)), bypassing the framebuffer. supportsStripGrayscale() gates use.
  void writeGrayscalePlaneStrip(bool lsbPlane, const uint8_t* scratch, int yStart, int numRows) const;
  bool supportsStripGrayscale() const;
  // Paper Mono: the base activation is deferred so base + gray planes go out
  // as one waveform. Route the base through displayGrayscaleBase() when true.
  bool combinesGrayscaleBase() const;
  bool storeBwBuffer();  // Returns true if buffer was stored successfully
  // Restore and free the stored buffer. resyncPanelBaseline rewrites the
  // controller's differential baseline to the restored frame — correct after
  // a grayscale render (the glass matches the stored BW plane), WRONG when
  // the glass shows content painted after the store (overlay chrome): the
  // next differential would treat that content as already erased and leave
  // it on the glass. Such callers pass false so the baseline keeps tracking
  // what was last pushed.
  void restoreBwBuffer(bool resyncPanelBaseline = true);
  // Free a stored buffer without restoring it (the page under it changed).
  void discardStoredBwBuffer() { freeBwBufferChunks(); }
  void cleanupGrayscaleWithFrameBuffer() const;

  // Font helpers
  const uint8_t* getGlyphBitmap(const EpdFontData* fontData, const EpdGlyph* glyph) const;

  // Lend the framebuffer's bytes IN PLACE to a blocking build phase (chapter
  // layout): the allocation is never freed, so it cannot move and repeated
  // loans cannot fragment the heap the way a free+realloc cycle measurably
  // did. Rendering is unavailable (getFrameBuffer() is null, hasFrameBuffer()
  // false) until restoreFrameBufferAfterBuild(). The bytes are deposited in
  // buildscratch so a memory-hungry build consumer (e.g. InflateReader's 32KB
  // ring) can claim them instead of allocating from the heap.
  void releaseFrameBufferForBuild();
  // Reclaim the framebuffer: cannot fail (the allocation was never freed).
  // Returns false only if the framebuffer never existed to begin with.
  bool restoreFrameBufferAfterBuild();
  bool hasFrameBuffer() const { return frameBuffer != nullptr; }
  // Bumped by every loan. A loan returns the buffer white, so a caller that ran code which may lend
  // (e.g. a background chapter-build step) compares this to know the page it drew is gone.
  uint32_t frameBufferLoanCount() const { return frameBufferLoans; }

  // RAII form of the loan above, for blocking build regions with early-return
  // error paths: restores on scope exit (or explicitly via end()). Display the
  // popup/screen the panel should hold BEFORE constructing one. Constructing
  // while the framebuffer is already lent yields an inert loan (nesting-safe).
  class FrameBufferLoan {
   public:
    explicit FrameBufferLoan(GfxRenderer& renderer);
    ~FrameBufferLoan() { end(); }
    void end();
    FrameBufferLoan(const FrameBufferLoan&) = delete;
    FrameBufferLoan& operator=(const FrameBufferLoan&) = delete;

   private:
    GfxRenderer& renderer_;
    bool active_ = false;
  };

  // Low level functions
  uint8_t* getFrameBuffer() const;
  size_t getBufferSize() const;
  uint16_t getDisplayWidth() const { return panelWidth; }
  uint16_t getDisplayHeight() const { return panelHeight; }
  uint16_t getDisplayWidthBytes() const { return panelWidthBytes; }

  // Region cache: take a logical (orientation-aware) rect, hit the framebuffer
  // bytes that the rect can have touched, and pump them in or out of a caller-
  // supplied buffer. Used by HomeActivity to snapshot just the cover tile
  // (~16 KB in Portrait) instead of cloning the entire 48 KB framebuffer.
  //
  // getRegionByteSize: required buffer length for the rect at current orientation.
  // copyRegionToBuffer / copyBufferToRegion: false if `bufSize` is smaller than that.
  size_t getRegionByteSize(int logicalX, int logicalY, int logicalW, int logicalH) const;
  bool copyRegionToBuffer(int logicalX, int logicalY, int logicalW, int logicalH, uint8_t* buf, size_t bufSize) const;
  bool copyBufferToRegion(int logicalX, int logicalY, int logicalW, int logicalH, const uint8_t* buf,
                          size_t bufSize) const;
};
