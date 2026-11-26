// BuiltinFontKerningTest — built-in fonts store kerning in the split-class /
// sparse (CSR) form with kernMatrix == nullptr, so EpdFont::getKerning() must
// read that form. These tests run against real generated font headers: if the
// font tables and the reader ever disagree on the format (e.g. a merge takes
// regenerated fonts from one side and EpdFont.cpp from the other), kerning
// silently drops to zero and every check here fails.

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "EpdFont.h"
#include "EpdFontData.h"
#include "builtinFonts/inter_12_regular.h"
#include "builtinFonts/lexenddeca_14_regular.h"
#include "builtinFonts/tajawal_14_regular.h"

namespace {

struct NamedFont {
  const char* name;
  const EpdFontData* data;
};

const NamedFont kFonts[] = {
    {"inter_12_regular", &inter_12_regular},
    {"lexenddeca_14_regular", &lexenddeca_14_regular},
    {"tajawal_14_regular", &tajawal_14_regular},
};

// First codepoint mapped to each class, indexed by class id (0 = unused).
std::vector<uint32_t> representatives(const uint16_t* codepoints, const uint8_t* classIds, uint16_t count,
                                      uint8_t classCount) {
  std::vector<uint32_t> reps(classCount + 1u, 0);
  for (uint16_t i = 0; i < count; i++) {
    if (classIds[i] != 0 && reps[classIds[i]] == 0) reps[classIds[i]] = codepoints[i];
  }
  return reps;
}

}  // namespace

TEST(BuiltinFontKerning, FontsUseSparseSplitForm) {
  for (const auto& f : kFonts) {
    SCOPED_TRACE(f.name);
    EXPECT_EQ(f.data->kernMatrix, nullptr);
    ASSERT_NE(f.data->kernRowOffsets, nullptr);
    ASSERT_NE(f.data->kernLeftCodepoints, nullptr);
    ASSERT_NE(f.data->kernRightCodepoints, nullptr);
  }
}

// Every stored (left class, right class) entry must come back out of
// getKerning() unchanged for a codepoint pair belonging to those classes.
TEST(BuiltinFontKerning, EveryStoredEntryIsReturned) {
  for (const auto& f : kFonts) {
    SCOPED_TRACE(f.name);
    const EpdFontData* d = f.data;
    const EpdFont font(d);
    const auto left =
        representatives(d->kernLeftCodepoints, d->kernLeftClassIds, d->kernLeftEntryCount, d->kernLeftClassCount);
    const auto right =
        representatives(d->kernRightCodepoints, d->kernRightClassIds, d->kernRightEntryCount, d->kernRightClassCount);

    int nonZero = 0;
    for (uint8_t lc = 1; lc <= d->kernLeftClassCount; lc++) {
      if (left[lc] == 0) continue;
      for (uint16_t i = d->kernRowOffsets[lc - 1]; i < d->kernRowOffsets[lc]; i++) {
        const uint8_t rc = d->kernSparseCols[i] + 1;
        if (right[rc] == 0) continue;
        ASSERT_EQ(font.getKerning(left[lc], right[rc]), d->kernSparseValues[i])
            << "left U+" << std::hex << left[lc] << " right U+" << right[rc];
        if (d->kernSparseValues[i] != 0) nonZero++;
      }
    }
    EXPECT_GT(nonZero, 0);
  }
}

// Latin fonts must kern the classic "AV" / "To" pairs.
TEST(BuiltinFontKerning, LatinClassicPairsKerned) {
  for (const EpdFontData* d : {&inter_12_regular, &lexenddeca_14_regular}) {
    const EpdFont font(d);
    EXPECT_NE(font.getKerning('A', 'V'), 0);
    EXPECT_NE(font.getKerning('T', 'o'), 0);
  }
}

TEST(BuiltinFontKerning, UnkernedPairsAreZero) {
  const EpdFont font(&lexenddeca_14_regular);
  EXPECT_EQ(font.getKerning(0x10000, 'A'), 0);  // outside the BMP class tables
  EXPECT_EQ(font.getKerning('A', 0x4E00), 0);   // CJK is never kerned
}
