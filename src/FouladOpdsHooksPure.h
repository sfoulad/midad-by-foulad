#pragma once

#include <OpdsEntry.h>

#include <string>

// The subset of FouladOpdsHooks with no OpdsServerStore/HAL dependency, split
// into its own header so it's host-testable with only the SDK's header-only
// OpdsEntry.h on the include path -- see test/foulad_opds_hooks_pure/.
// Implemented in FouladOpdsHooksPure.cpp; declarations re-exported from
// FouladOpdsHooks.h so callers only ever need to include that one header.
namespace FouladOpdsHooks {

// Midad Core writes a book entry's <id> as "urn:midad-core:opds:book:<uuid>"
// (Store) or "urn:midad-core:opds:library-item:<uuid>" (My Library); the uuid
// is the {ref} of Core's resume-position endpoint. Returns "" for any
// other id (navigation and feed entries, a third-party OPDS server's own
// convention, a malformed uuid) so callers treat it as "no Midad book id".
std::string extractFouladBookId(const std::string& entryId);

// File extension to save an acquisition link's target under. The feed parser
// records which format the chosen link carried (XTC-only books are
// Arabic/PDF-sourced and recognized as downloadable BOOK entries too).
const char* acquisitionExtension(OpdsBookFormat format);

// Pure gating decision for a periodic device-tracking call: true only when
// actually browsing (not loading/downloading), the server is Foulad eBooks,
// WiFi is connected, and at least `intervalMs` have elapsed since
// `lastCheckMs` (unsigned subtraction, so this is correct across a millis()
// rollover). Answers only "should it fire right now", so it stays
// host-testable without HAL.
//
// Currently unwired: the registration poll it used to gate is gone, since Core
// has no such endpoint. Kept because the device heartbeat Core is building
// needs exactly this cadence decision, and the tests below pin the rollover
// behaviour that is easy to get wrong when rewriting it from scratch.
bool shouldPollDeviceTracking(bool isBrowsing, bool isFouladServer, bool wifiConnected, unsigned long nowMs,
                              unsigned long lastCheckMs, unsigned long intervalMs);

}  // namespace FouladOpdsHooks
