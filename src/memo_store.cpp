#include "memo_store.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <esp_http_server.h>
#include <esp_littlefs.h>
#include <esp_log.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

#include "espbase/nvs_store.hpp"
#include "halpp/rtc/pcf85063.hpp"

static constexpr char TAG[] = "cardie::memo_store";

namespace cardie::memo_store {
namespace {

constexpr const char* kPartitionLabel = "storage";
constexpr const char* kBasePath = "/storage";
constexpr const char* kMemosDir = "/storage/memos";
constexpr const char* kTempPath = "/storage/memos/.writing.tmp";

// Reserve headroom for LittleFS copy-on-write metadata and wear leveling.
constexpr size_t kMinFreeReserveBytes = 128 * 1024;

using MemoSeqSetting = NvsValue<"cardie", "memo_seq", uint32_t, 0>;

std::mutex g_mount_mtx;
uint32_t g_mount_refs = 0;

void format_label(MemoEntry& entry) {
  if (entry.month > 0 && entry.day > 0) {
    if (entry.duration_s == 0) {
      std::snprintf(entry.label, sizeof(entry.label), "%02u/%02u #%lu (<1s)",
                    static_cast<unsigned>(entry.month), static_cast<unsigned>(entry.day),
                    static_cast<unsigned long>(entry.seq));
    } else {
      std::snprintf(entry.label, sizeof(entry.label), "%02u/%02u #%lu (%us)",
                    static_cast<unsigned>(entry.month), static_cast<unsigned>(entry.day),
                    static_cast<unsigned long>(entry.seq), static_cast<unsigned>(entry.duration_s));
    }
  } else {
    if (entry.duration_s == 0) {
      std::snprintf(entry.label, sizeof(entry.label), "Memo %lu (<1s)",
                    static_cast<unsigned long>(entry.seq));
    } else {
      std::snprintf(entry.label, sizeof(entry.label), "Memo %lu (%us)",
                    static_cast<unsigned long>(entry.seq), static_cast<unsigned>(entry.duration_s));
    }
  }
}

bool parse_memo_filename(const char* name, MemoEntry& out) {
  if (!is_valid_filename(name)) return false;

  unsigned mm = 0;
  unsigned dd = 0;
  unsigned long seq = 0;
  unsigned dur = 0;
  char tail[8] = {};
  if (std::sscanf(name, "%2u%2u_%lu_%us%7s", &mm, &dd, &seq, &dur, tail) != 5) {
    return false;
  }
  if (std::strcmp(tail, ".ogg") != 0 || seq == 0) return false;

  const bool unsynced = (mm == 0 && dd == 0);
  const bool valid_date = (mm >= 1 && mm <= 12 && dd >= 1 && dd <= 31);
  if (!unsynced && !valid_date) return false;

  out = MemoEntry{};
  out.seq = static_cast<uint32_t>(seq);
  out.month = static_cast<uint8_t>(mm);
  out.day = static_cast<uint8_t>(dd);
  out.duration_s = static_cast<uint16_t>(std::min<unsigned>(dur, 65535U));
  strlcpy(out.filename, name, sizeof(out.filename));
  format_label(out);
  return true;
}

void current_rtc_mmdd(uint8_t& out_month, uint8_t& out_day) {
  out_month = 0;
  out_day = 0;
  if (!halpp::Pcf85063A::has_default_instance()) return;

  struct tm rtc_tm{};
  if (halpp::Pcf85063A::default_instance().read_datetime(&rtc_tm) && rtc_tm.tm_year >= 120) {
    out_month = static_cast<uint8_t>(rtc_tm.tm_mon + 1);
    out_day = static_cast<uint8_t>(rtc_tm.tm_mday);
  }
}

void ensure_memos_dir_and_clean_tmp() {
  struct stat st{};
  if (stat(kMemosDir, &st) != 0) {
    if (mkdir(kMemosDir, 0755) != 0 && errno != EEXIST) {
      ESP_LOGE(TAG, "mkdir(%s) failed: errno=%d", kMemosDir, errno);
    }
  }
  // Remove any stale temporary file from an interrupted write.
  if (stat(kTempPath, &st) == 0) {
    ESP_LOGW(TAG, "Removing stale temp file %s", kTempPath);
    unlink(kTempPath);
  }
}

esp_err_t http_memos_list_handler(httpd_req_t* req) {
  auto mount = StorageMount::acquire();
  if (!mount) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to mount storage");
    return ESP_FAIL;
  }

  const auto memos = list_memos();
  const auto stats = storage_stats().value_or(StorageStats{});

  bool want_json = false;
  char query[64] = {};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char fmt[16] = {};
    if (httpd_query_key_value(query, "format", fmt, sizeof(fmt)) == ESP_OK &&
        std::strcmp(fmt, "json") == 0) {
      want_json = true;
    }
  }

  if (want_json) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr_chunk(req, "[");
    char row[192];
    for (size_t i = 0; i < memos.size(); ++i) {
      const auto& m = memos[i];
      std::snprintf(row, sizeof(row),
                    "%s{\"file\":\"%s\",\"label\":\"%s\",\"duration_s\":%u,\"bytes\":%u}",
                    (i > 0) ? "," : "", m.filename, m.label, static_cast<unsigned>(m.duration_s),
                    static_cast<unsigned>(m.size_bytes));
      if (httpd_resp_sendstr_chunk(req, row) != ESP_OK) return ESP_FAIL;
    }
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_send_chunk(req, nullptr, 0);
  }

  httpd_resp_set_type(req, "text/html; charset=utf-8");
  char header[512];
  std::snprintf(header, sizeof(header),
                "<!doctype html><html><head><meta charset='utf-8'>"
                "<meta name='viewport' content='width=device-width,initial-scale=1'>"
                "<title>Cardie Voice Memos</title>"
                "<style>body{font-family:system-ui,sans-serif;max-width:640px;margin:20px auto;"
                "padding:0 16px}li{margin:12px 0;list-style:none;padding:10px;border:1px solid #ccc;"
                "border-radius:8px}audio{display:block;width:100%%;margin-top:6px}</style></head>"
                "<body><h1>Voice Memos (%u)</h1><p>Storage: %u / %u KB used</p><ul>",
                static_cast<unsigned>(memos.size()),
                static_cast<unsigned>(stats.used_bytes / 1024U),
                static_cast<unsigned>(stats.total_bytes / 1024U));
  if (httpd_resp_sendstr_chunk(req, header) != ESP_OK) return ESP_FAIL;

  if (memos.empty()) {
    if (httpd_resp_sendstr_chunk(req, "<li>No voice memos saved yet.</li>") != ESP_OK) {
      return ESP_FAIL;
    }
  } else {
    char item_html[320];
    for (const auto& m : memos) {
      std::snprintf(item_html, sizeof(item_html),
                    "<li><strong>%s</strong> (%u KB) &mdash; "
                    "<a href='/memos/%s' download>Download</a>"
                    "<audio controls preload='none' src='/memos/%s'></audio></li>",
                    m.label, static_cast<unsigned>((m.size_bytes + 512U) / 1024U), m.filename,
                    m.filename);
      if (httpd_resp_sendstr_chunk(req, item_html) != ESP_OK) return ESP_FAIL;
    }
  }

  if (httpd_resp_sendstr_chunk(req, "</ul></body></html>") != ESP_OK) return ESP_FAIL;
  return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t http_memo_download_handler(httpd_req_t* req) {
  static constexpr const char* kPrefix = "/memos/";
  static constexpr size_t kPrefixLen = 7;

  if (std::strncmp(req->uri, kPrefix, kPrefixLen) != 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    return ESP_FAIL;
  }

  char filename[32] = {};
  const char* start = req->uri + kPrefixLen;
  const char* q = std::strchr(start, '?');
  const size_t len = q ? static_cast<size_t>(q - start) : std::strlen(start);
  if (len == 0 || len >= sizeof(filename)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
    return ESP_FAIL;
  }
  std::memcpy(filename, start, len);
  filename[len] = '\0';

  if (!is_valid_filename(filename)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
    return ESP_FAIL;
  }

  auto mount = StorageMount::acquire();
  if (!mount) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to mount storage");
    return ESP_FAIL;
  }

  char path[64] = {};
  if (!build_memo_path(filename, path, sizeof(path))) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid filename");
    return ESP_FAIL;
  }

  FILE* f = std::fopen(path, "rb");
  if (!f) {
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Memo not found");
    return ESP_FAIL;
  }

  httpd_resp_set_type(req, "audio/ogg");
  char disp[64];
  std::snprintf(disp, sizeof(disp), "inline; filename=\"%s\"", filename);
  httpd_resp_set_hdr(req, "Content-Disposition", disp);

  char buf[2048];
  esp_err_t send_err = ESP_OK;
  while (true) {
    const size_t n = std::fread(buf, 1, sizeof(buf), f);
    if (n > 0) {
      send_err = httpd_resp_send_chunk(req, buf, static_cast<ssize_t>(n));
      if (send_err != ESP_OK) break;
    }
    if (n < sizeof(buf)) break;
  }
  std::fclose(f);

  if (send_err != ESP_OK) return send_err;
  return httpd_resp_send_chunk(req, nullptr, 0);
}

}  // namespace

EspResult<StorageMount> StorageMount::acquire() {
  std::lock_guard lock(g_mount_mtx);
  if (g_mount_refs == 0) {
    esp_vfs_littlefs_conf_t conf = {};
    conf.base_path = kBasePath;
    conf.partition_label = kPartitionLabel;
    conf.format_if_mount_failed = true;
    conf.grow_on_mount = true;

    if (EspError err = esp_vfs_littlefs_register(&conf)) {
      return err.log(TAG, "esp_vfs_littlefs_register(storage) failed");
    }
    ensure_memos_dir_and_clean_tmp();

    size_t total = 0;
    size_t used = 0;
    if (esp_littlefs_info(kPartitionLabel, &total, &used) == ESP_OK) {
      ESP_LOGI(TAG, "Mounted LittleFS '%s' (%u / %u KB used)", kPartitionLabel,
               static_cast<unsigned>(used / 1024U), static_cast<unsigned>(total / 1024U));
    }
  }
  ++g_mount_refs;
  return StorageMount(true);
}

void StorageMount::release() {
  if (!mounted_) return;
  mounted_ = false;
  std::lock_guard lock(g_mount_mtx);
  if (g_mount_refs > 0 && --g_mount_refs == 0) {
    if (EspError err = esp_vfs_littlefs_unregister(kPartitionLabel)) {
      err.log(TAG, "esp_vfs_littlefs_unregister(storage) failed");
    } else {
      ESP_LOGI(TAG, "Unmounted LittleFS '%s'", kPartitionLabel);
    }
  }
}

bool is_valid_filename(const char* filename) {
  if (!filename || filename[0] == '\0') return false;
  const size_t len = std::strlen(filename);
  if (len < 5 || len >= 28) return false;
  if (std::strstr(filename, "..") != nullptr) return false;
  if (std::strcmp(filename + len - 4, ".ogg") != 0) return false;
  for (size_t i = 0; i < len; ++i) {
    const char c = filename[i];
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    c == '_' || c == '.' || c == '-';
    if (!ok) return false;
  }
  return true;
}

bool build_memo_path(const char* filename, char* out, size_t out_size) {
  if (!is_valid_filename(filename) || !out || out_size == 0) return false;
  const int n = std::snprintf(out, out_size, "%s/%s", kMemosDir, filename);
  return n > 0 && static_cast<size_t>(n) < out_size;
}

EspResult<StorageStats> storage_stats() {
  StorageStats stats{};
  if (EspError err = esp_littlefs_info(kPartitionLabel, &stats.total_bytes, &stats.used_bytes)) {
    return err;
  }
  return stats;
}

std::vector<MemoEntry> list_memos() {
  std::vector<MemoEntry> memos;
  DIR* dir = opendir(kMemosDir);
  if (!dir) return memos;

  while (struct dirent* ent = readdir(dir)) {
    MemoEntry entry{};
    if (!parse_memo_filename(ent->d_name, entry)) continue;

    char path[64];
    if (build_memo_path(entry.filename, path, sizeof(path))) {
      struct stat st{};
      if (stat(path, &st) == 0) {
        entry.size_bytes = static_cast<size_t>(st.st_size);
      }
    }
    memos.push_back(entry);
  }
  closedir(dir);

  std::sort(memos.begin(), memos.end(),
            [](const MemoEntry& a, const MemoEntry& b) { return a.seq > b.seq; });
  return memos;
}

EspResult<MemoEntry> save_memo(std::span<const uint8_t> ogg_data, uint32_t duration_ms) {
  if (ogg_data.empty()) return ESP_ERR_INVALID_ARG;

  // 1. Scan existing memos to compute next monotonic sequence and support oldest-first eviction.
  auto existing = list_memos();
  uint32_t max_seq = MemoSeqSetting::load();
  for (const auto& m : existing) {
    if (m.seq > max_seq) max_seq = m.seq;
  }

  // 2. Evict oldest memos until LittleFS has enough free space + reserve headroom.
  const size_t required_free = ogg_data.size() + kMinFreeReserveBytes;
  while (!existing.empty()) {
    auto stats = storage_stats();
    if (!stats) break;
    const size_t free_bytes =
        (stats->total_bytes > stats->used_bytes) ? (stats->total_bytes - stats->used_bytes) : 0;
    if (free_bytes >= required_free) break;

    // `existing` is sorted newest-first, so back() is the oldest memo.
    const MemoEntry oldest = existing.back();
    existing.pop_back();
    char old_path[64];
    if (build_memo_path(oldest.filename, old_path, sizeof(old_path))) {
      ESP_LOGI(TAG, "Evicting oldest memo %s (%u B) to free LittleFS space (free=%u B, need=%u B)",
               oldest.filename, static_cast<unsigned>(oldest.size_bytes),
               static_cast<unsigned>(free_bytes), static_cast<unsigned>(required_free));
      unlink(old_path);
    }
  }

  // 3. Build target filename: MMDD_NNN_Xs.ogg (or 0000_NNN_Xs.ogg if RTC unsynced).
  MemoEntry entry{};
  entry.seq = max_seq + 1U;
  current_rtc_mmdd(entry.month, entry.day);
  entry.duration_s = static_cast<uint16_t>((duration_ms + 500U) / 1000U);
  entry.size_bytes = ogg_data.size();
  std::snprintf(entry.filename, sizeof(entry.filename), "%02u%02u_%03lu_%us.ogg",
                static_cast<unsigned>(entry.month), static_cast<unsigned>(entry.day),
                static_cast<unsigned long>(entry.seq), static_cast<unsigned>(entry.duration_s));
  format_label(entry);

  char final_path[64];
  if (!build_memo_path(entry.filename, final_path, sizeof(final_path))) {
    return ESP_ERR_INVALID_SIZE;
  }

  // 4. Write atomically via temp file + rename.
  FILE* f = std::fopen(kTempPath, "wb");
  if (!f) {
    ESP_LOGE(TAG, "fopen(%s) failed: errno=%d", kTempPath, errno);
    return ESP_FAIL;
  }

  const size_t written = std::fwrite(ogg_data.data(), 1, ogg_data.size(), f);
  const int flush_res = std::fflush(f);
  const int sync_res = fsync(fileno(f));
  std::fclose(f);

  if (written != ogg_data.size() || flush_res != 0 || sync_res != 0) {
    ESP_LOGE(TAG, "Write to %s failed (written=%zu/%zu, errno=%d)", kTempPath, written,
             ogg_data.size(), errno);
    unlink(kTempPath);
    return ESP_FAIL;
  }

  if (std::rename(kTempPath, final_path) != 0) {
    ESP_LOGE(TAG, "rename(%s -> %s) failed: errno=%d", kTempPath, final_path, errno);
    unlink(kTempPath);
    return ESP_FAIL;
  }

  MemoSeqSetting::save(entry.seq).log_error(TAG, "save memo_seq");

  if (auto stats = storage_stats()) {
    ESP_LOGI(TAG, "Saved %s (%u B); LittleFS %u / %u KB used", entry.filename,
             static_cast<unsigned>(entry.size_bytes),
             static_cast<unsigned>(stats->used_bytes / 1024U),
             static_cast<unsigned>(stats->total_bytes / 1024U));
  }
  return entry;
}

EspResult<void> install_http_routes(httpd_handle_t server) {
  if (!server) return ESP_ERR_INVALID_ARG;

  httpd_uri_t list_uri{};
  list_uri.uri = "/memos";
  list_uri.method = HTTP_GET;
  list_uri.handler = &http_memos_list_handler;
  if (EspError err = httpd_register_uri_handler(server, &list_uri)) {
    return err.log(TAG, "Failed to register /memos handler");
  }

  httpd_uri_t dl_uri{};
  dl_uri.uri = "/memos/*";
  dl_uri.method = HTTP_GET;
  dl_uri.handler = &http_memo_download_handler;
  if (EspError err = httpd_register_uri_handler(server, &dl_uri)) {
    return err.log(TAG, "Failed to register /memos/* handler");
  }

  ESP_LOGI(TAG, "Registered HTTP routes: /memos and /memos/*");
  return ESP_OK;
}

}  // namespace cardie::memo_store
