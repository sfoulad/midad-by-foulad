#include <gtest/gtest.h>

#include "FouladEbooksConfig.h"
#include "FouladOpdsHooksPure.h"

TEST(ExtractFouladBookId, CoreBookEntryReturnsItsUuid) {
  EXPECT_EQ(FouladOpdsHooks::extractFouladBookId("urn:midad-core:opds:book:8540fe02-9889-5209-9a6e-af131b47bcb2"),
            "8540fe02-9889-5209-9a6e-af131b47bcb2");
}

TEST(ExtractFouladBookId, LibraryItemReturnsItsUuid) {
  EXPECT_EQ(
      FouladOpdsHooks::extractFouladBookId("urn:midad-core:opds:library-item:f3d25cba-7568-40ee-b12f-785f41c0358d"),
      "f3d25cba-7568-40ee-b12f-785f41c0358d");
  EXPECT_EQ(FouladOpdsHooks::extractFouladBookId("urn:midad-core:opds:library:all"), "");
}

TEST(ExtractFouladBookId, NavigationEntryIsRejected) {
  // A feed/navigation entry must never be parsed as a book id, or its position
  // would overwrite an unrelated book's.
  EXPECT_EQ(FouladOpdsHooks::extractFouladBookId("urn:midad-core:opds:store:language:ar:all-books"), "");
  EXPECT_EQ(FouladOpdsHooks::extractFouladBookId("urn:midad:feed:3"), "");
}

TEST(ExtractFouladBookId, RetiredServerIdIsRejected) {
  EXPECT_EQ(FouladOpdsHooks::extractFouladBookId("urn:opds-library:book:12345"), "");
}

TEST(ExtractFouladBookId, MalformedUuidIsRejected) {
  EXPECT_EQ(FouladOpdsHooks::extractFouladBookId("urn:midad-core:opds:book:"), "");
  EXPECT_EQ(FouladOpdsHooks::extractFouladBookId("urn:midad-core:opds:book:8540fe02-9889-5209-9a6e-af131b47bcb"), "");
  EXPECT_EQ(FouladOpdsHooks::extractFouladBookId("urn:midad-core:opds:book:8540fe02x9889-5209-9a6e-af131b47bcb2"), "");
  EXPECT_EQ(FouladOpdsHooks::extractFouladBookId("urn:midad-core:opds:book:8540fe02-9889-5209-9a6e-af131b47bcbz"), "");
}

TEST(ExtractFouladBookId, UnrelatedPrefixIsRejected) {
  EXPECT_EQ(FouladOpdsHooks::extractFouladBookId("some-other-catalog-id"), "");
}

TEST(ExtractFouladBookId, EmptyStringIsRejected) { EXPECT_EQ(FouladOpdsHooks::extractFouladBookId(""), ""); }

TEST(AcquisitionExtension, XtchMapsToXtchExtension) {
  EXPECT_STREQ(FouladOpdsHooks::acquisitionExtension(OpdsBookFormat::XTCH), ".xtch");
}

TEST(AcquisitionExtension, XtcMapsToXtcExtension) {
  EXPECT_STREQ(FouladOpdsHooks::acquisitionExtension(OpdsBookFormat::XTC), ".xtc");
}

TEST(AcquisitionExtension, EpubMapsToEpubExtension) {
  EXPECT_STREQ(FouladOpdsHooks::acquisitionExtension(OpdsBookFormat::EPUB), ".epub");
}

TEST(ShouldPollDeviceTracking, FiresWhenBrowsingFouladAndIntervalElapsed) {
  EXPECT_TRUE(FouladOpdsHooks::shouldPollDeviceTracking(
      /*isBrowsing=*/true, /*isFouladServer=*/true, /*wifiConnected=*/true,
      /*nowMs=*/40000, /*lastCheckMs=*/0, /*intervalMs=*/30000));
}

TEST(ShouldPollDeviceTracking, FiresExactlyAtTheIntervalBoundary) {
  // Original inline check used >=, not >; preserve that.
  EXPECT_TRUE(FouladOpdsHooks::shouldPollDeviceTracking(true, true, true, /*nowMs=*/30000, /*lastCheckMs=*/0,
                                                        /*intervalMs=*/30000));
}

TEST(ShouldPollDeviceTracking, DoesNotFireBeforeTheIntervalElapses) {
  EXPECT_FALSE(FouladOpdsHooks::shouldPollDeviceTracking(true, true, true, /*nowMs=*/29999, /*lastCheckMs=*/0,
                                                         /*intervalMs=*/30000));
}

TEST(ShouldPollDeviceTracking, DoesNotFireWhenNotBrowsing) {
  EXPECT_FALSE(FouladOpdsHooks::shouldPollDeviceTracking(/*isBrowsing=*/false, true, true, 40000, 0, 30000));
}

TEST(ShouldPollDeviceTracking, DoesNotFireForANonFouladServer) {
  EXPECT_FALSE(FouladOpdsHooks::shouldPollDeviceTracking(true, /*isFouladServer=*/false, true, 40000, 0, 30000));
}

TEST(ShouldPollDeviceTracking, DoesNotFireWithoutWifi) {
  EXPECT_FALSE(FouladOpdsHooks::shouldPollDeviceTracking(true, true, /*wifiConnected=*/false, 40000, 0, 30000));
}
