#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "espbase/esp_result.hpp"

typedef void* httpd_handle_t;

namespace cardie::memo_store {

struct MemoEntry {
  uint32_t seq = 0;         // Strictly monotonic sequence number (1..)
  uint8_t month = 0;        // 1..12 when RTC synced, 0 when unsynced
  uint8_t day = 0;          // 1..31 when RTC synced, 0 when unsynced
  uint16_t duration_s = 0;  // 0 means <1s, otherwise rounded seconds
  size_t size_bytes = 0;
  char filename[28] = {};   // e.g. "0101_001_12s.ogg" or "0000_001_12s.ogg"
  char label[28] = {};      // e.g. "01/01 #1 (12s)" or "Memo 1 (12s)"
};

struct StorageStats {
  size_t total_bytes = 0;
  size_t used_bytes = 0;
};

// Ref-counted RAII mount guard for the LittleFS `storage` partition (/storage).
// Lazily mounts on first active holder and unmounts when the last holder is destroyed.
class StorageMount {
 public:
  StorageMount() = default;
  ~StorageMount() { release(); }

  StorageMount(const StorageMount&) = delete;
  StorageMount& operator=(const StorageMount&) = delete;

  StorageMount(StorageMount&& other) noexcept : mounted_(other.mounted_) { other.mounted_ = false; }
  StorageMount& operator=(StorageMount&& other) noexcept {
    if (this != &other) {
      release();
      mounted_ = other.mounted_;
      other.mounted_ = false;
    }
    return *this;
  }

  static EspResult<StorageMount> acquire();
  void release();
  explicit operator bool() const { return mounted_; }

 private:
  explicit StorageMount(bool mounted) : mounted_(mounted) {}
  bool mounted_ = false;
};

// Lists all valid memo files in /storage/memos, sorted newest-first (descending `seq`).
// Caller must hold an active StorageMount.
std::vector<MemoEntry> list_memos();

// Atomically saves an Ogg Opus buffer to /storage/memos/<MMDD_NNN_Xs.ogg> (or 0000_NNN_Xs.ogg
// when RTC is unsynced), auto-evicting oldest memos as needed to preserve LittleFS headroom.
// Caller must hold an active StorageMount.
EspResult<MemoEntry> save_memo(std::span<const uint8_t> ogg_data, uint32_t duration_ms);

// Returns LittleFS partition total/used bytes. Caller must hold an active StorageMount.
EspResult<StorageStats> storage_stats();

// Builds full VFS path ("/storage/memos/<filename>") into `out`.
bool build_memo_path(const char* filename, char* out, size_t out_size);

// Validates that `filename` is a safe, plain memo filename (no path separators or "..").
bool is_valid_filename(const char* filename);

// Installs `GET /memos` (HTML/JSON list) and `GET /memos/*` (.ogg download/stream) on `server`.
EspResult<void> install_http_routes(httpd_handle_t server);

}  // namespace cardie::memo_store
