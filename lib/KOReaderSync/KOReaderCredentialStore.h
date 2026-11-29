#pragma once
#include <ArduinoJson.h>
#include <HttpHeader.h>
#include <PersistableStore.h>

#include <array>
#include <cstdint>
#include <optional>
#include <string>

// Document matching method for KOReader sync
enum class DocumentMatchMethod : uint8_t {
  FILENAME = 0,  // Match by filename (simpler, works across different file sources)
  BINARY = 1,    // Match by partial MD5 of file content (more accurate, but files must be identical)
};

// A progress upload the reader couldn't deliver live (no reliable WiFi at
// book-close -- reading never keeps the radio up, see
// OpdsBookBrowserActivity::onExit()), queued for the next time the device
// happens to reconnect for some other reason. Fields mirror what
// KOReaderSyncActivity::performUpload() sends, precomputed while the Epub was
// still loaded so the flush itself needs no SD file access beyond this store.
struct PendingKOReaderSync {
  std::string documentHash;
  std::string xpath;
  float percentage = 0.0f;
  uint16_t spineIndex = 0;
  uint16_t pageNumber = 0;
  uint16_t totalPages = 1;
  std::optional<uint16_t> paragraphIndex;
};
// Namespace-scope (not a class member) so it's usable as the std::array size
// in KOReaderCredentialStore's own member declaration, which needs it before
// the class's public section would otherwise declare it.
constexpr size_t KOREADER_MAX_CUSTOM_HEADERS = 2;

// How manual "Sync Progress" resolves differences after fetching remote progress.
enum class KOReaderSyncBehavior : uint8_t {
  ASK_EVERY_TIME = 0,  // Preserve legacy behavior: always show Apply/Upload choices.
  SMART = 1,           // Auto-resolve simple cases using furthest progress.
};

// Protocol family/capability profile selected for the configured sync server.
enum class KOReaderServerType : uint8_t {
  CROSSPOINT = 0,  // CrossPoint protocol extensions, including rich position.
  KOSYNC = 1,      // Strict standard KOSync payloads.
  OTHER = 2,       // Compatible custom servers that accept CrossPoint-style extensions.
};

/**
 * Singleton class for storing KOReader sync credentials on the SD card.
 * Passwords are XOR-obfuscated with the device's unique hardware MAC address
 * and base64-encoded before writing to JSON (not cryptographically secure,
 * but prevents casual reading and ties credentials to the specific device).
 */

class KOReaderCredentialStore : public PersistableStore<KOReaderCredentialStore> {
 private:
  std::string username;
  std::string password;
  std::string serverUrl;                                            // Custom sync server URL (empty = default)
  DocumentMatchMethod matchMethod = DocumentMatchMethod::FILENAME;  // Default to filename for compatibility
  bool sendMetadata = true;                                         // Send document metadata with progress sync
  bool syncClippings = false;                                       // Opt-in crosspoint-sync extension
  KOReaderSyncBehavior syncBehavior = KOReaderSyncBehavior::SMART;
  KOReaderServerType serverType = KOReaderServerType::CROSSPOINT;
  std::optional<PendingKOReaderSync> pendingSync;  // Queued upload awaiting a reconnect; see above

  // Fixed-size to avoid vector growth on the settings edit path; an empty
  // name marks an unused slot.
  std::array<HttpHeader, KOREADER_MAX_CUSTOM_HEADERS> customHeaders;

  // Private constructor for singleton
  KOReaderCredentialStore() = default;
  ~KOReaderCredentialStore() = default;

  friend class PersistableStore<KOReaderCredentialStore>;

 public:
  static constexpr size_t MAX_CUSTOM_HEADERS = KOREADER_MAX_CUSTOM_HEADERS;

  static const char* getFilePath() { return "/.crosspoint/koreader.json"; }
  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);

  // Credential management
  void setCredentials(const std::string& user, const std::string& pass);
  const std::string& getUsername() const { return username; }
  const std::string& getPassword() const { return password; }

  // Get MD5 hash of password for API authentication
  std::string getMd5Password() const;

  // Check if credentials are set
  bool hasCredentials() const;

  // Clear credentials
  void clearCredentials();

  // Server URL management
  void setServerUrl(const std::string& url);
  const std::string& getServerUrl() const { return serverUrl; }

  // Get base URL for API calls (with http:// normalization if no protocol, falls back to default)
  std::string getBaseUrl() const;

  // Server protocol/capability profile.
  void setServerType(KOReaderServerType type);
  KOReaderServerType getServerType() const { return serverType; }
  bool supportsRichProgress() const { return serverType != KOReaderServerType::KOSYNC; }
  bool supportsExtendedMetadata() const { return serverType == KOReaderServerType::OTHER; }

  // True when the configured server is a Midad origin. Midad does not serve the
  // KOSync protocol at all: account-scoped resume sync lives on
  // api.midad.one/resume/v1/items/:id/position (see FouladReadingPosition), and
  // the pre-rename hosts are forbidden origins outright. KOSync requests are
  // refused for these rather than sent, because this client authenticates with
  // username + unsalted MD5 over an unverified connection -- see
  // KOReaderSyncClient. Hostnames intentionally duplicated from
  // src/FouladEbooksConfig.h (the source of truth); lib/ cannot include src/
  // on every build environment.
  bool targetsMidadOrigin() const;

  // Document matching method
  void setMatchMethod(DocumentMatchMethod method);
  DocumentMatchMethod getMatchMethod() const { return matchMethod; }

  // Send metadata setting
  void setSendMetadata(bool enabled);
  bool getSendMetadata() const { return sendMetadata; }

  void setSyncClippings(bool enabled) { syncClippings = enabled; }
  bool getSyncClippings() const { return syncClippings; }

  // Sync behavior
  void setSyncBehavior(KOReaderSyncBehavior behavior);
  KOReaderSyncBehavior getSyncBehavior() const { return syncBehavior; }

  // Queued upload for the next reconnect (see PendingKOReaderSync above).
  // Overwrites any previous queued upload -- only the latest position matters.
  void setPendingSync(const PendingKOReaderSync& pending);
  bool hasPendingSync() const { return pendingSync.has_value(); }
  const std::optional<PendingKOReaderSync>& getPendingSync() const { return pendingSync; }
  void clearPendingSync();
  // Custom headers sent with every sync request (index must be < MAX_CUSTOM_HEADERS)
  void setCustomHeader(size_t index, const std::string& name, const std::string& value);
  const std::array<HttpHeader, MAX_CUSTOM_HEADERS>& getCustomHeaders() const { return customHeaders; }
};

// Helper macro to access credential store
#define KOREADER_STORE KOReaderCredentialStore::getInstance()
