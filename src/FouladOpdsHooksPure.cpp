// Implements FouladOpdsHooksPure.h -- see that header for why this has zero
// HalStorage/Epub dependency. See test/foulad_opds_hooks_pure/.
#include "FouladOpdsHooksPure.h"

#include <cctype>
#include <cstring>

#include "FouladEbooksConfig.h"

namespace FouladOpdsHooks {

std::string extractFouladBookId(const std::string& entryId) {
  // Core book entries carry a uuid: "urn:midad-core:opds:book:<uuid>" in the
  // Store and "urn:midad-core:opds:library-item:<uuid>" in My Library. Either
  // uuid is the {ref} Core's resume-position endpoint takes. The prefix is
  // checked, not just the shape of the tail: a navigation or feed entry must
  // never be mistaken for a book, or its position would overwrite an unrelated
  // book's. Anything else returns "".
  static constexpr const char* kBookPrefixes[] = {"urn:midad-core:opds:book:", "urn:midad-core:opds:library-item:"};
  static constexpr size_t kUuidLen = 36;
  size_t prefixLen = 0;
  for (const char* prefix : kBookPrefixes) {
    const size_t len = strlen(prefix);
    if (entryId.compare(0, len, prefix) == 0) {
      prefixLen = len;
      break;
    }
  }
  if (prefixLen == 0) return "";

  const std::string tail = entryId.substr(prefixLen);
  if (tail.size() != kUuidLen) return "";
  for (size_t i = 0; i < tail.size(); ++i) {
    const char c = tail[i];
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? c != '-' : !isxdigit(static_cast<unsigned char>(c))) return "";
  }
  return tail;
}

const char* acquisitionExtension(const OpdsBookFormat format) {
  // The catalog derives the MIME type from the stored file's own extension, so
  // mirror it back exactly (.xtch vs .xtc) rather than assuming one -- both are
  // recognized identically for local file-type detection
  // (FsHelpers::hasXtcExtension), so either is safe to save as.
  switch (format) {
    case OpdsBookFormat::XTCH:
      return ".xtch";
    case OpdsBookFormat::XTC:
      return ".xtc";
    case OpdsBookFormat::EPUB:
      break;
  }
  return ".epub";
}

bool shouldPollDeviceTracking(const bool isBrowsing, const bool isFouladServer, const bool wifiConnected,
                              const unsigned long nowMs, const unsigned long lastCheckMs,
                              const unsigned long intervalMs) {
  if (!isBrowsing || !isFouladServer || !wifiConnected) return false;
  return nowMs - lastCheckMs >= intervalMs;
}

}  // namespace FouladOpdsHooks
