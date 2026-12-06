#include "recycle_bin.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <commctrl.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bookmark_model.h"
#include "config.h"
#include "inputhook.h"
#include "sqlite3.h"
#include "tabbookmark.h"
#include "uia.h"
#include "utils.h"

namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kPopupClassName[] = L"ChromePlusRecycleBinPopup";
constexpr wchar_t kCoordinatorClassName[] = L"ChromePlusRecycleBinCoord";
constexpr UINT_PTR kSnapshotTimerId = 0x5242534E;     // 'RBSN'
constexpr UINT_PTR kBatchRestoreTimerId = 0x52424252; // 'RBBR'
constexpr UINT kSnapshotIntervalMs = 1200;
constexpr UINT kMsgRefreshConfig = WM_APP + 0x61;
constexpr UINT kMsgFaviconsReady = WM_APP + 0x62;
constexpr UINT kMsgHistoryLoaded = WM_APP + 0x63;
constexpr UINT kDefaultDpi = 96;
constexpr int kEditSearchId = 2001;
constexpr int64_t kWindowsToUnixEpochSec = 11644473600LL;

struct RecycleItem {
  std::wstring title;
  std::wstring url;
  int64_t timestamp_sec = 0;  // Unix seconds
  bool from_snss = false;
};

struct ActiveTabSnapshot {
  std::wstring title;
  std::wstring url;
  int64_t updated_sec = 0;
};

struct RbTheme {
  D2D1_COLOR_F bg{};
  D2D1_COLOR_F header_bg{};
  D2D1_COLOR_F search_bg{};
  D2D1_COLOR_F border{};
  D2D1_COLOR_F divider{};
  D2D1_COLOR_F text{};
  D2D1_COLOR_F muted{};
  D2D1_COLOR_F hover{};
  D2D1_COLOR_F selected{};
  D2D1_COLOR_F accent{};
  D2D1_COLOR_F accent_soft{};
  D2D1_COLOR_F danger{};
  D2D1_COLOR_F scrollbar{};
  bool is_dark = false;
};

D2D1_COLOR_F ColorFromRgb(uint32_t rgb, float alpha = 1.0f) {
  return D2D1::ColorF(static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
                      static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
                      static_cast<float>(rgb & 0xFF) / 255.0f, alpha);
}

bool IsSystemDarkTheme() {
  DWORD value = 1;
  DWORD size = sizeof(value);
  if (::RegGetValueW(
          HKEY_CURRENT_USER,
          L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
          L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value,
          &size) == ERROR_SUCCESS) {
    return value == 0;
  }
  return false;
}

RbTheme ResolveTheme() {
  const int mode = config.GetBookmarksTheme();
  const bool dark = (mode == 2) || (mode == 0 && IsSystemDarkTheme());
  RbTheme t;
  t.is_dark = dark;
  if (dark) {
    t.bg = ColorFromRgb(0x242528);
    t.header_bg = ColorFromRgb(0x2B2D31);
    t.search_bg = ColorFromRgb(0x1E1F22);
    t.border = ColorFromRgb(0x42454A);
    t.divider = ColorFromRgb(0x35373C);
    t.text = ColorFromRgb(0xE8EAED);
    t.muted = ColorFromRgb(0x9AA0A6);
    t.hover = ColorFromRgb(0x35373C);
    t.selected = ColorFromRgb(0x3C4556);
    t.accent = ColorFromRgb(0x8AB4F8);
    t.accent_soft = ColorFromRgb(0x8AB4F8, 0.16f);
    t.danger = ColorFromRgb(0xF28B82);
    t.scrollbar = ColorFromRgb(0x5F6368, 0.7f);
  } else {
    t.bg = ColorFromRgb(0xFFFFFF);
    t.header_bg = ColorFromRgb(0xF5F7FA);
    t.search_bg = ColorFromRgb(0xFFFFFF);
    t.border = ColorFromRgb(0xD0D4DA);
    t.divider = ColorFromRgb(0xE8EAED);
    t.text = ColorFromRgb(0x202124);
    t.muted = ColorFromRgb(0x5F6368);
    t.hover = ColorFromRgb(0xF1F3F4);
    t.selected = ColorFromRgb(0xE8F0FE);
    t.accent = ColorFromRgb(0x1A73E8);
    t.accent_soft = ColorFromRgb(0x1A73E8, 0.12f);
    t.danger = ColorFromRgb(0xD93025);
    t.scrollbar = ColorFromRgb(0xBDC1C6, 0.85f);
  }
  return t;
}

UINT GetDpiSafe(HWND hwnd) {
  const HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
  if (user32) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    if (const auto fn = reinterpret_cast<GetDpiForWindowFn>(
            ::GetProcAddress(user32, "GetDpiForWindow"))) {
      const UINT dpi = fn(hwnd);
      if (dpi > 0) {
        return dpi;
      }
    }
  }
  return kDefaultDpi;
}

int ScalePx(int logical_px, UINT dpi) {
  return ::MulDiv(logical_px, static_cast<int>(dpi), kDefaultDpi);
}

void ApplyDwmRoundCorners(HWND hwnd) {
  constexpr DWORD kDwmwaWindowCornerPreference = 33;
  const DWORD pref = 2;  // DWMWCP_ROUND
  ::DwmSetWindowAttribute(hwnd, kDwmwaWindowCornerPreference, &pref,
                          sizeof(pref));
}

std::string WideToUtf8Local(std::wstring_view wide) {
  if (wide.empty()) {
    return {};
  }
  const int needed = ::WideCharToMultiByte(
      CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0,
      nullptr, nullptr);
  if (needed <= 0) {
    return {};
  }
  std::string out(static_cast<size_t>(needed), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                        out.data(), needed, nullptr, nullptr);
  return out;
}

std::wstring Utf8ToWideLocal(std::string_view utf8) {
  if (utf8.empty()) {
    return {};
  }
  const int needed = ::MultiByteToWideChar(
      CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) {
    return {};
  }
  std::wstring out(static_cast<size_t>(needed), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                        out.data(), needed);
  return out;
}

bool CopyFileSharedLocal(const std::wstring& src, const std::wstring& dst) {
  HANDLE in = ::CreateFileW(
      src.c_str(), GENERIC_READ,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (in == INVALID_HANDLE_VALUE) {
    return false;
  }
  HANDLE out = ::CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (out == INVALID_HANDLE_VALUE) {
    ::CloseHandle(in);
    return false;
  }
  uint8_t buf[32768];
  DWORD read_bytes = 0;
  bool ok = true;
  while (::ReadFile(in, buf, sizeof(buf), &read_bytes, nullptr) &&
         read_bytes > 0) {
    DWORD written = 0;
    if (!::WriteFile(out, buf, read_bytes, &written, nullptr) ||
        written != read_bytes) {
      ok = false;
      break;
    }
  }
  ::CloseHandle(out);
  ::CloseHandle(in);
  return ok;
}

std::wstring StripBrowserTitleSuffix(std::wstring title) {
  for (const std::wstring_view suffix :
       {L" - Google Chrome", L" - Chromium", L" - Microsoft Edge"}) {
    if (title.size() > suffix.size() &&
        std::wstring_view(title).ends_with(suffix)) {
      title.resize(title.size() - suffix.size());
      break;
    }
  }
  return title;
}

std::wstring NormalizeOmniboxUrl(std::wstring raw) {
  while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'\t')) {
    raw.erase(raw.begin());
  }
  while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'\t')) {
    raw.pop_back();
  }
  if (raw.empty()) {
    return {};
  }
  if (raw.find(L"://") != std::wstring::npos ||
      raw.starts_with(L"about:") || raw.starts_with(L"chrome:") ||
      raw.starts_with(L"file:")) {
    return raw;
  }
  if (raw.find(L' ') == std::wstring::npos &&
      raw.find(L'.') != std::wstring::npos) {
    return L"https://" + raw;
  }
  return {};
}

bool IsNavigableUrl(std::wstring_view url) {
  if (url.empty()) {
    return false;
  }
  return url.starts_with(L"http://") || url.starts_with(L"https://") ||
         url.starts_with(L"file:///") || url.starts_with(L"ftp://");
}

std::wstring ToLowerCopy(std::wstring_view s) {
  std::wstring out(s);
  for (wchar_t& c : out) {
    c = static_cast<wchar_t>(::towlower(c));
  }
  return out;
}

std::wstring FormatRelativeTime(int64_t ts_sec) {
  if (ts_sec <= 0) {
    return L"";
  }
  const int64_t now_sec = static_cast<int64_t>(std::time(nullptr));
  const int64_t diff = now_sec - ts_sec;
  if (diff < 0) {
    return L"\u521a\u521a";
  }
  if (diff < 60) {
    return L"\u521a\u521a";
  }
  if (diff < 3600) {
    return std::to_wstring(diff / 60) + L"\u5206\u949f\u524d";
  }
  if (diff < 86400) {
    return std::to_wstring(diff / 3600) + L"\u5c0f\u65f6\u524d";
  }
  const std::time_t tt = static_cast<std::time_t>(ts_sec);
  std::tm tm_local{};
  if (::localtime_s(&tm_local, &tt) == 0) {
    wchar_t buf[32]{};
    std::swprintf(buf, 32, L"%02d-%02d %02d:%02d", tm_local.tm_mon + 1,
                  tm_local.tm_mday, tm_local.tm_hour, tm_local.tm_min);
    return buf;
  }
  return L"";
}

std::wstring ExtractDisplayDomain(std::wstring_view url) {
  const size_t scheme = url.find(L"://");
  std::wstring_view rest =
      (scheme != std::wstring_view::npos) ? url.substr(scheme + 3) : url;
  const size_t slash = rest.find(L'/');
  if (slash != std::wstring_view::npos) {
    rest = rest.substr(0, slash);
  }
  if (rest.starts_with(L"www.")) {
    rest.remove_prefix(4);
  }
  return std::wstring(rest);
}

// Parse Chrome's <Profile>\Sessions\Tabs_* SNSS file (best-effort, strictly
// bounds-checked so any future Chromium format change fails safely).
std::vector<RecycleItem> ParseSnssTabsFile(const std::wstring& profile_dir) {
  std::vector<RecycleItem> out;
  if (profile_dir.empty()) {
    return out;
  }

  const std::wstring sessions_dir = profile_dir + L"\\Sessions";
  WIN32_FIND_DATAW fd{};
  HANDLE find = ::FindFirstFileW((sessions_dir + L"\\Tabs_*").c_str(), &fd);
  if (find == INVALID_HANDLE_VALUE) {
    return out;
  }

  std::wstring latest_path;
  uint64_t latest_time = 0;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
      const uint64_t wt =
          (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
          fd.ftLastWriteTime.dwLowDateTime;
      if (wt >= latest_time) {
        latest_time = wt;
        latest_path = sessions_dir + L"\\" + fd.cFileName;
      }
    }
  } while (::FindNextFileW(find, &fd));
  ::FindClose(find);

  if (latest_path.empty()) {
    return out;
  }

  wchar_t temp_dir[MAX_PATH]{};
  ::GetTempPathW(MAX_PATH, temp_dir);
  const std::wstring temp_file =
      std::wstring(temp_dir) + L"cp_tabs_" +
      std::to_wstring(::GetCurrentProcessId()) + L".snss";
  if (!CopyFileSharedLocal(latest_path, temp_file)) {
    return out;
  }

  std::vector<uint8_t> data;
  {
    std::ifstream in(std::filesystem::path(temp_file),
                     std::ios::binary | std::ios::ate);
    if (in.is_open()) {
      const auto sz = in.tellg();
      if (sz > 8 && sz <= 16 * 1024 * 1024) {
        data.resize(static_cast<size_t>(sz));
        in.seekg(0);
        in.read(reinterpret_cast<char*>(data.data()), sz);
      }
    }
  }
  ::DeleteFileW(temp_file.c_str());

  if (data.size() < 8 || std::memcmp(data.data(), "SNSS", 4) != 0) {
    return out;
  }

  auto read_u16 = [&](size_t pos) -> uint16_t {
    uint16_t v = 0;
    std::memcpy(&v, data.data() + pos, 2);
    return v;
  };
  auto read_u32 = [&](size_t pos) -> uint32_t {
    uint32_t v = 0;
    std::memcpy(&v, data.data() + pos, 4);
    return v;
  };

  struct TabNav {
    int32_t tab_id = 0;
    int32_t selected_index = -1;
    std::unordered_map<int32_t, std::pair<std::wstring, std::wstring>> navs;
    bool restored = false;
  };
  std::unordered_map<int32_t, TabNav> tabs;
  std::vector<int32_t> order;

  size_t pos = 8;
  while (pos + 2 <= data.size()) {
    const uint16_t rec_size = read_u16(pos);
    pos += 2;
    if (rec_size == 0 || pos + rec_size > data.size()) {
      break;
    }
    const uint8_t cmd_id = data[pos];
    const uint8_t* payload = data.data() + pos + 1;
    const size_t payload_len = rec_size - 1;
    pos += rec_size;

    // kCommandUpdateTabNavigation = 6
    if (cmd_id == 6 && payload_len >= 12) {
      uint32_t pickle_size = 0;
      std::memcpy(&pickle_size, payload, 4);
      size_t p = 4;
      const size_t limit = std::min(payload_len, static_cast<size_t>(4) + pickle_size);
      auto align4 = [](size_t n) -> size_t { return (n + 3) & ~size_t(3); };
      if (p + 8 <= limit) {
        int32_t tab_id = 0;
        int32_t nav_index = 0;
        std::memcpy(&tab_id, payload + p, 4);
        std::memcpy(&nav_index, payload + p + 4, 4);
        p += 8;

        if (p + 4 <= limit) {
          uint32_t url_len = 0;
          std::memcpy(&url_len, payload + p, 4);
          p += 4;
          const size_t url_step = align4(url_len);
          if (url_len > 0 && url_len <= 4096 && p + url_step <= limit) {
            std::string url_utf8(reinterpret_cast<const char*>(payload + p),
                                 url_len);
            p += url_step;
            std::wstring title;
            if (p + 4 <= limit) {
              uint32_t title_chars = 0;
              std::memcpy(&title_chars, payload + p, 4);
              p += 4;
              const size_t title_bytes = static_cast<size_t>(title_chars) * 2;
              const size_t title_step = align4(title_bytes);
              if (title_chars <= 2048 && p + title_step <= limit) {
                title.resize(title_chars);
                if (title_bytes > 0) {
                  std::memcpy(title.data(), payload + p, title_bytes);
                }
              }
            }
            const std::wstring url_w = Utf8ToWideLocal(url_utf8);
            if (IsNavigableUrl(url_w)) {
              auto& t = tabs[tab_id];
              if (t.tab_id == 0) {
                t.tab_id = tab_id;
                order.push_back(tab_id);
              }
              t.navs[nav_index] = {title, url_w};
            }
          }
        }
      }
    } else if (cmd_id == 2 && payload_len >= 8) {
      // kCommandSelectedNavigationInTab = 2 (tab_id, index, timestamp)
      int32_t tab_id = 0;
      int32_t idx = 0;
      std::memcpy(&tab_id, payload, 4);
      std::memcpy(&idx, payload + 4, 4);
      if (auto it = tabs.find(tab_id); it != tabs.end()) {
        it->second.selected_index = idx;
      }
    } else if (cmd_id == 4 && payload_len >= 4) {
      // kCommandRestoredEntry = 4 (entry_id)
      int32_t entry_id = 0;
      std::memcpy(&entry_id, payload, 4);
      if (auto it = tabs.find(entry_id); it != tabs.end()) {
        it->second.restored = true;
      }
    }
  }

  const int64_t fallback_ts =
      static_cast<int64_t>(std::time(nullptr)) - 60;
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    const auto& t = tabs[*it];
    if (t.restored || t.navs.empty()) {
      continue;
    }
    auto nav_it = t.navs.find(t.selected_index);
    if (nav_it == t.navs.end()) {
      nav_it = std::prev(t.navs.end());
    }
    RecycleItem item;
    item.title = nav_it->second.first.empty() ? nav_it->second.second
                                              : nav_it->second.first;
    item.url = nav_it->second.second;
    item.timestamp_sec = fallback_ts;
    item.from_snss = true;
    out.push_back(std::move(item));
  }
  return out;
}

std::vector<RecycleItem> LoadHistoryFromSqlite(const std::wstring& profile_dir,
                                               int limit) {
  std::vector<RecycleItem> items;
  if (profile_dir.empty()) {
    return items;
  }
  const std::wstring history_path = profile_dir + L"\\History";
  if (::GetFileAttributesW(history_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return items;
  }

  wchar_t temp_dir[MAX_PATH]{};
  ::GetTempPathW(MAX_PATH, temp_dir);
  static std::atomic<uint32_t> seq{0};
  const std::wstring temp_db =
      std::wstring(temp_dir) + L"cp_hist_" +
      std::to_wstring(::GetCurrentProcessId()) + L"_" +
      std::to_wstring(++seq) + L".db";

  if (!CopyFileSharedLocal(history_path, temp_db)) {
    return items;
  }
  CopyFileSharedLocal(history_path + L"-wal", temp_db + L"-wal");
  CopyFileSharedLocal(history_path + L"-shm", temp_db + L"-shm");

  sqlite3* db = nullptr;
  const std::string db_utf8 = WideToUtf8Local(temp_db);
  if (sqlite3_open_v2(db_utf8.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) ==
          SQLITE_OK &&
      db) {
    constexpr char kSql[] =
        "SELECT url, title, last_visit_time FROM urls "
        "WHERE hidden = 0 AND url LIKE 'http%' "
        "ORDER BY last_visit_time DESC LIMIT ?";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, kSql, -1, &stmt, nullptr) == SQLITE_OK && stmt) {
      sqlite3_bind_int(stmt, 1, limit);
      while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* u = sqlite3_column_text(stmt, 0);
        const unsigned char* t = sqlite3_column_text(stmt, 1);
        const int64_t wk_us = sqlite3_column_int64(stmt, 2);
        if (!u) {
          continue;
        }
        RecycleItem item;
        item.url = Utf8ToWideLocal(reinterpret_cast<const char*>(u));
        item.title = t ? Utf8ToWideLocal(reinterpret_cast<const char*>(t)) : L"";
        if (item.title.empty()) {
          item.title = item.url;
        }
        if (wk_us > kWindowsToUnixEpochSec * 1000000LL) {
          item.timestamp_sec = wk_us / 1000000LL - kWindowsToUnixEpochSec;
        }
        items.push_back(std::move(item));
      }
      sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
  }

  ::DeleteFileW(temp_db.c_str());
  ::DeleteFileW((temp_db + L"-wal").c_str());
  ::DeleteFileW((temp_db + L"-shm").c_str());
  return items;
}

std::optional<std::wstring> LookupUrlByTitleInHistory(
    const std::wstring& profile_dir,
    const std::wstring& title) {
  if (profile_dir.empty() || title.empty()) {
    return std::nullopt;
  }
  const std::wstring history_path = profile_dir + L"\\History";
  if (::GetFileAttributesW(history_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
    return std::nullopt;
  }

  wchar_t temp_dir[MAX_PATH]{};
  ::GetTempPathW(MAX_PATH, temp_dir);
  static std::atomic<uint32_t> seq{0};
  const std::wstring temp_db =
      std::wstring(temp_dir) + L"cp_hist_lookup_" +
      std::to_wstring(::GetCurrentProcessId()) + L"_" +
      std::to_wstring(++seq) + L".db";

  if (!CopyFileSharedLocal(history_path, temp_db)) {
    return std::nullopt;
  }
  CopyFileSharedLocal(history_path + L"-wal", temp_db + L"-wal");
  CopyFileSharedLocal(history_path + L"-shm", temp_db + L"-shm");

  std::optional<std::wstring> result;
  sqlite3* db = nullptr;
  const std::string db_utf8 = WideToUtf8Local(temp_db);
  if (sqlite3_open_v2(db_utf8.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) ==
          SQLITE_OK &&
      db) {
    constexpr char kSql[] =
        "SELECT url FROM urls WHERE title = ? AND url LIKE 'http%' "
        "ORDER BY last_visit_time DESC LIMIT 1";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, kSql, -1, &stmt, nullptr) == SQLITE_OK && stmt) {
      const std::string title_utf8 = WideToUtf8Local(title);
      sqlite3_bind_text(stmt, 1, title_utf8.c_str(),
                        static_cast<int>(title_utf8.size()), SQLITE_TRANSIENT);
      if (sqlite3_step(stmt) == SQLITE_ROW) {
        if (const unsigned char* u = sqlite3_column_text(stmt, 0)) {
          result = Utf8ToWideLocal(reinterpret_cast<const char*>(u));
        }
      }
      sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
  }

  ::DeleteFileW(temp_db.c_str());
  ::DeleteFileW((temp_db + L"-wal").c_str());
  ::DeleteFileW((temp_db + L"-shm").c_str());
  return result;
}

struct RecycleManager {
  HWND coordinator_hwnd = nullptr;
  HWND popup_hwnd = nullptr;
  HWND search_edit = nullptr;
  HWND owner_chrome = nullptr;
  HBRUSH edit_bg_brush = nullptr;

  bool coord_registered = false;
  bool popup_registered = false;
  UINT hotkey_vk = 0;
  UINT hotkey_mods = 0;

  std::mutex data_mutex;
  std::vector<RecycleItem> closed_items;
  std::vector<RecycleItem> history_items;
  std::unordered_map<HWND, ActiveTabSnapshot> snapshots;
  bool closed_loaded_from_disk = false;

  // Popup UI state
  int active_tab = 0;  // 0 = recycle bin, 1 = history
  std::wstring filter_text;
  std::vector<RecycleItem> visible_items;
  int selected_index = 0;
  int hover_index = -1;
  int hover_btn = 0;  // 0=none, 1=tab0, 2=tab1, 3=restore_all, 4=clear, 5=close, 6=row_del, 7=full_history
  int scroll_offset_px = 0;
  UINT dpi = kDefaultDpi;
  int win_w = 520;
  int win_h = 560;
  std::vector<std::wstring> batch_restore_urls;

  ComPtr<ID2D1Factory> d2d_factory;
  ComPtr<IDWriteFactory> dwrite_factory;
  ComPtr<ID2D1HwndRenderTarget> rt;
  std::unordered_map<const FaviconBitmap*, ComPtr<ID2D1Bitmap>> bitmap_cache;
};

RecycleManager& GetMgr() {
  static RecycleManager mgr;
  return mgr;
}

std::wstring GetStorageFilePath() {
  const std::wstring profile = BookmarkModel::Instance().GetProfileDir();
  if (!profile.empty()) {
    return profile + L"\\ChromePlus_ClosedTabs.tsv";
  }
  return GetAppDir() + L"\\ChromePlus_ClosedTabs.tsv";
}

void SaveClosedItemsLocked(const std::vector<RecycleItem>& items) {
  const std::wstring path = GetStorageFilePath();
  std::ofstream out(std::filesystem::path(path),
                    std::ios::binary | std::ios::trunc);
  if (!out.is_open()) {
    return;
  }
  auto sanitize = [](std::wstring_view s) {
    std::string u = WideToUtf8Local(s);
    for (char& c : u) {
      if (c == '\t' || c == '\r' || c == '\n') {
        c = ' ';
      }
    }
    return u;
  };
  for (const auto& item : items) {
    out << item.timestamp_sec << '\t' << sanitize(item.url) << '\t'
        << sanitize(item.title) << '\n';
  }
}

void LoadClosedItemsIfNeeded() {
  auto& mgr = GetMgr();
  std::lock_guard lock(mgr.data_mutex);
  if (mgr.closed_loaded_from_disk) {
    return;
  }
  mgr.closed_loaded_from_disk = true;

  const std::wstring path = GetStorageFilePath();
  std::ifstream in(std::filesystem::path(path), std::ios::binary);
  if (in.is_open()) {
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      const size_t t1 = line.find('\t');
      if (t1 == std::string::npos) {
        continue;
      }
      const size_t t2 = line.find('\t', t1 + 1);
      if (t2 == std::string::npos) {
        continue;
      }
      RecycleItem item;
      item.timestamp_sec = std::strtoll(line.substr(0, t1).c_str(), nullptr, 10);
      item.url = Utf8ToWideLocal(line.substr(t1 + 1, t2 - t1 - 1));
      item.title = Utf8ToWideLocal(line.substr(t2 + 1));
      if (IsNavigableUrl(item.url)) {
        if (item.title.empty()) {
          item.title = item.url;
        }
        mgr.closed_items.push_back(std::move(item));
      }
    }
  }
}

void MergeSnssIntoClosedItems() {
  const std::wstring profile = BookmarkModel::Instance().GetProfileDir();
  if (profile.empty()) {
    return;
  }
  auto snss = ParseSnssTabsFile(profile);
  if (snss.empty()) {
    return;
  }
  auto& mgr = GetMgr();
  std::lock_guard lock(mgr.data_mutex);
  std::unordered_set<std::wstring> seen;
  for (const auto& existing : mgr.closed_items) {
    seen.insert(existing.url);
  }
  for (auto& item : snss) {
    if (!seen.contains(item.url)) {
      seen.insert(item.url);
      mgr.closed_items.push_back(std::move(item));
    }
  }
  const size_t max_n = static_cast<size_t>(config.GetRecycleBinMaxItems());
  if (mgr.closed_items.size() > max_n) {
    mgr.closed_items.resize(max_n);
  }
}

void CaptureSnapshotForWindow(HWND root, bool read_omnibox) {
  if (!root || !::IsWindow(root) || ::IsIconic(root)) {
    return;
  }
  wchar_t buf[512]{};
  const int len = ::GetWindowTextW(root, buf, 512);
  if (len <= 0) {
    return;
  }
  const std::wstring title =
      StripBrowserTitleSuffix(std::wstring(buf, static_cast<size_t>(len)));
  if (title.empty()) {
    return;
  }

  std::wstring url;
  if (read_omnibox) {
    if (auto omni = GetOmniboxText(root)) {
      url = NormalizeOmniboxUrl(*omni);
    }
  }

  auto& mgr = GetMgr();
  std::lock_guard lock(mgr.data_mutex);
  auto& snap = mgr.snapshots[root];
  if (snap.title != title || (!url.empty() && snap.url != url)) {
    if (snap.title != title && url.empty()) {
      snap.url.clear();
    }
    snap.title = title;
    if (!url.empty()) {
      snap.url = url;
    }
    snap.updated_sec = static_cast<int64_t>(std::time(nullptr));
  }
}

void RecordClosedTabInternal(const std::wstring& raw_title,
                             const std::wstring& raw_url) {
  std::wstring title = StripBrowserTitleSuffix(raw_title);
  std::wstring url = raw_url;

  if (url.empty() && !title.empty()) {
    const std::wstring profile = BookmarkModel::Instance().GetProfileDir();
    if (auto found = LookupUrlByTitleInHistory(profile, title)) {
      url = *found;
    }
  }
  if (!IsNavigableUrl(url)) {
    return;
  }
  if (title.empty()) {
    title = url;
  }

  LoadClosedItemsIfNeeded();
  auto& mgr = GetMgr();
  std::lock_guard lock(mgr.data_mutex);

  std::erase_if(mgr.closed_items, [&](const RecycleItem& item) {
    return item.url == url;
  });

  RecycleItem item;
  item.title = std::move(title);
  item.url = std::move(url);
  item.timestamp_sec = static_cast<int64_t>(std::time(nullptr));
  mgr.closed_items.insert(mgr.closed_items.begin(), std::move(item));

  const size_t max_n = static_cast<size_t>(config.GetRecycleBinMaxItems());
  if (mgr.closed_items.size() > max_n) {
    mgr.closed_items.resize(max_n);
  }
  SaveClosedItemsLocked(mgr.closed_items);
}

void RecordActiveTabBeforeClose(HWND root) {
  if (!root || !::IsWindow(root)) {
    return;
  }
  CaptureSnapshotForWindow(root, /*read_omnibox=*/true);
  ActiveTabSnapshot snap;
  {
    auto& mgr = GetMgr();
    std::lock_guard lock(mgr.data_mutex);
    if (auto it = mgr.snapshots.find(root); it != mgr.snapshots.end()) {
      snap = it->second;
    }
  }
  if (!snap.title.empty() || !snap.url.empty()) {
    RecordClosedTabInternal(snap.title, snap.url);
  }
}

void RebuildVisibleList() {
  auto& mgr = GetMgr();
  const std::wstring q = ToLowerCopy(mgr.filter_text);
  mgr.visible_items.clear();
  {
    std::lock_guard lock(mgr.data_mutex);
    const auto& src =
        (mgr.active_tab == 0) ? mgr.closed_items : mgr.history_items;
    for (const auto& item : src) {
      if (q.empty() ||
          ToLowerCopy(item.title).find(q) != std::wstring::npos ||
          ToLowerCopy(item.url).find(q) != std::wstring::npos) {
        mgr.visible_items.push_back(item);
      }
    }
  }
  const int count = static_cast<int>(mgr.visible_items.size());
  if (count == 0) {
    mgr.selected_index = -1;
    mgr.scroll_offset_px = 0;
  } else {
    mgr.selected_index = std::clamp(mgr.selected_index, 0, count - 1);
  }
}

struct PopupMetrics {
  int header_h = 44;
  int search_h = 38;
  int footer_h = 30;
  int item_h = 46;
  int list_top = 82;
  int list_bottom = 530;
  int list_h = 448;
  int pad_x = 12;
};

PopupMetrics ComputeMetrics() {
  auto& mgr = GetMgr();
  PopupMetrics m;
  m.header_h = ScalePx(44, mgr.dpi);
  m.search_h = ScalePx(38, mgr.dpi);
  m.footer_h = ScalePx(30, mgr.dpi);
  m.item_h = ScalePx(46, mgr.dpi);
  m.pad_x = ScalePx(12, mgr.dpi);
  m.list_top = m.header_h + m.search_h;
  m.list_bottom = std::max(m.list_top + m.item_h, mgr.win_h - m.footer_h);
  m.list_h = m.list_bottom - m.list_top;
  return m;
}

void ClampScroll() {
  auto& mgr = GetMgr();
  const auto m = ComputeMetrics();
  const int total_h = static_cast<int>(mgr.visible_items.size()) * m.item_h;
  const int max_scroll = std::max(0, total_h - m.list_h);
  mgr.scroll_offset_px = std::clamp(mgr.scroll_offset_px, 0, max_scroll);
}

void EnsureSelectedVisible() {
  auto& mgr = GetMgr();
  if (mgr.selected_index < 0) {
    return;
  }
  const auto m = ComputeMetrics();
  const int item_top = mgr.selected_index * m.item_h;
  const int item_bot = item_top + m.item_h;
  if (item_top < mgr.scroll_offset_px) {
    mgr.scroll_offset_px = item_top;
  } else if (item_bot > mgr.scroll_offset_px + m.list_h) {
    mgr.scroll_offset_px = item_bot - m.list_h;
  }
  ClampScroll();
}

void ClosePopup() {
  auto& mgr = GetMgr();
  if (mgr.popup_hwnd && ::IsWindow(mgr.popup_hwnd)) {
    ::KillTimer(mgr.popup_hwnd, kBatchRestoreTimerId);
    ::DestroyWindow(mgr.popup_hwnd);
  }
  mgr.popup_hwnd = nullptr;
  mgr.search_edit = nullptr;
  if (mgr.edit_bg_brush) {
    ::DeleteObject(mgr.edit_bg_brush);
    mgr.edit_bg_brush = nullptr;
  }
  mgr.rt.Reset();
  mgr.bitmap_cache.clear();
}

void ReopenItemAt(int index, bool keep_open = false) {
  auto& mgr = GetMgr();
  if (index < 0 || index >= static_cast<int>(mgr.visible_items.size())) {
    return;
  }
  const RecycleItem chosen = mgr.visible_items[index];
  HWND target_chrome = mgr.owner_chrome;
  if (!target_chrome || !::IsWindow(target_chrome)) {
    HWND fg = ::GetForegroundWindow();
    target_chrome = fg ? ::GetAncestor(fg, GA_ROOT) : nullptr;
  }

  if (mgr.active_tab == 0 && config.IsRecycleBinRemoveAfterReopen()) {
    std::lock_guard lock(mgr.data_mutex);
    std::erase_if(mgr.closed_items, [&](const RecycleItem& it) {
      return it.url == chosen.url;
    });
    SaveClosedItemsLocked(mgr.closed_items);
  }

  if (!keep_open) {
    ClosePopup();
  } else {
    RebuildVisibleList();
    if (mgr.popup_hwnd) {
      ::InvalidateRect(mgr.popup_hwnd, nullptr, FALSE);
    }
  }

  if (target_chrome && IsChromeWindow(target_chrome)) {
    ::SetForegroundWindow(target_chrome);
    OpenInNewTab(target_chrome, chosen.url,
                 config.IsRecycleBinReopenInBackground());
  }
}

void DeleteClosedItemAt(int index) {
  auto& mgr = GetMgr();
  if (mgr.active_tab != 0 || index < 0 ||
      index >= static_cast<int>(mgr.visible_items.size())) {
    return;
  }
  const std::wstring url = mgr.visible_items[index].url;
  {
    std::lock_guard lock(mgr.data_mutex);
    std::erase_if(mgr.closed_items, [&](const RecycleItem& it) {
      return it.url == url;
    });
    SaveClosedItemsLocked(mgr.closed_items);
  }
  RebuildVisibleList();
  ClampScroll();
  if (mgr.popup_hwnd) {
    ::InvalidateRect(mgr.popup_hwnd, nullptr, FALSE);
  }
}

void ClearAllClosedItems() {
  auto& mgr = GetMgr();
  {
    std::lock_guard lock(mgr.data_mutex);
    mgr.closed_items.clear();
    SaveClosedItemsLocked(mgr.closed_items);
  }
  RebuildVisibleList();
  if (mgr.popup_hwnd) {
    ::InvalidateRect(mgr.popup_hwnd, nullptr, FALSE);
  }
}

void RestoreBatchClosedItems() {
  auto& mgr = GetMgr();
  if (mgr.active_tab != 0 || mgr.visible_items.empty() || !mgr.owner_chrome) {
    return;
  }
  std::vector<std::wstring> urls;
  const int count = std::min<int>(10, static_cast<int>(mgr.visible_items.size()));
  for (int i = 0; i < count; ++i) {
    urls.push_back(mgr.visible_items[i].url);
  }
  if (config.IsRecycleBinRemoveAfterReopen()) {
    std::lock_guard lock(mgr.data_mutex);
    for (const auto& u : urls) {
      std::erase_if(mgr.closed_items, [&](const RecycleItem& it) {
        return it.url == u;
      });
    }
    SaveClosedItemsLocked(mgr.closed_items);
  }

  HWND root = mgr.owner_chrome;
  std::wstring first = std::move(urls.front());
  urls.erase(urls.begin());
  mgr.batch_restore_urls = std::move(urls);
  ::SetForegroundWindow(root);
  OpenInNewTab(root, std::move(first), /*background=*/false);
  if (!mgr.batch_restore_urls.empty() && mgr.popup_hwnd) {
    ::SetTimer(mgr.popup_hwnd, kBatchRestoreTimerId, 110, nullptr);
  } else {
    ClosePopup();
  }
}

ComPtr<ID2D1Bitmap> GetOrCreateBitmap(ID2D1RenderTarget* rt,
                                      const FaviconBitmap* fav) {
  if (!rt || !fav || fav->width <= 0 || fav->height <= 0 ||
      fav->bgra_pixels.empty()) {
    return nullptr;
  }
  auto& mgr = GetMgr();
  if (auto it = mgr.bitmap_cache.find(fav); it != mgr.bitmap_cache.end()) {
    return it->second;
  }
  D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                        D2D1_ALPHA_MODE_PREMULTIPLIED));
  ComPtr<ID2D1Bitmap> bmp;
  if (SUCCEEDED(rt->CreateBitmap(
          D2D1::SizeU(static_cast<UINT32>(fav->width),
                      static_cast<UINT32>(fav->height)),
          fav->bgra_pixels.data(), static_cast<UINT32>(fav->width * 4),
          &props, &bmp))) {
    mgr.bitmap_cache.emplace(fav, bmp);
  }
  return bmp;
}

struct HeaderHitRects {
  RECT tab0{};
  RECT tab1{};
  RECT restore_all{};
  RECT clear_btn{};
  RECT close_btn{};
  RECT full_history{};
};

HeaderHitRects ComputeHeaderRects() {
  auto& mgr = GetMgr();
  const auto m = ComputeMetrics();
  HeaderHitRects r;
  const int pad = m.pad_x;
  const int tab_y = ScalePx(8, mgr.dpi);
  const int tab_h = ScalePx(28, mgr.dpi);
  const int tab0_w = ScalePx(104, mgr.dpi);
  const int tab1_w = ScalePx(86, mgr.dpi);
  r.tab0 = RECT{pad, tab_y, pad + tab0_w, tab_y + tab_h};
  r.tab1 = RECT{r.tab0.right + ScalePx(6, mgr.dpi), tab_y,
                r.tab0.right + ScalePx(6, mgr.dpi) + tab1_w, tab_y + tab_h};

  const int close_w = ScalePx(26, mgr.dpi);
  r.close_btn =
      RECT{mgr.win_w - pad - close_w, tab_y, mgr.win_w - pad, tab_y + tab_h};
  const int clr_w = ScalePx(48, mgr.dpi);
  r.clear_btn = RECT{r.close_btn.left - ScalePx(6, mgr.dpi) - clr_w, tab_y,
                     r.close_btn.left - ScalePx(6, mgr.dpi), tab_y + tab_h};
  const int res_w = ScalePx(68, mgr.dpi);
  r.restore_all = RECT{r.clear_btn.left - ScalePx(6, mgr.dpi) - res_w, tab_y,
                       r.clear_btn.left - ScalePx(6, mgr.dpi), tab_y + tab_h};

  r.full_history = RECT{mgr.win_w - pad - ScalePx(106, mgr.dpi), m.list_bottom,
                        mgr.win_w - pad, mgr.win_h};
  return r;
}

RECT ComputeRowDeleteRect(int row_y, int item_h) {
  auto& mgr = GetMgr();
  const int btn_sz = ScalePx(22, mgr.dpi);
  const int right = mgr.win_w - ScalePx(16, mgr.dpi);
  const int top = row_y + (item_h - btn_sz) / 2;
  return RECT{right - btn_sz, top, right, top + btn_sz};
}

void PaintPopup() {
  auto& mgr = GetMgr();
  if (!mgr.popup_hwnd || !::IsWindow(mgr.popup_hwnd)) {
    return;
  }
  if (!mgr.d2d_factory) {
    if (FAILED(::D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED,
            mgr.d2d_factory.ReleaseAndGetAddressOf()))) {
      return;
    }
  }
  if (!mgr.dwrite_factory) {
    if (FAILED(::DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(
                mgr.dwrite_factory.ReleaseAndGetAddressOf())))) {
      return;
    }
  }

  RECT rc{};
  ::GetClientRect(mgr.popup_hwnd, &rc);
  const UINT w = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
  const UINT h = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));

  if (!mgr.rt) {
    D2D1_RENDER_TARGET_PROPERTIES rtp = D2D1::RenderTargetProperties();
    rtp.dpiX = 96.0f;
    rtp.dpiY = 96.0f;
    D2D1_HWND_RENDER_TARGET_PROPERTIES hrtp =
        D2D1::HwndRenderTargetProperties(mgr.popup_hwnd, D2D1::SizeU(w, h));
    if (FAILED(mgr.d2d_factory->CreateHwndRenderTarget(rtp, hrtp, &mgr.rt))) {
      return;
    }
  } else {
    const D2D1_SIZE_U cur_sz = mgr.rt->GetSize();
    if (cur_sz.width != w || cur_sz.height != h) {
      mgr.rt->Resize(D2D1::SizeU(w, h));
    }
  }

  const RbTheme th = ResolveTheme();
  const auto m = ComputeMetrics();
  const auto hr = ComputeHeaderRects();

  mgr.rt->BeginDraw();
  mgr.rt->Clear(th.bg);

  ComPtr<ID2D1SolidColorBrush> header_brush;
  ComPtr<ID2D1SolidColorBrush> search_brush;
  ComPtr<ID2D1SolidColorBrush> border_brush;
  ComPtr<ID2D1SolidColorBrush> divider_brush;
  ComPtr<ID2D1SolidColorBrush> text_brush;
  ComPtr<ID2D1SolidColorBrush> muted_brush;
  ComPtr<ID2D1SolidColorBrush> hover_brush;
  ComPtr<ID2D1SolidColorBrush> sel_brush;
  ComPtr<ID2D1SolidColorBrush> accent_brush;
  ComPtr<ID2D1SolidColorBrush> accent_soft_brush;
  ComPtr<ID2D1SolidColorBrush> danger_brush;
  ComPtr<ID2D1SolidColorBrush> scroll_brush;

  mgr.rt->CreateSolidColorBrush(th.header_bg, &header_brush);
  mgr.rt->CreateSolidColorBrush(th.search_bg, &search_brush);
  mgr.rt->CreateSolidColorBrush(th.border, &border_brush);
  mgr.rt->CreateSolidColorBrush(th.divider, &divider_brush);
  mgr.rt->CreateSolidColorBrush(th.text, &text_brush);
  mgr.rt->CreateSolidColorBrush(th.muted, &muted_brush);
  mgr.rt->CreateSolidColorBrush(th.hover, &hover_brush);
  mgr.rt->CreateSolidColorBrush(th.selected, &sel_brush);
  mgr.rt->CreateSolidColorBrush(th.accent, &accent_brush);
  mgr.rt->CreateSolidColorBrush(th.accent_soft, &accent_soft_brush);
  mgr.rt->CreateSolidColorBrush(th.danger, &danger_brush);
  mgr.rt->CreateSolidColorBrush(th.scrollbar, &scroll_brush);

  ComPtr<IDWriteTextFormat> fmt_title;
  ComPtr<IDWriteTextFormat> fmt_sub;
  ComPtr<IDWriteTextFormat> fmt_tab;
  mgr.dwrite_factory->CreateTextFormat(
      L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
      static_cast<float>(ScalePx(13, mgr.dpi)), L"", &fmt_title);
  mgr.dwrite_factory->CreateTextFormat(
      L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
      static_cast<float>(ScalePx(11, mgr.dpi)), L"", &fmt_sub);
  mgr.dwrite_factory->CreateTextFormat(
      L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
      static_cast<float>(ScalePx(12, mgr.dpi)), L"", &fmt_tab);

  if (fmt_title) {
    DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    fmt_title->SetTrimming(&trim, nullptr);
    fmt_title->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt_title->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  if (fmt_sub) {
    DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    fmt_sub->SetTrimming(&trim, nullptr);
    fmt_sub->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    fmt_sub->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  if (fmt_tab) {
    fmt_tab->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    fmt_tab->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }

  // Header & Search background
  mgr.rt->FillRectangle(
      D2D1::RectF(0, 0, static_cast<float>(w), static_cast<float>(m.list_top)),
      header_brush.Get());

  auto draw_pill = [&](const RECT& r, std::wstring_view label, bool active,
                       bool hovered, ID2D1SolidColorBrush* txt) {
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
        D2D1::RectF(static_cast<float>(r.left), static_cast<float>(r.top),
                    static_cast<float>(r.right), static_cast<float>(r.bottom)),
        static_cast<float>(ScalePx(6, mgr.dpi)),
        static_cast<float>(ScalePx(6, mgr.dpi)));
    if (active) {
      mgr.rt->FillRoundedRectangle(rr, accent_soft_brush.Get());
    } else if (hovered) {
      mgr.rt->FillRoundedRectangle(rr, hover_brush.Get());
    }
    if (fmt_tab) {
      mgr.rt->DrawTextW(label.data(), static_cast<UINT32>(label.size()),
                        fmt_tab.Get(), rr.rect, txt);
    }
  };

  size_t closed_count = 0;
  {
    std::lock_guard lock(mgr.data_mutex);
    closed_count = mgr.closed_items.size();
  }
  const std::wstring tab0_label =
      L"\u7f51\u9875\u56de\u6536\u7ad9 (" + std::to_wstring(closed_count) + L")";
  draw_pill(hr.tab0, tab0_label, mgr.active_tab == 0, mgr.hover_btn == 1,
            mgr.active_tab == 0 ? accent_brush.Get() : text_brush.Get());
  draw_pill(hr.tab1, L"\u6d4f\u89c8\u5386\u53f2", mgr.active_tab == 1,
            mgr.hover_btn == 2,
            mgr.active_tab == 1 ? accent_brush.Get() : text_brush.Get());

  if (mgr.active_tab == 0) {
    draw_pill(hr.restore_all, L"\u5168\u90e8\u6062\u590d", false,
              mgr.hover_btn == 3, accent_brush.Get());
    draw_pill(hr.clear_btn, L"\u6e05\u7a7a", false, mgr.hover_btn == 4,
              muted_brush.Get());
  }
  draw_pill(hr.close_btn, L"\u00d7", false, mgr.hover_btn == 5,
            muted_brush.Get());

  // Search box frame
  const float sx1 = static_cast<float>(m.pad_x);
  const float sx2 = static_cast<float>(w) - static_cast<float>(m.pad_x);
  const float sy1 = static_cast<float>(m.header_h + ScalePx(4, mgr.dpi));
  const float sy2 = static_cast<float>(m.list_top - ScalePx(6, mgr.dpi));
  const D2D1_ROUNDED_RECT search_rr = D2D1::RoundedRect(
      D2D1::RectF(sx1, sy1, sx2, sy2), static_cast<float>(ScalePx(6, mgr.dpi)),
      static_cast<float>(ScalePx(6, mgr.dpi)));
  mgr.rt->FillRoundedRectangle(search_rr, search_brush.Get());
  mgr.rt->DrawRoundedRectangle(search_rr, border_brush.Get(), 1.0f);

  mgr.rt->DrawLine(D2D1::Point2F(0, static_cast<float>(m.list_top)),
                   D2D1::Point2F(static_cast<float>(w),
                                 static_cast<float>(m.list_top)),
                   divider_brush.Get(), 1.0f);

  // List area clipped
  mgr.rt->PushAxisAlignedClip(
      D2D1::RectF(0, static_cast<float>(m.list_top), static_cast<float>(w),
                  static_cast<float>(m.list_bottom)),
      D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

  const int item_count = static_cast<int>(mgr.visible_items.size());
  if (item_count == 0) {
    if (fmt_tab) {
      const wchar_t* empty_msg =
          (mgr.active_tab == 0)
              ? L"\u6682\u65e0\u5df2\u5173\u95ed\u7684\u7f51\u9875\u8bb0\u5f55"
              : L"\u672a\u627e\u5230\u5339\u914d\u7684\u6d4f\u89c8\u5386\u53f2";
      mgr.rt->DrawTextW(
          empty_msg, static_cast<UINT32>(std::wcslen(empty_msg)),
          fmt_tab.Get(),
          D2D1::RectF(0, static_cast<float>(m.list_top), static_cast<float>(w),
                      static_cast<float>(m.list_bottom)),
          muted_brush.Get());
    }
  } else {
    const int first_idx = std::max(0, mgr.scroll_offset_px / m.item_h);
    const int last_idx = std::min(
        item_count - 1, (mgr.scroll_offset_px + m.list_h) / m.item_h + 1);
    const int icon_sz = ScalePx(16, mgr.dpi);
    const int time_w = ScalePx(88, mgr.dpi);

    for (int i = first_idx; i <= last_idx; ++i) {
      const int row_y = m.list_top + i * m.item_h - mgr.scroll_offset_px;
      const D2D1_RECT_F row_rc = D2D1::RectF(
          static_cast<float>(ScalePx(6, mgr.dpi)), static_cast<float>(row_y + 2),
          static_cast<float>(w - ScalePx(10, mgr.dpi)),
          static_cast<float>(row_y + m.item_h - 2));
      if (i == mgr.selected_index) {
        mgr.rt->FillRoundedRectangle(
            D2D1::RoundedRect(row_rc, 6.0f, 6.0f), sel_brush.Get());
      } else if (i == mgr.hover_index) {
        mgr.rt->FillRoundedRectangle(
            D2D1::RoundedRect(row_rc, 6.0f, 6.0f), hover_brush.Get());
      }

      const auto& item = mgr.visible_items[i];
      const int icon_x = ScalePx(14, mgr.dpi);
      const int icon_y = row_y + (m.item_h - icon_sz) / 2;
      const auto fav = BookmarkModel::Instance().GetFavicon(item.url);
      if (fav) {
        if (auto bmp = GetOrCreateBitmap(mgr.rt.Get(), fav.get())) {
          mgr.rt->DrawBitmap(
              bmp.Get(),
              D2D1::RectF(static_cast<float>(icon_x),
                          static_cast<float>(icon_y),
                          static_cast<float>(icon_x + icon_sz),
                          static_cast<float>(icon_y + icon_sz)));
        }
      } else {
        const float cx = static_cast<float>(icon_x) + icon_sz * 0.5f;
        const float cy = static_cast<float>(icon_y) + icon_sz * 0.5f;
        const float rad = icon_sz * 0.4f;
        mgr.rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad),
                            muted_brush.Get(), 1.2f);
      }

      const bool show_del =
          (mgr.active_tab == 0 && (i == mgr.hover_index || i == mgr.selected_index));
      const int right_pad =
          show_del ? ScalePx(44, mgr.dpi) : ScalePx(16, mgr.dpi);
      const float text_left = static_cast<float>(icon_x + icon_sz + ScalePx(10, mgr.dpi));
      const float text_right = static_cast<float>(w - right_pad - time_w);

      if (fmt_title && text_right > text_left) {
        const D2D1_RECT_F title_rc = D2D1::RectF(
            text_left, static_cast<float>(row_y + ScalePx(5, mgr.dpi)),
            text_right, static_cast<float>(row_y + ScalePx(24, mgr.dpi)));
        mgr.rt->DrawTextW(item.title.c_str(),
                          static_cast<UINT32>(item.title.size()),
                          fmt_title.Get(), title_rc, text_brush.Get());
      }
      if (fmt_sub && text_right > text_left) {
        const std::wstring sub = ExtractDisplayDomain(item.url);
        const D2D1_RECT_F sub_rc = D2D1::RectF(
            text_left, static_cast<float>(row_y + ScalePx(24, mgr.dpi)),
            text_right, static_cast<float>(row_y + ScalePx(41, mgr.dpi)));
        mgr.rt->DrawTextW(sub.c_str(), static_cast<UINT32>(sub.size()),
                          fmt_sub.Get(), sub_rc, muted_brush.Get());
      }

      const std::wstring rel = FormatRelativeTime(item.timestamp_sec);
      if (fmt_sub && !rel.empty()) {
        fmt_sub->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        const D2D1_RECT_F time_rc = D2D1::RectF(
            text_right, static_cast<float>(row_y + ScalePx(5, mgr.dpi)),
            static_cast<float>(w - right_pad),
            static_cast<float>(row_y + m.item_h - ScalePx(5, mgr.dpi)));
        mgr.rt->DrawTextW(rel.c_str(), static_cast<UINT32>(rel.size()),
                          fmt_sub.Get(), time_rc, muted_brush.Get());
        fmt_sub->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
      }

      if (show_del && fmt_tab) {
        const RECT del_rc = ComputeRowDeleteRect(row_y, m.item_h);
        const bool del_hovered = (i == mgr.hover_index && mgr.hover_btn == 6);
        if (del_hovered) {
          mgr.rt->FillRoundedRectangle(
              D2D1::RoundedRect(
                  D2D1::RectF(static_cast<float>(del_rc.left),
                              static_cast<float>(del_rc.top),
                              static_cast<float>(del_rc.right),
                              static_cast<float>(del_rc.bottom)),
                  4.0f, 4.0f),
              hover_brush.Get());
        }
        mgr.rt->DrawTextW(
            L"\u00d7", 1, fmt_tab.Get(),
            D2D1::RectF(static_cast<float>(del_rc.left),
                        static_cast<float>(del_rc.top),
                        static_cast<float>(del_rc.right),
                        static_cast<float>(del_rc.bottom)),
            del_hovered ? danger_brush.Get() : muted_brush.Get());
      }
    }

    // Scrollbar
    const int total_h = item_count * m.item_h;
    if (total_h > m.list_h) {
      const float track_h = static_cast<float>(m.list_h - 8);
      const float thumb_h =
          std::max(24.0f, track_h * static_cast<float>(m.list_h) /
                              static_cast<float>(total_h));
      const float max_scroll = static_cast<float>(total_h - m.list_h);
      const float thumb_y =
          static_cast<float>(m.list_top + 4) +
          (track_h - thumb_h) *
              (static_cast<float>(mgr.scroll_offset_px) / max_scroll);
      mgr.rt->FillRoundedRectangle(
          D2D1::RoundedRect(
              D2D1::RectF(static_cast<float>(w - 7), thumb_y,
                          static_cast<float>(w - 3), thumb_y + thumb_h),
              2.0f, 2.0f),
          scroll_brush.Get());
    }
  }

  mgr.rt->PopAxisAlignedClip();

  // Footer
  mgr.rt->FillRectangle(
      D2D1::RectF(0, static_cast<float>(m.list_bottom), static_cast<float>(w),
                  static_cast<float>(h)),
      header_brush.Get());
  mgr.rt->DrawLine(
      D2D1::Point2F(0, static_cast<float>(m.list_bottom)),
      D2D1::Point2F(static_cast<float>(w), static_cast<float>(m.list_bottom)),
      divider_brush.Get(), 1.0f);

  if (fmt_sub) {
    const std::wstring tip =
        L"\u5171 " + std::to_wstring(item_count) +
        L" \u6761 \u00b7 \u2191\u2193 \u9009\u62e9 \u00b7 Enter \u6253\u5f00 \u00b7 Tab \u5207\u6362 \u00b7 Esc \u5173\u95ed";
    mgr.rt->DrawTextW(
        tip.c_str(), static_cast<UINT32>(tip.size()), fmt_sub.Get(),
        D2D1::RectF(static_cast<float>(m.pad_x),
                    static_cast<float>(m.list_bottom),
                    static_cast<float>(hr.full_history.left),
                    static_cast<float>(h)),
        muted_brush.Get());

    fmt_sub->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    const wchar_t hist_lbl[] = L"\u5b8c\u6574\u5386\u53f2 (Ctrl+H)";
    mgr.rt->DrawTextW(
        hist_lbl, static_cast<UINT32>(std::wcslen(hist_lbl)), fmt_sub.Get(),
        D2D1::RectF(static_cast<float>(hr.full_history.left),
                    static_cast<float>(m.list_bottom),
                    static_cast<float>(w - m.pad_x), static_cast<float>(h)),
        mgr.hover_btn == 7 ? accent_brush.Get() : muted_brush.Get());
    fmt_sub->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  }

  // Outer border
  mgr.rt->DrawRectangle(
      D2D1::RectF(0.5f, 0.5f, static_cast<float>(w) - 0.5f,
                  static_cast<float>(h) - 0.5f),
      border_brush.Get(), 1.0f);

  if (mgr.rt->EndDraw() == D2DERR_RECREATE_TARGET) {
    mgr.rt.Reset();
    mgr.bitmap_cache.clear();
  }
}

LRESULT CALLBACK SearchEditSubclassProc(HWND hwnd,
                                        UINT msg,
                                        WPARAM wParam,
                                        LPARAM lParam,
                                        UINT_PTR uIdSubclass,
                                        DWORD_PTR) {
  auto& mgr = GetMgr();
  if (msg == WM_KEYDOWN) {
    if (wParam == VK_ESCAPE) {
      ClosePopup();
      return 0;
    }
    if (wParam == VK_UP) {
      if (!mgr.visible_items.empty()) {
        mgr.selected_index = std::max(0, mgr.selected_index - 1);
        EnsureSelectedVisible();
        ::InvalidateRect(mgr.popup_hwnd, nullptr, FALSE);
      }
      return 0;
    }
    if (wParam == VK_DOWN) {
      if (!mgr.visible_items.empty()) {
        mgr.selected_index =
            std::min(static_cast<int>(mgr.visible_items.size()) - 1,
                     mgr.selected_index + 1);
        EnsureSelectedVisible();
        ::InvalidateRect(mgr.popup_hwnd, nullptr, FALSE);
      }
      return 0;
    }
    if (wParam == VK_RETURN) {
      ReopenItemAt(mgr.selected_index,
                   (IsKeyPressed(VK_SHIFT) || IsKeyPressed(VK_CONTROL)));
      return 0;
    }
    if (wParam == VK_TAB) {
      mgr.active_tab = (mgr.active_tab == 0) ? 1 : 0;
      mgr.selected_index = 0;
      mgr.scroll_offset_px = 0;
      RebuildVisibleList();
      ::InvalidateRect(mgr.popup_hwnd, nullptr, FALSE);
      return 0;
    }
    if (wParam == VK_DELETE &&
        (mgr.filter_text.empty() || IsKeyPressed(VK_SHIFT))) {
      DeleteClosedItemAt(mgr.selected_index);
      return 0;
    }
  }
  if (msg == WM_NCDESTROY) {
    ::RemoveWindowSubclass(hwnd, SearchEditSubclassProc, uIdSubclass);
  }
  return ::DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK PopupWndProc(HWND hwnd,
                              UINT msg,
                              WPARAM wParam,
                              LPARAM lParam) {
  auto& mgr = GetMgr();
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      ::BeginPaint(hwnd, &ps);
      PaintPopup();
      ::EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_CTLCOLOREDIT: {
      HDC hdc = reinterpret_cast<HDC>(wParam);
      const RbTheme th = ResolveTheme();
      const COLORREF bg_rgb =
          th.is_dark ? RGB(0x1E, 0x1F, 0x22) : RGB(0xFF, 0xFF, 0xFF);
      const COLORREF fg_rgb =
          th.is_dark ? RGB(0xE8, 0xEA, 0xED) : RGB(0x20, 0x21, 0x24);
      ::SetTextColor(hdc, fg_rgb);
      ::SetBkColor(hdc, bg_rgb);
      if (!mgr.edit_bg_brush) {
        mgr.edit_bg_brush = ::CreateSolidBrush(bg_rgb);
      }
      return reinterpret_cast<LRESULT>(mgr.edit_bg_brush);
    }
    case WM_COMMAND: {
      if (LOWORD(wParam) == kEditSearchId && HIWORD(wParam) == EN_CHANGE &&
          mgr.search_edit) {
        wchar_t buf[256]{};
        ::GetWindowTextW(mgr.search_edit, buf, 256);
        mgr.filter_text = buf;
        mgr.selected_index = 0;
        mgr.scroll_offset_px = 0;
        RebuildVisibleList();
        ::InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      break;
    }
    case WM_MOUSEWHEEL: {
      const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
      const auto m = ComputeMetrics();
      mgr.scroll_offset_px -= (delta / WHEEL_DELTA) * m.item_h * 2;
      ClampScroll();
      ::InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_MOUSEMOVE: {
      TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
      ::TrackMouseEvent(&tme);
      const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      const auto m = ComputeMetrics();
      const auto hr = ComputeHeaderRects();

      int new_btn = 0;
      int new_row = -1;
      if (::PtInRect(&hr.tab0, pt)) {
        new_btn = 1;
      } else if (::PtInRect(&hr.tab1, pt)) {
        new_btn = 2;
      } else if (mgr.active_tab == 0 && ::PtInRect(&hr.restore_all, pt)) {
        new_btn = 3;
      } else if (mgr.active_tab == 0 && ::PtInRect(&hr.clear_btn, pt)) {
        new_btn = 4;
      } else if (::PtInRect(&hr.close_btn, pt)) {
        new_btn = 5;
      } else if (::PtInRect(&hr.full_history, pt)) {
        new_btn = 7;
      } else if (pt.y >= m.list_top && pt.y < m.list_bottom) {
        const int idx = (pt.y - m.list_top + mgr.scroll_offset_px) / m.item_h;
        if (idx >= 0 && idx < static_cast<int>(mgr.visible_items.size())) {
          new_row = idx;
          if (mgr.active_tab == 0) {
            const int row_y = m.list_top + idx * m.item_h - mgr.scroll_offset_px;
            const RECT del_rc = ComputeRowDeleteRect(row_y, m.item_h);
            if (::PtInRect(&del_rc, pt)) {
              new_btn = 6;
            }
          }
        }
      }
      if (new_btn != mgr.hover_btn || new_row != mgr.hover_index) {
        mgr.hover_btn = new_btn;
        mgr.hover_index = new_row;
        ::InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      mgr.hover_btn = 0;
      mgr.hover_index = -1;
      ::InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    case WM_LBUTTONUP: {
      const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      const auto m = ComputeMetrics();
      const auto hr = ComputeHeaderRects();
      if (::PtInRect(&hr.tab0, pt)) {
        mgr.active_tab = 0;
        mgr.selected_index = 0;
        mgr.scroll_offset_px = 0;
        RebuildVisibleList();
        ::InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (::PtInRect(&hr.tab1, pt)) {
        mgr.active_tab = 1;
        mgr.selected_index = 0;
        mgr.scroll_offset_px = 0;
        RebuildVisibleList();
        ::InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (mgr.active_tab == 0 && ::PtInRect(&hr.restore_all, pt)) {
        RestoreBatchClosedItems();
        return 0;
      }
      if (mgr.active_tab == 0 && ::PtInRect(&hr.clear_btn, pt)) {
        ClearAllClosedItems();
        return 0;
      }
      if (::PtInRect(&hr.close_btn, pt)) {
        ClosePopup();
        return 0;
      }
      if (::PtInRect(&hr.full_history, pt)) {
        HWND root = mgr.owner_chrome;
        ClosePopup();
        if (root && ::IsWindow(root)) {
          OpenInNewTab(root, L"chrome://history/", /*background=*/false);
        }
        return 0;
      }
      if (pt.y >= m.list_top && pt.y < m.list_bottom) {
        const int idx = (pt.y - m.list_top + mgr.scroll_offset_px) / m.item_h;
        if (idx >= 0 && idx < static_cast<int>(mgr.visible_items.size())) {
          if (mgr.active_tab == 0) {
            const int row_y = m.list_top + idx * m.item_h - mgr.scroll_offset_px;
            const RECT del_rc = ComputeRowDeleteRect(row_y, m.item_h);
            if (::PtInRect(&del_rc, pt)) {
              DeleteClosedItemAt(idx);
              return 0;
            }
          }
          ReopenItemAt(idx, (IsKeyPressed(VK_SHIFT) || IsKeyPressed(VK_CONTROL)));
        }
      }
      return 0;
    }
    case WM_TIMER: {
      if (wParam == kBatchRestoreTimerId) {
        if (mgr.batch_restore_urls.empty() || !mgr.owner_chrome ||
            !::IsWindow(mgr.owner_chrome)) {
          ::KillTimer(hwnd, kBatchRestoreTimerId);
          mgr.batch_restore_urls.clear();
          ClosePopup();
          return 0;
        }
        std::wstring next = std::move(mgr.batch_restore_urls.front());
        mgr.batch_restore_urls.erase(mgr.batch_restore_urls.begin());
        OpenInNewTab(mgr.owner_chrome, std::move(next), /*background=*/true);
        if (mgr.batch_restore_urls.empty()) {
          ::KillTimer(hwnd, kBatchRestoreTimerId);
          ClosePopup();
        }
        return 0;
      }
      break;
    }
    case WM_ACTIVATE:
      if (LOWORD(wParam) == WA_INACTIVE) {
        ClosePopup();
      }
      return 0;
    case kMsgFaviconsReady:
      ::InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    case kMsgHistoryLoaded:
      if (mgr.active_tab == 1) {
        RebuildVisibleList();
        ::InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
  }
  return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

void OpenRecycleBinPopup(HWND chrome_root) {
  auto& mgr = GetMgr();
  if (IsRecycleBinPopupOpen()) {
    ClosePopup();
    return;
  }
  if (!chrome_root || !::IsWindow(chrome_root)) {
    return;
  }

  LoadClosedItemsIfNeeded();
  MergeSnssIntoClosedItems();

  if (!mgr.popup_registered) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = PopupWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kPopupClassName;
    ::RegisterClassExW(&wc);
    mgr.popup_registered = true;
  }

  mgr.owner_chrome = chrome_root;
  mgr.dpi = GetDpiSafe(chrome_root);
  mgr.win_w = ScalePx(config.GetRecycleBinWidth(), mgr.dpi);
  mgr.win_h = ScalePx(config.GetRecycleBinMaxHeight(), mgr.dpi);
  mgr.active_tab = 0;
  mgr.filter_text.clear();
  mgr.selected_index = 0;
  mgr.hover_index = -1;
  mgr.hover_btn = 0;
  mgr.scroll_offset_px = 0;

  RECT owner_rc{};
  ::GetWindowRect(chrome_root, &owner_rc);
  RECT dwm_rc{};
  if (SUCCEEDED(::DwmGetWindowAttribute(chrome_root,
                                        DWMWA_EXTENDED_FRAME_BOUNDS, &dwm_rc,
                                        sizeof(dwm_rc))) &&
      !::IsRectEmpty(&dwm_rc)) {
    owner_rc = dwm_rc;
  }

  HMONITOR mon = ::MonitorFromWindow(chrome_root, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi{sizeof(mi)};
  ::GetMonitorInfoW(mon, &mi);
  const RECT work = mi.rcWork;

  mgr.win_w = std::min<int>(mgr.win_w, work.right - work.left - 24);
  mgr.win_h = std::min<int>(mgr.win_h, work.bottom - work.top - 24);

  const int x = std::clamp<int>(
      (owner_rc.left + owner_rc.right - mgr.win_w) / 2, work.left + 8,
      std::max<int>(work.left + 8, work.right - mgr.win_w - 8));
  const int y = std::clamp<int>(
      owner_rc.top + ScalePx(68, mgr.dpi), work.top + 8,
      std::max<int>(work.top + 8, work.bottom - mgr.win_h - 8));

  mgr.popup_hwnd = ::CreateWindowExW(
      WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kPopupClassName, nullptr, WS_POPUP, x,
      y, mgr.win_w, mgr.win_h, chrome_root, nullptr, hInstance, nullptr);
  if (!mgr.popup_hwnd) {
    return;
  }
  ApplyDwmRoundCorners(mgr.popup_hwnd);

  const auto m = ComputeMetrics();
  const int edit_x = m.pad_x + ScalePx(10, mgr.dpi);
  const int edit_y = m.header_h + ScalePx(10, mgr.dpi);
  const int edit_w = std::max(80, mgr.win_w - m.pad_x * 2 - ScalePx(20, mgr.dpi));
  const int edit_h = ScalePx(20, mgr.dpi);

  mgr.search_edit = ::CreateWindowExW(
      0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, edit_x, edit_y,
      edit_w, edit_h, mgr.popup_hwnd,
      reinterpret_cast<HMENU>(static_cast<INT_PTR>(kEditSearchId)), hInstance,
      nullptr);
  if (mgr.search_edit) {
    ::SendMessageW(
        mgr.search_edit, EM_SETCUEBANNER, TRUE,
        reinterpret_cast<LPARAM>(
            L"\u641c\u7d22\u5df2\u5173\u95ed\u7f51\u9875\u6216\u6d4f\u89c8\u5386\u53f2..."));
    ::SetWindowSubclass(mgr.search_edit, SearchEditSubclassProc, 1, 0);
  }

  RebuildVisibleList();
  BookmarkModel::Instance().RequestFaviconsAsync(mgr.popup_hwnd,
                                                 kMsgFaviconsReady);

  // Load browsing history asynchronously so switching to History tab is instant.
  HWND notify_hwnd = mgr.popup_hwnd;
  const std::wstring profile_dir = BookmarkModel::Instance().GetProfileDir();
  std::thread([notify_hwnd, profile_dir]() {
    auto hist = LoadHistoryFromSqlite(profile_dir, 200);
    {
      auto& m2 = GetMgr();
      std::lock_guard lock(m2.data_mutex);
      m2.history_items = std::move(hist);
    }
    if (notify_hwnd && ::IsWindow(notify_hwnd)) {
      ::PostMessageW(notify_hwnd, kMsgHistoryLoaded, 0, 0);
    }
  }).detach();

  ::ShowWindow(mgr.popup_hwnd, SW_SHOW);
  ::SetForegroundWindow(mgr.popup_hwnd);
  if (mgr.search_edit) {
    ::SetFocus(mgr.search_edit);
  }
}

void ReloadHotkeyParsed() {
  auto& mgr = GetMgr();
  const std::wstring hk = config.GetRecycleBinHotkey();
  if (!hk.empty()) {
    const UINT parsed = ParseHotkeys(hk, /*no_repeat=*/false);
    mgr.hotkey_mods = LOWORD(parsed);
    mgr.hotkey_vk = HIWORD(parsed);
  } else {
    mgr.hotkey_mods = 0;
    mgr.hotkey_vk = 0;
  }
}

bool MatchesHotkey(UINT vk, UINT mods, WPARAM wParam) {
  if (vk == 0 || wParam != vk) {
    return false;
  }
  const bool shift_ok = !(mods & MOD_SHIFT) || IsKeyPressed(VK_SHIFT);
  const bool ctrl_ok = !(mods & MOD_CONTROL) || IsKeyPressed(VK_CONTROL);
  const bool alt_ok = !(mods & MOD_ALT) || IsKeyPressed(VK_MENU);
  const bool no_extra_shift = (mods & MOD_SHIFT) || !IsKeyPressed(VK_SHIFT);
  const bool no_extra_ctrl = (mods & MOD_CONTROL) || !IsKeyPressed(VK_CONTROL);
  const bool no_extra_alt = (mods & MOD_ALT) || !IsKeyPressed(VK_MENU);
  return shift_ok && ctrl_ok && alt_ok && no_extra_shift && no_extra_ctrl &&
         no_extra_alt;
}

bool RecycleBinMouseHandler(WPARAM wParam, LPARAM lParam) {
  if (!config.IsRecycleBinEnabled()) {
    return false;
  }
  const auto* pmouse = reinterpret_cast<const MOUSEHOOKSTRUCT*>(lParam);
  if (!pmouse) {
    return false;
  }

  // Capture tab title before double-click / middle-click / right-click closes it.
  if (wParam == WM_LBUTTONDBLCLK || wParam == WM_MBUTTONUP ||
      wParam == WM_RBUTTONUP || wParam == WM_LBUTTONUP) {
    HWND root = GetChromeRootWindowAt(pmouse->pt);
    if (!root) {
      return false;
    }
    if (IsOnTabBar(pmouse->pt)) {
      if (const auto hit =
              FindTabHitResult(pmouse->pt, /*need_count=*/false,
                               /*need_close_button=*/(wParam == WM_LBUTTONUP))) {
        const bool closing =
            (wParam == WM_LBUTTONDBLCLK && config.IsDoubleClickClose()) ||
            (wParam == WM_RBUTTONUP && config.IsRightClickClose() &&
             !IsKeyPressed(VK_SHIFT)) ||
            (wParam == WM_MBUTTONUP) ||
            (wParam == WM_LBUTTONUP && hit->on_close_button);
        if (closing && hit->tab) {
          BSTR name = nullptr;
          if (SUCCEEDED(hit->tab->get_CurrentName(&name)) && name) {
            const std::wstring tab_title(name, ::SysStringLen(name));
            ::SysFreeString(name);
            // If it's the active tab, grab its URL too.
            std::wstring url;
            if (auto sel = FindSelectedTab(root)) {
              BSTR sel_name = nullptr;
              if (SUCCEEDED(sel->get_CurrentName(&sel_name)) && sel_name) {
                const std::wstring sel_t(sel_name, ::SysStringLen(sel_name));
                ::SysFreeString(sel_name);
                if (sel_t == tab_title) {
                  if (auto omni = GetOmniboxText(root)) {
                    url = NormalizeOmniboxUrl(*omni);
                  }
                }
              }
            }
            RecordClosedTabInternal(tab_title, url);
          }
        }
      }
    }
  }
  return false;
}

bool RecycleBinKeyboardHandler(WPARAM wParam, LPARAM lParam) {
  if (lParam & 0x80000000) {
    return false;
  }
  if (!config.IsRecycleBinEnabled()) {
    return false;
  }
  auto& mgr = GetMgr();

  if (MatchesHotkey(mgr.hotkey_vk, mgr.hotkey_mods, wParam)) {
    HWND fg = ::GetForegroundWindow();
    if (IsRecycleBinPopupOpen()) {
      ClosePopup();
      return true;
    }
    HWND root = fg ? ::GetAncestor(fg, GA_ROOT) : nullptr;
    if (root && IsChromeWindow(root)) {
      OpenRecycleBinPopup(root);
      return true;
    }
  }

  // Record active tab right before Ctrl+W or Ctrl+F4 closes it.
  const bool ctrl = IsKeyPressed(VK_CONTROL);
  const bool alt = IsKeyPressed(VK_MENU);
  const bool shift = IsKeyPressed(VK_SHIFT);
  if (ctrl && !alt && !shift && (wParam == 'W' || wParam == VK_F4)) {
    HWND fg = ::GetForegroundWindow();
    HWND root = fg ? ::GetAncestor(fg, GA_ROOT) : nullptr;
    if (root && IsChromeWindow(root)) {
      RecordActiveTabBeforeClose(root);
    }
  }
  return false;
}

LRESULT CALLBACK CoordinatorWndProc(HWND hwnd,
                                    UINT msg,
                                    WPARAM wParam,
                                    LPARAM lParam) {
  switch (msg) {
    case WM_TIMER:
      if (wParam == kSnapshotTimerId) {
        if (config.IsRecycleBinEnabled()) {
          HWND fg = ::GetForegroundWindow();
          HWND root = fg ? ::GetAncestor(fg, GA_ROOT) : nullptr;
          if (root && IsChromeWindow(root)) {
            CaptureSnapshotForWindow(root, /*read_omnibox=*/true);
          }
        }
        return 0;
      }
      break;
    case kMsgRefreshConfig:
      ReloadHotkeyParsed();
      return 0;
  }
  return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

void RecycleBin() {
  auto& mgr = GetMgr();
  if (!mgr.coord_registered) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = CoordinatorWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kCoordinatorClassName;
    ::RegisterClassExW(&wc);
    mgr.coord_registered = true;
  }

  if (!mgr.coordinator_hwnd) {
    mgr.coordinator_hwnd = ::CreateWindowExW(
        0, kCoordinatorClassName, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE,
        nullptr, hInstance, nullptr);
    if (mgr.coordinator_hwnd) {
      ::SetTimer(mgr.coordinator_hwnd, kSnapshotTimerId, kSnapshotIntervalMs,
                 nullptr);
    }
  }

  ReloadHotkeyParsed();
  RegisterMouseHandler(RecycleBinMouseHandler, HandlerPriority::kHigh);
  RegisterKeyboardHandler(RecycleBinKeyboardHandler, HandlerPriority::kHigh);
}

void RefreshRecycleBin() {
  HWND coord = GetMgr().coordinator_hwnd;
  if (coord && ::IsWindow(coord)) {
    ::PostMessageW(coord, kMsgRefreshConfig, 0, 0);
  }
}

bool IsRecycleBinPopupOpen() {
  HWND hwnd = GetMgr().popup_hwnd;
  return hwnd && ::IsWindow(hwnd) && ::IsWindowVisible(hwnd);
}

void RecordClosedTab(HWND chrome_root,
                     const std::wstring& title,
                     const std::wstring& url) {
  if (!config.IsRecycleBinEnabled()) {
    return;
  }
  if (!title.empty() || !url.empty()) {
    RecordClosedTabInternal(title, url);
  } else if (chrome_root) {
    RecordActiveTabBeforeClose(chrome_root);
  }
}
