#pragma once

#include <Epub/Page.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "../Activity.h"

class DictionaryWordSelectActivity final : public Activity {
 public:
  // presetQuery: text already chosen elsewhere (the reader's selection, which can
  // span several words) -- looked up straight away; the word picker stays
  // underneath for a second try.
  DictionaryWordSelectActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::shared_ptr<Page> page,
                               int readerFontId, int marginLeft, int marginTop, std::string presetQuery = {})
      : Activity("DictionaryWordSelect", renderer, mappedInput),
        page(std::move(page)),
        readerFontId(readerFontId),
        marginLeft(marginLeft),
        marginTop(marginTop),
        presetQuery(std::move(presetQuery)) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isReaderActivity() const override { return true; }

 private:
  struct WordInfo {
    std::string text;
    std::string lookupText;
    int16_t screenX = 0;
    int16_t screenY = 0;
    int16_t width = 0;
    int16_t row = 0;
    int continuationIndex = -1;
    int continuationOf = -1;
    // Extra pixels TextBlock's real render inserted as a tatweel/kashida glyph
    // to justify this word (0 for most words). Selection highlight/redraw must
    // use the same value the real paragraph draw used (see drawSelectionHighlight),
    // or the box undershoots the actual painted ink and leaves a sliver of the
    // original glyphs showing through -- most visible on the word's lead
    // letters for RTL text, looking like a duplicated first letter.
    uint16_t kashidaExtraPx = 0;
  };

  struct Row {
    int16_t y = 0;
    std::vector<int> wordIndices;
  };

  struct SelectionRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
  };

  struct SelectionRegionCache {
    SelectionRect rect;
    uint8_t* buffer = nullptr;
    size_t capacity = 0;
    size_t size = 0;
    bool stored = false;
  };

  static constexpr size_t MAX_SELECTION_REGIONS = 2;

  std::shared_ptr<Page> page;
  int readerFontId = 0;
  int marginLeft = 0;
  int marginTop = 0;
  std::vector<WordInfo> words;
  std::vector<Row> rows;
  int currentRow = 0;
  int currentWordInRow = 0;
  SelectionRegionCache selectionRegions[MAX_SELECTION_REGIONS];
  size_t selectionRegionCount = 0;

  void extractWords();
  void prepareReaderFontMetrics();
  int measureWordWidth(const char* text) const;
  // readerFontId is always the Latin reading font (Bitter/Lexend Deca), even for
  // an Arabic book -- GfxRenderer::drawText resolves Arabic text to a taller
  // Arabic font internally (see ArabicFontSystem), so a highlight/region box
  // sized off readerFontId's own line height clips Arabic glyphs whenever the
  // resolved Arabic font's ascender+descender exceeds it (worst with Cairo,
  // whose real metrics run ~1.87x em vs Bitter's ~1.0x). Mirrors
  // ChapterHtmlSlimParser::computeLineHeight's max() approach for page layout.
  int lineHeightForWord(const WordInfo& word) const;
  void mergeHyphenatedWords();
  void moveRow(int delta);
  void moveWord(int delta);
  void lookupSelectedWord();
  void lookupQuery(const std::string& query);
  std::string presetQuery;
  void updateSelectionHighlight();
  bool redrawSelectionFast();
  void prewarmCurrentSelectionText() const;
  size_t collectSelectionRects(SelectionRect* rects, size_t maxRects) const;
  bool storeSelectionBaseRegions();
  bool restoreSelectionBaseRegions() const;
  void invalidateSelectionRegionCache();
  void freeSelectionRegionCache();
  void drawSelectionHighlight();
};
