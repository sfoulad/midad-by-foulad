#pragma once

#include <string>

struct OpdsEntry;

// Cache path for an OPDS entry's cover, keyed by the entry's stable id (not
// its signed, time-limited download URL). .crosspoint/opds_covers/<hash>_<w>x<h>.bmp
std::string getOpdsCoverCachePath(const std::string& entryId, int width, int height);

// Downloads and converts entry.coverHref to a cached 1-bit BMP at
// getOpdsCoverCachePath(entry.id, width, height) if not already cached.
// Returns true if a cached cover exists (already present or freshly fetched).
bool ensureOpdsCoverCached(const OpdsEntry& entry, const std::string& username, const std::string& password, int width,
                           int height);

// The two halves of ensureOpdsCoverCached(), for callers that fetch a whole page
// of covers over one kept-alive session: fetch every raw cover first, end the
// session, then convert. Decoding needs ~11KB contiguous (PNG inflate state), which
// the X3 cannot find while a TLS session is held. Both are no-ops returning true
// when the BMP is already cached.
bool fetchOpdsCoverRaw(const OpdsEntry& entry, const std::string& username, const std::string& password, int width,
                       int height);
bool convertOpdsCoverRaw(const OpdsEntry& entry, int width, int height);

// Deletes the entire OPDS cover cache directory, forcing every cover to be re-downloaded
// on next view. Covers that downloaded successfully once are never re-validated against
// the server afterward (see ensureOpdsCoverCached's "already cached" fast path), so a
// scheme or URL change on the server side (http/https, signed-URL format, etc.) won't
// self-heal existing entries -- this lets the user force a clean slate from Settings.
// Returns true if the directory was removed (or never existed).
bool clearOpdsCoverCache();
