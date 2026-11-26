#pragma once
#include <ArduinoJson.h>
#include <PersistableStore.h>

#include <cstdint>
#include <string>

class CrossPointState : public PersistableStore<CrossPointState> {
  // Private constructor for singleton (see PersistableStore.h)
  CrossPointState() = default;
  ~CrossPointState() = default;

  friend class PersistableStore<CrossPointState>;

 public:
  static constexpr uint8_t SLEEP_AVOID_REPEAT_LOOKBACK = 5;

  std::string openEpubPath;
  // Digest (hex app_elf_sha256) of the last OTA-rollback-invalidated image the user
  // explicitly acknowledged via OtaRollbackRecoveryActivity's "continue anyway" --
  // empty if never acknowledged. Keyed to image identity, not partition label, so a
  // brand new rollback event (different image) is never silently treated as
  // already-acknowledged. See OtaRollbackRecoveryPlan.h.
  std::string acknowledgedOtaRollbackDigestHex;
  uint32_t sleepLcgCount = 0;
  uint32_t sleepLcgState = 0;
  uint32_t sleepOverlayLcgCount = 0;
  uint32_t sleepOverlayLcgState = 0;
  uint8_t readerActivityLoadCount = 0;
  // Cross-device jump handed from the Midad sync activity to the reader
  // (EINK_PAGE_SYNC_TASKS.md). The sync replaces the reader to free ~65KB for the
  // TLS handshake, so the accepted percentage cannot simply be passed in a call --
  // it survives here across the swap and is consumed once on the reader's next open.
  //
  // Deliberately a percentage rather than a resolved spine/page: turning one into
  // the other is EpubReaderActivity::jumpToPercent()'s job, and it needs the Epub
  // loaded to do it -- which is exactly what the sync activity had to release.
  // 0 = nothing pending; a jump to 0% is indistinguishable from none and is also
  // the one jump nobody needs.
  uint8_t pendingSyncJumpPercent = 0;
  // Spine anchor for that jump, or -1 when the server had none to give. Preferred
  // over the percentage: a whole-number percent resolves to about one spine item on
  // a 103-document book, so it cannot be more accurate than that however correct
  // both sides are. The percentage is kept as the fallback and to place within the
  // document once opened.
  int16_t pendingSyncJumpSpine = -1;
  bool lastSleepFromReader = false;
  bool showBootScreen = true;

  static const char* getFilePath() { return "/.crosspoint/state.json"; }
  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);

  void getSleepLCG(uint32_t& seed, uint32_t& state, uint16_t& indexesLeft, uint16_t& indexesTotal) const;
  void getSleepOverlayLCG(uint32_t& seed, uint32_t& state, uint16_t& indexesLeft, uint16_t& indexesTotal) const;

  void setSleepLCG(uint32_t seed, uint32_t state, uint16_t indexesLeft, uint16_t indexesTotal);
  void setSleepOverlayLCG(uint32_t seed, uint32_t state, uint16_t indexesLeft, uint16_t indexesTotal);

  bool loadFromFile();

 private:
  bool loadFromBinaryFile();
};

#define APP_STATE CrossPointState::getInstance()
