#include "topbar_autohide.h"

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
#include <cmath>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "bookmark_button.h"
#include "bookmark_popup.h"
#include "config.h"
#include "inputhook.h"
#include "recycle_bin.h"
#include "uia.h"
#include "utils.h"

namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kCoordinatorClassName[] = L"ChromePlusTopBarCoordinator";
constexpr wchar_t kToastClassName[] = L"ChromePlusTopBarToast";
constexpr UINT_PTR kTimerId = 0x54424148;       // 'TBAH'
constexpr UINT_PTR kToastTimerId = 0x54425453;  // 'TBTS'
constexpr UINT kIdleIntervalMs = 100;
constexpr UINT kFastIntervalMs = 15;
constexpr UINT kToastTickMs = 30;
constexpr ULONGLONG kToastHoldMs = 1350;
constexpr ULONGLONG kToastFadeMs = 280;
constexpr UINT kMsgRefresh = WM_APP + 0x51;
constexpr UINT kMsgMousePing = WM_APP + 0x52;
constexpr UINT kMsgWheelUpCheck = WM_APP + 0x53;
constexpr UINT kMsgPageExpand = WM_APP + 0x54;
constexpr UINT kMsgLinkClickStart = WM_APP + 0x55;
constexpr UINT kMsgSuppressPageExpand = WM_APP + 0x56;
constexpr UINT_PTR kSubclassId = 0x54425343;  // 'TBSC'
constexpr UINT kDefaultDpi = 96;
constexpr ULONGLONG kMetricsRefreshMs = 600;
constexpr ULONGLONG kWindowWarmupMs = 400;
constexpr ULONGLONG kTitleInputWindowMs = 15000;

constexpr UINT kCmdBack = 33000;
constexpr UINT kCmdForward = 33001;
constexpr UINT kCmdReload = 33002;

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

bool GetFrameRect(HWND hwnd, RECT* out_win_rc, RECT* out_frame_rc) {
  if (!::GetWindowRect(hwnd, out_win_rc) || ::IsRectEmpty(out_win_rc)) {
    return false;
  }
  *out_frame_rc = *out_win_rc;
  RECT dwm_rc{};
  if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                        &dwm_rc, sizeof(dwm_rc))) &&
      !::IsRectEmpty(&dwm_rc)) {
    *out_frame_rc = dwm_rc;
  }
  return true;
}

bool GetClientScreenRect(HWND hwnd, RECT* out_client_screen_rc) {
  RECT rc{};
  if (!::GetClientRect(hwnd, &rc) || ::IsRectEmpty(&rc)) {
    return false;
  }
  POINT tl{rc.left, rc.top};
  POINT br{rc.right, rc.bottom};
  if (!::ClientToScreen(hwnd, &tl) || !::ClientToScreen(hwnd, &br)) {
    return false;
  }
  *out_client_screen_rc = RECT{tl.x, tl.y, br.x, br.y};
  return !::IsRectEmpty(out_client_screen_rc);
}

bool HasUpperMonitor(const RECT& work_rc) {
  const LONG mid_x = (work_rc.left + work_rc.right) / 2;
  return ::MonitorFromPoint(POINT{mid_x, work_rc.top - 10},
                            MONITOR_DEFAULTTONULL) != nullptr;
}

bool GetMonitorWorkRect(HWND hwnd, RECT* out_work_rc) {
  HMONITOR mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  if (!mon) {
    return false;
  }
  MONITORINFO mi{sizeof(mi)};
  if (!::GetMonitorInfoW(mon, &mi)) {
    return false;
  }
  *out_work_rc = mi.rcWork;
  return true;
}

struct WindowState {
  HWND hwnd = nullptr;
  bool subclassed = false;
  bool in_our_set_pos = false;
  bool user_sizing_moving = false;

  bool is_zoomed = false;
  bool is_shift_mode = false;
  bool paused_fullscreen = false;
  bool has_applied_shift = false;
  bool has_applied_rgn = false;
  RECT last_rgn_rc{};

  RECT base_win_rc{};
  RECT base_frame_rc{};
  RECT base_work_rc{};
  RECT applied_win_rc{};
  int pending_x = 0;
  int pending_y = 0;
  int pending_w = 0;
  int pending_h = 0;
  UINT dpi = kDefaultDpi;

  int visible_top_h = 0;
  int max_hide_px = 0;
  int current_hide_px = 0;

  double progress = 1.0;        // 0.0 = collapsed, 1.0 = expanded
  double start_progress = 1.0;
  bool target_expanded = true;
  bool animating = false;
  ULONGLONG anim_start_tick = 0;

  ULONGLONG created_tick = 0;
  ULONGLONG hover_enter_tick = 0;
  ULONGLONG leave_tick = 0;
  ULONGLONG force_expand_until = 0;
  bool action_expand_active = false;
  ULONGLONG last_metrics_tick = 0;
  ULONGLONG last_user_input_tick = 0;
  int wheel_up_accum = 0;
  ULONGLONG last_at_top_wheel_tick = 0;
  int at_top_wheel_streak = 0;
  bool has_initial_title = false;
  std::wstring last_title;
  bool has_initial_page_url = false;
  std::wstring last_page_url;
  int last_tab_count = 0;
  ULONGLONG suppress_page_expand_until = 0;
  ULONGLONG link_check_until = 0;
  ULONGLONG next_link_check_tick = 0;
  int link_check_base_tabs = 0;
  bool dragging_in_topbar = false;
};

struct TopBarManager {
  HWND coordinator_hwnd = nullptr;
  HWND toast_hwnd = nullptr;
  HWINEVENTHOOK win_event_hook = nullptr;
  std::unordered_map<HWND, std::unique_ptr<WindowState>> states;
  UINT current_timer_ms = 0;
  bool class_registered = false;
  bool toast_class_registered = false;
  bool runtime_enabled = true;
  bool last_config_auto_hide = true;
  bool last_effective_enabled = true;
  bool initialized_effective = false;
  UINT toggle_vk = 0;
  UINT toggle_mods = 0;

  ComPtr<ID2D1Factory> d2d_factory;
  ComPtr<IDWriteFactory> dwrite_factory;
  bool toast_enabled_state = true;
  std::wstring toast_text;
  ULONGLONG toast_start_tick = 0;
  UINT toast_dpi = kDefaultDpi;
  int toast_w = 0;
  int toast_h = 0;
};

TopBarManager& GetMgr() {
  static TopBarManager mgr;
  return mgr;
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

void PaintToastWindow(BYTE alpha) {
  auto& mgr = GetMgr();
  if (!mgr.toast_hwnd || mgr.toast_w <= 0 || mgr.toast_h <= 0) {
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

  const int w = mgr.toast_w;
  const int h = mgr.toast_h;
  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = w;
  bmi.bmiHeader.biHeight = -h;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;

  void* bits = nullptr;
  HDC screen_dc = ::GetDC(nullptr);
  HDC mem_dc = ::CreateCompatibleDC(screen_dc);
  HBITMAP dib =
      ::CreateDIBSection(screen_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!mem_dc || !dib) {
    if (dib) ::DeleteObject(dib);
    if (mem_dc) ::DeleteDC(mem_dc);
    ::ReleaseDC(nullptr, screen_dc);
    return;
  }
  HGDIOBJ old_bmp = ::SelectObject(mem_dc, dib);

  const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
      D2D1_RENDER_TARGET_TYPE_DEFAULT,
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                        D2D1_ALPHA_MODE_PREMULTIPLIED),
      96.0f, 96.0f);
  ComPtr<ID2D1DCRenderTarget> rt;
  if (SUCCEEDED(mgr.d2d_factory->CreateDCRenderTarget(&props, &rt))) {
    RECT rc{0, 0, w, h};
    if (SUCCEEDED(rt->BindDC(mem_dc, &rc))) {
      rt->BeginDraw();
      rt->Clear(D2D1::ColorF(0, 0, 0, 0));

      const bool dark = IsSystemDarkTheme();
      const float r = static_cast<float>(h) * 0.5f;
      const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(
          D2D1::RectF(1.0f, 1.0f, static_cast<float>(w) - 1.0f,
                      static_cast<float>(h) - 1.0f),
          r - 1.0f, r - 1.0f);

      ComPtr<ID2D1SolidColorBrush> bg_brush;
      ComPtr<ID2D1SolidColorBrush> border_brush;
      ComPtr<ID2D1SolidColorBrush> dot_brush;
      ComPtr<ID2D1SolidColorBrush> text_brush;

      rt->CreateSolidColorBrush(
          dark ? D2D1::ColorF(0.14f, 0.15f, 0.17f, 0.94f)
               : D2D1::ColorF(0.98f, 0.98f, 0.99f, 0.96f),
          &bg_brush);
      rt->CreateSolidColorBrush(
          dark ? D2D1::ColorF(0.32f, 0.34f, 0.38f, 0.90f)
               : D2D1::ColorF(0.78f, 0.80f, 0.84f, 0.95f),
          &border_brush);
      rt->CreateSolidColorBrush(
          mgr.toast_enabled_state
              ? D2D1::ColorF(0.20f, 0.66f, 0.33f, 1.0f)
              : D2D1::ColorF(0.56f, 0.58f, 0.62f, 1.0f),
          &dot_brush);
      rt->CreateSolidColorBrush(
          dark ? D2D1::ColorF(0.93f, 0.94f, 0.96f, 1.0f)
               : D2D1::ColorF(0.13f, 0.14f, 0.16f, 1.0f),
          &text_brush);

      if (bg_brush) rt->FillRoundedRectangle(pill, bg_brush.Get());
      if (border_brush) rt->DrawRoundedRectangle(pill, border_brush.Get(), 1.0f);

      const float pad_x = static_cast<float>(ScalePx(14, mgr.toast_dpi));
      const float dot_r = static_cast<float>(ScalePx(5, mgr.toast_dpi));
      const float cy = static_cast<float>(h) * 0.5f;
      if (dot_brush) {
        rt->FillEllipse(
            D2D1::Ellipse(D2D1::Point2F(pad_x + dot_r, cy), dot_r, dot_r),
            dot_brush.Get());
      }

      ComPtr<IDWriteTextFormat> fmt;
      const float font_px = static_cast<float>(ScalePx(14, mgr.toast_dpi));
      if (SUCCEEDED(mgr.dwrite_factory->CreateTextFormat(
              L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, font_px,
              L"", &fmt))) {
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        const float text_left =
            pad_x + dot_r * 2.0f + static_cast<float>(ScalePx(8, mgr.toast_dpi));
        const D2D1_RECT_F text_rc =
            D2D1::RectF(text_left, 0.0f, static_cast<float>(w) - pad_x,
                        static_cast<float>(h));
        if (text_brush) {
          rt->DrawTextW(mgr.toast_text.c_str(),
                        static_cast<UINT32>(mgr.toast_text.size()), fmt.Get(),
                        text_rc, text_brush.Get());
        }
      }

      rt->EndDraw();
    }
  }

  POINT src_pt{0, 0};
  SIZE wnd_sz{w, h};
  BLENDFUNCTION blend{AC_SRC_OVER, 0, alpha, AC_SRC_ALPHA};
  ::UpdateLayeredWindow(mgr.toast_hwnd, screen_dc, nullptr, &wnd_sz, mem_dc,
                        &src_pt, 0, &blend, ULW_ALPHA);

  ::SelectObject(mem_dc, old_bmp);
  ::DeleteObject(dib);
  ::DeleteDC(mem_dc);
  ::ReleaseDC(nullptr, screen_dc);
}

void ShowTopBarToggleToast(bool enabled) {
  if (!config.IsTopBarShowToast()) {
    return;
  }
  auto& mgr = GetMgr();
  if (!mgr.toast_class_registered) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = hInstance;
    wc.lpszClassName = kToastClassName;
    ::RegisterClassExW(&wc);
    mgr.toast_class_registered = true;
  }
  if (!mgr.toast_hwnd) {
    mgr.toast_hwnd = ::CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE |
            WS_EX_TRANSPARENT | WS_EX_TOPMOST,
        kToastClassName, nullptr, WS_POPUP, 0, 0, 10, 10, nullptr, nullptr,
        hInstance, nullptr);
  }
  if (!mgr.toast_hwnd || !mgr.coordinator_hwnd) {
    return;
  }

  HWND fg = ::GetForegroundWindow();
  HWND root = fg ? ::GetAncestor(fg, GA_ROOT) : nullptr;
  if (!root || !IsChromeWindow(root)) {
    if (!mgr.states.empty()) {
      root = mgr.states.begin()->first;
    }
  }

  RECT anchor_rc{};
  if (root && ::IsWindow(root)) {
    mgr.toast_dpi = GetDpiSafe(root);
    RECT dummy{};
    GetFrameRect(root, &dummy, &anchor_rc);
  } else {
    mgr.toast_dpi = kDefaultDpi;
    ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &anchor_rc, 0);
  }

  mgr.toast_enabled_state = enabled;
  mgr.toast_text =
      enabled ? L"\u9876\u680f\u81ea\u52a8\u6298\u53e0\uff1a\u5df2\u5f00\u542f"
              : L"\u9876\u680f\u81ea\u52a8\u6298\u53e0\uff1a\u5df2\u5173\u95ed";
  mgr.toast_w = ScalePx(240, mgr.toast_dpi);
  mgr.toast_h = ScalePx(44, mgr.toast_dpi);
  mgr.toast_start_tick = ::GetTickCount64();

  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  HMONITOR mon = ::MonitorFromRect(&anchor_rc, MONITOR_DEFAULTTONEAREST);
  RECT screen_rc = anchor_rc;
  if (mon && ::GetMonitorInfoW(mon, &mi)) {
    screen_rc = mi.rcMonitor;
  }
  const int x = (screen_rc.left + screen_rc.right - mgr.toast_w) / 2;
  const int y = (screen_rc.top + screen_rc.bottom - mgr.toast_h) / 2;

  ::SetWindowPos(mgr.toast_hwnd, HWND_TOPMOST, x, y, mgr.toast_w, mgr.toast_h,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
  PaintToastWindow(255);
  ::SetTimer(mgr.coordinator_hwnd, kToastTimerId, kToastTickMs, nullptr);
}

void UpdateTimerInterval(UINT interval_ms) {
  auto& mgr = GetMgr();
  if (!mgr.coordinator_hwnd || mgr.current_timer_ms == interval_ms) {
    return;
  }
  ::SetTimer(mgr.coordinator_hwnd, kTimerId, interval_ms, nullptr);
  mgr.current_timer_ms = interval_ms;
}

void ClearWindowRegion(WindowState* st) {
  if (st->has_applied_rgn && st->hwnd && ::IsWindow(st->hwnd)) {
    ::SetWindowRgn(st->hwnd, nullptr, TRUE);
  }
  st->has_applied_rgn = false;
  st->last_rgn_rc = RECT{};
}

void ApplyWindowRegion(WindowState* st, int left, int top, int right,
                       int bottom) {
  if (right <= left || bottom <= top) {
    return;
  }
  if (st->has_applied_rgn && st->last_rgn_rc.left == left &&
      st->last_rgn_rc.top == top && st->last_rgn_rc.right == right &&
      st->last_rgn_rc.bottom == bottom) {
    return;
  }
  HRGN rgn = ::CreateRectRgn(left, top, right, bottom);
  if (rgn) {
    if (::SetWindowRgn(st->hwnd, rgn, TRUE) != 0) {
      st->has_applied_rgn = true;
      st->last_rgn_rc = RECT{left, top, right, bottom};
    } else {
      ::DeleteObject(rgn);
    }
  }
}

void SetChromeWindowPos(WindowState* st, int x, int y, int w, int h) {
  st->pending_x = x;
  st->pending_y = y;
  st->pending_w = w;
  st->pending_h = h;
  st->in_our_set_pos = true;
  ::SetWindowPos(st->hwnd, nullptr, x, y, w, h,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  st->in_our_set_pos = false;
  ::GetWindowRect(st->hwnd, &st->applied_win_rc);
}

void RestoreWindowImmediate(WindowState* st) {
  if (!st || !st->hwnd || !::IsWindow(st->hwnd)) {
    return;
  }
  const bool was_hidden = st->current_hide_px > 0;
  ClearWindowRegion(st);
  if (st->has_applied_shift) {
    const int w = st->base_win_rc.right - st->base_win_rc.left;
    const int h = st->base_win_rc.bottom - st->base_win_rc.top;
    SetChromeWindowPos(st, st->base_win_rc.left, st->base_win_rc.top, w, h);
    st->has_applied_shift = false;
  }
  st->current_hide_px = 0;
  st->progress = 1.0;
  st->start_progress = 1.0;
  st->target_expanded = true;
  st->animating = false;
  st->hover_enter_tick = 0;
  st->leave_tick = 0;
  if (was_hidden) {
    RefreshBookmarkButtons();
  }
}

LRESULT CALLBACK TopBarSubclassProc(HWND hwnd,
                                    UINT msg,
                                    WPARAM wParam,
                                    LPARAM lParam,
                                    UINT_PTR uIdSubclass,
                                    DWORD_PTR) {
  auto& mgr = GetMgr();
  auto it = mgr.states.find(hwnd);
  WindowState* st = (it != mgr.states.end()) ? it->second.get() : nullptr;

  switch (msg) {
    case WM_GETMINMAXINFO: {
      LRESULT res = ::DefSubclassProc(hwnd, msg, wParam, lParam);
      if (st && st->is_shift_mode && st->max_hide_px > 0) {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        const int base_w = st->base_win_rc.right - st->base_win_rc.left;
        const int base_h = st->base_win_rc.bottom - st->base_win_rc.top;
        mmi->ptMaxTrackSize.x =
            std::max<LONG>(mmi->ptMaxTrackSize.x, base_w + 64);
        mmi->ptMaxTrackSize.y =
            std::max<LONG>(mmi->ptMaxTrackSize.y, base_h + st->max_hide_px + 64);
        mmi->ptMaxSize.y =
            std::max<LONG>(mmi->ptMaxSize.y, base_h + st->max_hide_px + 64);
      }
      return res;
    }
    case WM_WINDOWPOSCHANGING: {
      LRESULT res = ::DefSubclassProc(hwnd, msg, wParam, lParam);
      if (st && st->in_our_set_pos) {
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        if (!(wp->flags & SWP_NOMOVE)) {
          wp->x = st->pending_x;
          wp->y = st->pending_y;
        }
        if (!(wp->flags & SWP_NOSIZE)) {
          wp->cx = st->pending_w;
          wp->cy = st->pending_h;
        }
      }
      return res;
    }
    case WM_SYSCOMMAND: {
      const UINT raw_id = static_cast<UINT>(wParam);
      const UINT cmd = raw_id & 0xFFF0;
      if (st && (cmd == SC_RESTORE || cmd == SC_MINIMIZE ||
                 cmd == SC_MAXIMIZE || cmd == SC_MOVE || cmd == SC_SIZE ||
                 cmd == SC_CLOSE)) {
        RestoreWindowImmediate(st);
      } else if (st && mgr.runtime_enabled) {
        const ULONGLONG now = ::GetTickCount64();
        const bool is_tab_cmd =
            (raw_id == IDC_NEW_TAB || raw_id == IDC_CLOSE_TAB ||
             raw_id == IDC_SELECT_NEXT_TAB ||
             raw_id == IDC_SELECT_PREVIOUS_TAB);
        const bool is_back_fwd_reload_cmd =
            (raw_id == kCmdBack || raw_id == kCmdForward ||
             raw_id == kCmdReload);
        const bool is_shortcut_cmd = (raw_id == IDC_FOCUS_LOCATION);
        if (is_back_fwd_reload_cmd ||
            (is_tab_cmd && !config.IsTopBarExpandOnTabSwitch())) {
          st->suppress_page_expand_until =
              std::max(st->suppress_page_expand_until, now + 2500);
          st->link_check_until = 0;
        }
        if ((is_tab_cmd && config.IsTopBarExpandOnTabSwitch()) ||
            (is_shortcut_cmd && config.IsTopBarExpandOnShortcut())) {
          st->last_user_input_tick = now;
          const ULONGLONG hold_ms =
              static_cast<ULONGLONG>(config.GetTopBarActionExpandMs());
          if (hold_ms > 0) {
            st->force_expand_until =
                std::max(st->force_expand_until, now + hold_ms);
            st->action_expand_active = true;
            if (mgr.coordinator_hwnd) {
              ::PostMessageW(mgr.coordinator_hwnd, kMsgMousePing, 0, 0);
            }
          }
        }
      }
      break;
    }
    case WM_ENTERSIZEMOVE:
      if (st) {
        st->user_sizing_moving = true;
        RestoreWindowImmediate(st);
      }
      break;
    case WM_EXITSIZEMOVE:
      if (st) {
        st->user_sizing_moving = false;
        st->last_metrics_tick = 0;
      }
      break;
    case WM_NCDESTROY: {
      ::RemoveWindowSubclass(hwnd, TopBarSubclassProc, uIdSubclass);
      if (st) {
        st->subclassed = false;
      }
      mgr.states.erase(hwnd);
      break;
    }
  }
  return ::DefSubclassProc(hwnd, msg, wParam, lParam);
}

void EnsureSubclassed(WindowState* st) {
  if (!st || st->subclassed || !st->hwnd || !::IsWindow(st->hwnd)) {
    return;
  }
  if (::SetWindowSubclass(st->hwnd, TopBarSubclassProc, kSubclassId, 0)) {
    st->subclassed = true;
  }
}

void RemoveSubclass(WindowState* st) {
  if (!st || !st->subclassed || !st->hwnd) {
    return;
  }
  ::RemoveWindowSubclass(st->hwnd, TopBarSubclassProc, kSubclassId);
  st->subclassed = false;
}

bool IsEligibleChromeRoot(HWND hwnd) {
  if (!hwnd || !::IsWindow(hwnd) || !::IsWindowVisible(hwnd) ||
      ::IsIconic(hwnd)) {
    return false;
  }
  if (!IsChromeWindow(hwnd)) {
    return false;
  }
  if (IsNativeBookmarkPopupWindow(hwnd)) {
    return false;
  }
  if (::GetWindow(hwnd, GW_OWNER) != nullptr) {
    return false;
  }
  const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if (ex_style & WS_EX_TOOLWINDOW) {
    return false;
  }
  return true;
}

struct PopupCheckCtx {
  HWND chrome_root;
  DWORD pid;
  POINT cursor_pt;
  int topbar_bottom;
  bool found;
};

BOOL CALLBACK EnumOwnedPopupProc(HWND hwnd, LPARAM lParam) {
  auto* ctx = reinterpret_cast<PopupCheckCtx*>(lParam);
  if (hwnd == ctx->chrome_root || !::IsWindowVisible(hwnd)) {
    return TRUE;
  }
  DWORD pid = 0;
  ::GetWindowThreadProcessId(hwnd, &pid);
  if (pid != ctx->pid) {
    return TRUE;
  }
  if (::GetWindow(hwnd, GW_OWNER) != ctx->chrome_root) {
    return TRUE;
  }

  const LONG_PTR ex_style = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
  if (ex_style & WS_EX_TRANSPARENT) {
    return TRUE;
  }

  wchar_t cls[64]{};
  const int cls_len = ::GetClassNameW(hwnd, cls, 64);
  const std::wstring_view cls_view(cls, cls_len > 0 ? cls_len : 0);
  if (cls_view == L"ChromePlusBookmarkButton" ||
      cls_view == L"ChromePlusBookmarkPopup" ||
      cls_view == L"ChromePlusRecycleBinPopup" ||
      cls_view == L"ChromePlusTopBarToast" ||
      cls_view == L"tooltips_class32") {
    return TRUE;
  }

  RECT rc{};
  if (!::GetWindowRect(hwnd, &rc) || ::IsRectEmpty(&rc)) {
    return TRUE;
  }

  // Only treat owned menus/popups that originate inside or right under the
  // topbar (e.g. tab context menu, bookmark bar menu, 3-dot/extension popup)
  // as topbar popups; ignore right-click context menus opened inside webpages.
  if (rc.top > ctx->topbar_bottom) {
    return TRUE;
  }

  const bool is_menu =
      (cls_view == L"#32768" || cls_view == L"Chrome_WidgetWin_2");
  const bool is_active =
      (::GetForegroundWindow() == hwnd || ::GetActiveWindow() == hwnd);
  const bool is_activatable = (ex_style & WS_EX_NOACTIVATE) == 0;
  const bool cursor_inside = ::PtInRect(&rc, ctx->cursor_pt) != FALSE;

  if (is_menu || is_active || is_activatable || cursor_inside) {
    ctx->found = true;
    return FALSE;
  }
  return TRUE;
}

bool HasActivePopupOrMenu(WindowState* st, POINT cursor_pt) {
  if (!st || !config.IsTopBarKeepOnPopup()) {
    return false;
  }
  if (IsBookmarkPopupOpen() || IsRecycleBinPopupOpen()) {
    return true;
  }
  // Never expand an already-collapsed topbar because of a right-click context
  // menu or owned popup.
  if (!st->target_expanded) {
    return false;
  }
  const int topbar_bottom =
      st->base_frame_rc.top + st->visible_top_h + ScalePx(48, st->dpi);
  PopupCheckCtx ctx{st->hwnd, ::GetCurrentProcessId(), cursor_pt, topbar_bottom,
                    false};
  ::EnumWindows(EnumOwnedPopupProc, reinterpret_cast<LPARAM>(&ctx));
  if (ctx.found) {
    return true;
  }
  GUITHREADINFO gti{sizeof(gti)};
  if (::GetGUIThreadInfo(::GetCurrentThreadId(), &gti)) {
    if ((gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE)) != 0 &&
        cursor_pt.y <= topbar_bottom) {
      return true;
    }
  }
  return false;
}

void ApplyHideState(WindowState* st) {
  if (!st || !st->hwnd || !::IsWindow(st->hwnd) || st->max_hide_px <= 0) {
    return;
  }

  const bool was_hidden = st->current_hide_px > 0;
  const int hide_px =
      std::clamp(static_cast<int>(std::lround((1.0 - st->progress) *
                                              st->max_hide_px)),
                 0, st->max_hide_px);
  st->current_hide_px = hide_px;
  const bool is_hidden = hide_px > 0;

  if (st->is_shift_mode) {
    const int base_w = st->base_win_rc.right - st->base_win_rc.left;
    const int base_h = st->base_win_rc.bottom - st->base_win_rc.top;
    const bool restore_exact =
        (hide_px == 0 && !st->animating && config.IsTopBarPreserveBottom());
    const int target_y = st->base_win_rc.top - hide_px;
    const int target_h = restore_exact ? base_h : (base_h + st->max_hide_px);

    RECT cur_win{};
    if (::GetWindowRect(st->hwnd, &cur_win)) {
      if (cur_win.left != st->base_win_rc.left || cur_win.top != target_y ||
          (cur_win.right - cur_win.left) != base_w ||
          (cur_win.bottom - cur_win.top) != target_h) {
        SetChromeWindowPos(st, st->base_win_rc.left, target_y, base_w,
                           target_h);
        st->has_applied_shift = !restore_exact;
      }
    }

    const bool need_upper_clip = HasUpperMonitor(st->base_work_rc);
    if (restore_exact || !need_upper_clip) {
      // Without an upper monitor, the shifted-off top is clipped naturally by
      // the screen edge and DWM keeps native transparency with zero white edge.
      ClearWindowRegion(st);
    } else {
      RECT client_sc{};
      RECT win_now{};
      if (::GetWindowRect(st->hwnd, &win_now) &&
          GetClientScreenRect(st->hwnd, &client_sc)) {
        const int rgn_left =
            std::max<int>(0, client_sc.left - win_now.left);
        const int rgn_right =
            std::max<int>(rgn_left + 1, client_sc.right - win_now.left);
        const int top_inset = st->base_frame_rc.top - st->base_win_rc.top;
        const int rgn_top = std::max(0, top_inset + hide_px);
        const LONG clip_bottom =
            std::max(st->base_work_rc.bottom, st->base_frame_rc.bottom);
        const int rgn_bottom =
            std::max(rgn_top + 1, static_cast<int>(clip_bottom - target_y));
        ApplyWindowRegion(st, rgn_left,
                          (hide_px == 0 && st->is_zoomed) ? 0 : rgn_top,
                          rgn_right, rgn_bottom);
      }
    }
  } else {
    // Clip mode (floating / small windows): keep window position and size
    // unchanged and clip strictly to the rendered client bounds (excluding the
    // 7-8px invisible DWM resize border so no white strip appears).
    if (hide_px <= 0) {
      ClearWindowRegion(st);
    } else {
      RECT win_rc{};
      RECT frame_rc{};
      RECT client_sc{};
      if (GetFrameRect(st->hwnd, &win_rc, &frame_rc) &&
          GetClientScreenRect(st->hwnd, &client_sc)) {
        const int win_w = win_rc.right - win_rc.left;
        const int win_h = win_rc.bottom - win_rc.top;
        const int rgn_left =
            std::max<int>(0, client_sc.left - win_rc.left);
        const int rgn_right =
            std::min<int>(win_w, client_sc.right - win_rc.left);
        const int rgn_bottom =
            std::min<int>(win_h, client_sc.bottom - win_rc.top);
        const int rgn_top =
            std::max<int>(0, static_cast<int>(frame_rc.top - win_rc.top) + hide_px);
        if (rgn_right > rgn_left && rgn_bottom > rgn_top) {
          ApplyWindowRegion(st, rgn_left, rgn_top, rgn_right, rgn_bottom);
        }
      }
    }
  }

  if (was_hidden != is_hidden) {
    RefreshBookmarkButtons();
  }
}

void StartAnimation(WindowState* st, bool expand, ULONGLONG now) {
  if (st->target_expanded == expand &&
      (st->animating ||
       (expand && st->progress >= 1.0) ||
       (!expand && st->progress <= 0.0))) {
    return;
  }

  st->target_expanded = expand;
  const int anim_ms = config.GetTopBarAnimationMs();
  if (anim_ms <= 0) {
    st->progress = expand ? 1.0 : 0.0;
    st->start_progress = st->progress;
    st->animating = false;
    ApplyHideState(st);
    return;
  }

  st->start_progress = st->progress;
  st->anim_start_tick = now;
  st->animating = true;
}

bool RefreshWindowMetrics(WindowState* st, ULONGLONG now) {
  if (!st || !st->hwnd || !::IsWindow(st->hwnd) || ::IsIconic(st->hwnd)) {
    return false;
  }

  if (config.IsTopBarPauseInFullscreen() &&
      IsChromeWindowFullscreen(st->hwnd)) {
    if (!st->paused_fullscreen) {
      st->paused_fullscreen = true;
      RestoreWindowImmediate(st);
    }
    return false;
  }
  st->paused_fullscreen = false;

  const UINT dpi = GetDpiSafe(st->hwnd);
  st->dpi = dpi;

  const bool zoomed = ::IsZoomed(st->hwnd) != FALSE;
  const int window_mode = config.GetTopBarWindowMode();
  if ((window_mode == 1 && !zoomed) || (window_mode == 2 && zoomed)) {
    RestoreWindowImmediate(st);
    return false;
  }

  RECT cur_win{};
  RECT cur_frame{};
  RECT work_rc{};
  if (!GetFrameRect(st->hwnd, &cur_win, &cur_frame) ||
      !GetMonitorWorkRect(st->hwnd, &work_rc)) {
    return false;
  }

  // If the window was zoomed/unzoomed or moved externally (e.g. Aero Snap),
  // restore first and capture clean base geometry.
  const bool external_move =
      st->has_applied_shift &&
      (std::abs(cur_win.left - st->applied_win_rc.left) > 2 ||
       std::abs(cur_win.top - st->applied_win_rc.top) > 2 ||
       std::abs((cur_win.right - cur_win.left) -
                (st->applied_win_rc.right - st->applied_win_rc.left)) > 2 ||
       std::abs((cur_win.bottom - cur_win.top) -
                (st->applied_win_rc.bottom - st->applied_win_rc.top)) > 2);

  if (!st->has_applied_shift) {
    st->base_win_rc = cur_win;
    st->base_frame_rc = cur_frame;
    st->base_work_rc = work_rc;
    st->is_zoomed = zoomed;
  } else if (zoomed != st->is_zoomed || external_move) {
    RestoreWindowImmediate(st);
    if (!GetFrameRect(st->hwnd, &cur_win, &cur_frame)) {
      return false;
    }
    st->base_win_rc = cur_win;
    st->base_frame_rc = cur_frame;
    st->base_work_rc = work_rc;
    st->is_zoomed = zoomed;
  }

  const int frame_w = st->base_frame_rc.right - st->base_frame_rc.left;
  const int frame_h = st->base_frame_rc.bottom - st->base_frame_rc.top;
  if (frame_w < ScalePx(config.GetTopBarMinWindowWidth(), dpi) ||
      frame_h < ScalePx(config.GetTopBarMinWindowHeight(), dpi)) {
    RestoreWindowImmediate(st);
    return false;
  }

  const bool want_shift =
      zoomed || (config.GetTopBarFloatingMode() == 1 &&
                 std::abs(st->base_frame_rc.top - work_rc.top) <=
                     ScalePx(4, dpi));
  if (want_shift != st->is_shift_mode) {
    RestoreWindowImmediate(st);
    if (!GetFrameRect(st->hwnd, &cur_win, &cur_frame)) {
      return false;
    }
    st->base_win_rc = cur_win;
    st->base_frame_rc = cur_frame;
    st->base_work_rc = work_rc;
    st->is_shift_mode = want_shift;
  }

  // Only sample UIA TopContainerView height while unshifted/fully expanded so
  // DWM monitor clamping during shift never corrupts visible_top_h.
  if (st->visible_top_h <= 0 ||
      (st->progress >= 0.99 && st->current_hide_px == 0 &&
       now - st->last_metrics_tick >= kMetricsRefreshMs)) {
    st->last_metrics_tick = now;
    if (const auto metrics = GetChromeTopBarMetrics(st->hwnd)) {
      const int adjusted =
          metrics->visible_top_height + ScalePx(config.GetTopBarHeightOffset(), dpi);
      if (adjusted > 0 && adjusted < frame_h / 2) {
        st->visible_top_h = adjusted;
      }
    }
  }

  if (st->visible_top_h <= 0) {
    return false;
  }

  const int peek_px = ScalePx(config.GetTopBarPeekHeight(), dpi);
  st->max_hide_px = std::max(0, st->visible_top_h - peek_px);
  if (st->max_hide_px <= 0) {
    RestoreWindowImmediate(st);
    return false;
  }

  EnsureSubclassed(st);
  return true;
}

bool IsCursorInRect(POINT pt, int left, int top, int right, int bottom) {
  return pt.x >= left && pt.x < right && pt.y >= top && pt.y < bottom;
}

bool IsWindowUnoccludedAt(HWND target_root, POINT pt) {
  if (::GetForegroundWindow() == target_root) {
    return true;
  }
  HWND hit = ::WindowFromPoint(pt);
  if (!hit) {
    return false;
  }
  HWND root = ::GetAncestor(hit, GA_ROOT);
  return root == target_root || ::GetWindow(root, GW_OWNER) == target_root;
}

void EvaluateWindowHover(WindowState* st, POINT pt, ULONGLONG now) {
  const int trigger_px = ScalePx(config.GetTopBarTriggerHeight(), st->dpi);
  const int keep_margin_px = ScalePx(config.GetTopBarHoverKeepMargin(), st->dpi);

  const int left = st->base_frame_rc.left;
  const int right = st->base_frame_rc.right;
  const int top = st->base_frame_rc.top;

  bool in_trigger = false;
  bool in_expanded_zone = false;

  if (st->is_shift_mode) {
    in_trigger = IsCursorInRect(pt, left, top, right, top + trigger_px) &&
                 IsWindowUnoccludedAt(st->hwnd, {pt.x, top + trigger_px + 2});
    in_expanded_zone =
        IsCursorInRect(pt, left, top, right,
                       top + st->visible_top_h + keep_margin_px) &&
        IsWindowUnoccludedAt(st->hwnd, pt);
  } else {
    // In Clip mode, the visible top edge when collapsed sits at `top +
    // max_hide_px`.
    const int visible_top = top + st->max_hide_px;
    in_trigger =
        IsCursorInRect(pt, left, visible_top - trigger_px, right,
                       visible_top + trigger_px) &&
        IsWindowUnoccludedAt(st->hwnd, {pt.x, visible_top + trigger_px + 2});
    in_expanded_zone =
        IsCursorInRect(pt, left, top - 4, right,
                       top + st->visible_top_h + keep_margin_px) &&
        (st->progress > 0.1 || in_trigger) &&
        (pt.y < top + st->current_hide_px ||
         IsWindowUnoccludedAt(st->hwnd, pt));
  }

  const bool lbutton_down = (::GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
  if (config.IsTopBarKeepOnDrag()) {
    if (lbutton_down && in_expanded_zone && st->progress > 0.2) {
      st->dragging_in_topbar = true;
    } else if (!lbutton_down) {
      st->dragging_in_topbar = false;
    }
  } else {
    st->dragging_in_topbar = false;
  }

  if (in_expanded_zone) {
    st->action_expand_active = false;
  }

  bool lock_expanded = false;
  if (now < st->force_expand_until) {
    lock_expanded = true;
  }
  if (!lock_expanded && config.IsTopBarKeepOnOmniboxFocus() &&
      ::GetForegroundWindow() == st->hwnd && IsOmniboxFocused()) {
    lock_expanded = true;
    st->action_expand_active = false;
  }
  if (!lock_expanded && HasActivePopupOrMenu(st, pt)) {
    lock_expanded = true;
    st->action_expand_active = false;
  }
  if (!lock_expanded && st->dragging_in_topbar) {
    lock_expanded = true;
    st->action_expand_active = false;
  }

  if (lock_expanded) {
    st->hover_enter_tick = 0;
    st->leave_tick = 0;
    StartAnimation(st, true, now);
    return;
  }

  if (st->target_expanded) {
    if (in_expanded_zone) {
      st->leave_tick = 0;
      st->action_expand_active = false;
    } else if (st->action_expand_active) {
      st->action_expand_active = false;
      st->force_expand_until = 0;
      st->hover_enter_tick = 0;
      st->leave_tick = 0;
      StartAnimation(st, false, now);
    } else {
      if (st->leave_tick == 0) {
        st->leave_tick = now;
      }
      if (now - st->leave_tick >=
          static_cast<ULONGLONG>(config.GetTopBarCollapseDelay())) {
        st->hover_enter_tick = 0;
        StartAnimation(st, false, now);
      }
    }
  } else {
    if (in_trigger) {
      if (st->hover_enter_tick == 0) {
        st->hover_enter_tick = now;
      }
      if (now - st->hover_enter_tick >=
          static_cast<ULONGLONG>(config.GetTopBarHoverDelay())) {
        st->leave_tick = 0;
        StartAnimation(st, true, now);
      }
    } else {
      st->hover_enter_tick = 0;
    }
  }
}

void StepAnimation(WindowState* st, ULONGLONG now) {
  if (!st->animating) {
    return;
  }
  const int anim_ms = config.GetTopBarAnimationMs();
  if (anim_ms <= 0) {
    st->progress = st->target_expanded ? 1.0 : 0.0;
    st->animating = false;
    ApplyHideState(st);
    return;
  }

  const double elapsed = static_cast<double>(now - st->anim_start_tick);
  const double t = std::clamp(elapsed / static_cast<double>(anim_ms), 0.0, 1.0);
  // Ease-out cubic for smooth deceleration.
  const double inv = 1.0 - t;
  const double eased = 1.0 - inv * inv * inv;
  const double target = st->target_expanded ? 1.0 : 0.0;
  st->progress = st->start_progress + (target - st->start_progress) * eased;

  ApplyHideState(st);

  if (t >= 1.0) {
    st->progress = target;
    st->animating = false;
    ApplyHideState(st);
  }
}

struct EnumWindowsCtx {
  DWORD pid;
  std::vector<HWND>* out;
};

BOOL CALLBACK EnumChromeRootsProc(HWND hwnd, LPARAM lParam) {
  auto* ctx = reinterpret_cast<EnumWindowsCtx*>(lParam);
  DWORD pid = 0;
  ::GetWindowThreadProcessId(hwnd, &pid);
  if (pid == ctx->pid && IsEligibleChromeRoot(hwnd)) {
    ctx->out->push_back(hwnd);
  }
  return TRUE;
}

void RestoreAllWindows() {
  for (auto& [hwnd, st] : GetMgr().states) {
    RestoreWindowImmediate(st.get());
    RemoveSubclass(st.get());
  }
  GetMgr().states.clear();
  UpdateTimerInterval(kIdleIntervalMs);
}

std::optional<std::wstring> NormalizePageUrl(std::optional<std::wstring> raw) {
  if (!raw.has_value()) {
    return std::nullopt;
  }
  std::wstring s = std::move(*raw);
  const auto is_space = [](wchar_t ch) {
    return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n';
  };
  while (!s.empty() && is_space(s.front())) {
    s.erase(s.begin());
  }
  while (!s.empty() && is_space(s.back())) {
    s.pop_back();
  }
  if (const size_t hash_pos = s.find(L'#'); hash_pos != std::wstring::npos) {
    s.resize(hash_pos);
  }
  const auto ascii_tolower = [](wchar_t ch) -> wchar_t {
    return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch + (L'a' - L'A'))
                                      : ch;
  };
  auto starts_with_ci = [&](std::wstring_view prefix) {
    if (s.size() < prefix.size()) {
      return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i) {
      if (ascii_tolower(s[i]) != prefix[i]) {
        return false;
      }
    }
    return true;
  };
  if (starts_with_ci(L"https://")) {
    s.erase(0, 8);
  } else if (starts_with_ci(L"http://")) {
    s.erase(0, 7);
  }
  for (size_t i = 0; i < s.size() && s[i] != L'/' && s[i] != L'?'; ++i) {
    s[i] = ascii_tolower(s[i]);
  }
  if (s.size() > 1 && s.back() == L'/') {
    s.pop_back();
  }
  return s;
}

void SyncPageBaseline(WindowState* st) {
  if (!st || !st->hwnd) {
    return;
  }
  if (const auto tabs = FindTabCount(st->hwnd); tabs.has_value() && *tabs > 0) {
    st->last_tab_count = *tabs;
  }
  if (auto url = NormalizePageUrl(GetOmniboxText(st->hwnd))) {
    st->last_page_url = std::move(*url);
    st->has_initial_page_url = true;
  }
}

void TriggerActionExpand(WindowState* st, ULONGLONG now) {
  if (!st) {
    return;
  }
  const ULONGLONG hold_ms =
      static_cast<ULONGLONG>(config.GetTopBarActionExpandMs());
  if (hold_ms == 0) {
    return;
  }
  st->force_expand_until = std::max(st->force_expand_until, now + hold_ms);
  st->action_expand_active = true;
  st->hover_enter_tick = 0;
  st->leave_tick = 0;
  StartAnimation(st, true, now);
  UpdateTimerInterval(kFastIntervalMs);
}

void TickTopBarAutoHide() {
  auto& mgr = GetMgr();
  if (!mgr.runtime_enabled) {
    if (!mgr.states.empty()) {
      RestoreAllWindows();
    }
    return;
  }

  std::vector<HWND> roots;
  EnumWindowsCtx ctx{::GetCurrentProcessId(), &roots};
  ::EnumWindows(EnumChromeRootsProc, reinterpret_cast<LPARAM>(&ctx));

  // Remove stale windows.
  for (auto it = mgr.states.begin(); it != mgr.states.end();) {
    if (!::IsWindow(it->first) ||
        std::ranges::find(roots, it->first) == roots.end()) {
      if (::IsWindow(it->first)) {
        RestoreWindowImmediate(it->second.get());
        RemoveSubclass(it->second.get());
      }
      it = mgr.states.erase(it);
    } else {
      ++it;
    }
  }

  const ULONGLONG now = ::GetTickCount64();

  // Add newly discovered windows.
  for (HWND hwnd : roots) {
    if (!mgr.states.contains(hwnd)) {
      auto st = std::make_unique<WindowState>();
      st->hwnd = hwnd;
      st->created_tick = now;
      st->last_user_input_tick = now;
      wchar_t title_buf[512]{};
      const int title_len = ::GetWindowTextW(hwnd, title_buf, 512);
      if (title_len > 0) {
        st->last_title.assign(title_buf, static_cast<size_t>(title_len));
        st->has_initial_title = true;
      }
      mgr.states.emplace(hwnd, std::move(st));
    }
  }

  POINT pt{};
  ::GetCursorPos(&pt);

  bool need_fast_timer = false;
  for (auto& [hwnd, st] : mgr.states) {
    if (st->user_sizing_moving) {
      continue;
    }
    if (now - st->created_tick < kWindowWarmupMs) {
      need_fast_timer = true;
      continue;
    }
    if (!RefreshWindowMetrics(st.get(), now)) {
      continue;
    }
    if (config.IsTopBarExpandOnPageChange()) {
      if (!st->has_initial_page_url && ::GetForegroundWindow() == hwnd) {
        SyncPageBaseline(st.get());
      }
      if (st->link_check_until > 0) {
        if (now > st->link_check_until) {
          st->link_check_until = 0;
        } else if (now >= st->next_link_check_tick) {
          st->next_link_check_tick = now + 150;
          if (const auto tabs = FindTabCount(hwnd);
              tabs.has_value() && *tabs > 0) {
            if (st->link_check_base_tabs > 0 &&
                *tabs > st->link_check_base_tabs &&
                now >= st->suppress_page_expand_until) {
              st->last_tab_count = *tabs;
              st->link_check_until = 0;
              TriggerActionExpand(st.get(), now);
            } else {
              st->last_tab_count = *tabs;
            }
          }
        }
      }
    }
    EvaluateWindowHover(st.get(), pt, now);
    StepAnimation(st.get(), now);

    // Ensure clip mode keeps up if window moved/resized without subclass event.
    if (!st->animating && st->progress < 1.0 && !st->is_shift_mode) {
      ApplyHideState(st.get());
    }

    if (st->animating || st->hover_enter_tick != 0 || st->leave_tick != 0) {
      need_fast_timer = true;
    }
  }

  UpdateTimerInterval(need_fast_timer ? kFastIntervalMs : kIdleIntervalMs);
}

void CALLBACK WinEventProc(HWINEVENTHOOK,
                           DWORD event,
                           HWND hwnd,
                           LONG id_object,
                           LONG,
                           DWORD,
                           DWORD) {
  if (id_object != OBJID_WINDOW || !hwnd) {
    return;
  }
  auto& mgr = GetMgr();
  auto it = mgr.states.find(hwnd);
  if (it == mgr.states.end()) {
    return;
  }
  WindowState* st = it->second.get();
  if (event == EVENT_OBJECT_DESTROY) {
    RemoveSubclass(st);
    mgr.states.erase(it);
    return;
  }
  if (event == EVENT_OBJECT_LOCATIONCHANGE && !st->in_our_set_pos &&
      !st->user_sizing_moving) {
    if (!st->is_shift_mode && st->progress < 1.0) {
      ApplyHideState(st);
    }
    return;
  }
  if (event == EVENT_OBJECT_NAMECHANGE && mgr.runtime_enabled) {
    wchar_t title_buf[512]{};
    const int title_len = ::GetWindowTextW(hwnd, title_buf, 512);
    const std::wstring cur_title(
        title_buf, title_len > 0 ? static_cast<size_t>(title_len) : 0);
    if (!st->has_initial_title) {
      st->last_title = cur_title;
      st->has_initial_title = true;
      SyncPageBaseline(st);
      return;
    }
    if (cur_title != st->last_title) {
      st->last_title = cur_title;
      const ULONGLONG now = ::GetTickCount64();
      if (!config.IsTopBarExpandOnPageChange() ||
          now - st->created_tick < kWindowWarmupMs ||
          ::GetForegroundWindow() != hwnd ||
          now - st->last_user_input_tick > kTitleInputWindowMs) {
        return;
      }
      const auto cur_tabs = FindTabCount(hwnd);
      const auto cur_url = NormalizePageUrl(GetOmniboxText(hwnd));
      const bool suppressed = (now < st->suppress_page_expand_until);
      const bool new_tab_opened =
          (st->last_tab_count > 0 && cur_tabs.has_value() &&
           *cur_tabs > st->last_tab_count);
      const bool page_url_changed =
          (st->has_initial_page_url && cur_url.has_value() &&
           *cur_url != st->last_page_url);
      if (cur_tabs.has_value() && *cur_tabs > 0) {
        st->last_tab_count = *cur_tabs;
      }
      if (cur_url.has_value()) {
        st->last_page_url = *cur_url;
        st->has_initial_page_url = true;
      }
      if (!suppressed && (new_tab_opened || page_url_changed)) {
        st->link_check_until = 0;
        TriggerActionExpand(st, now);
      }
    }
  }
}

LRESULT CALLBACK CoordinatorWndProc(HWND hwnd,
                                    UINT msg,
                                    WPARAM wParam,
                                    LPARAM lParam) {
  switch (msg) {
    case WM_TIMER:
      if (wParam == kTimerId) {
        TickTopBarAutoHide();
        return 0;
      }
      if (wParam == kToastTimerId) {
        auto& mgr = GetMgr();
        if (!mgr.toast_hwnd) {
          ::KillTimer(hwnd, kToastTimerId);
          return 0;
        }
        const ULONGLONG elapsed = ::GetTickCount64() - mgr.toast_start_tick;
        if (elapsed >= kToastHoldMs + kToastFadeMs) {
          ::KillTimer(hwnd, kToastTimerId);
          ::ShowWindow(mgr.toast_hwnd, SW_HIDE);
        } else if (elapsed > kToastHoldMs) {
          const double remain =
              1.0 - static_cast<double>(elapsed - kToastHoldMs) /
                        static_cast<double>(kToastFadeMs);
          const BYTE alpha = static_cast<BYTE>(
              std::clamp(std::lround(remain * 255.0), 0L, 255L));
          PaintToastWindow(alpha);
        }
        return 0;
      }
      break;
    case kMsgMousePing:
      TickTopBarAutoHide();
      return 0;
    case kMsgWheelUpCheck: {
      auto& mgr = GetMgr();
      const int scroll_mode = config.GetTopBarExpandOnScrollUp();
      if (!mgr.runtime_enabled || (scroll_mode != 1 && scroll_mode != 2)) {
        return 0;
      }
      HWND target_hwnd = reinterpret_cast<HWND>(wParam);
      auto it = mgr.states.find(target_hwnd);
      if (it == mgr.states.end() || !it->second) {
        return 0;
      }
      WindowState* st = it->second.get();
      const POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      const WebPageWheelState wheel_state =
          CheckWebPageWheelState(st->hwnd, pt);
      if (wheel_state == WebPageWheelState::kInMediaContainer) {
        st->at_top_wheel_streak = 0;
        st->last_at_top_wheel_tick = 0;
        return 0;
      }
      const ULONGLONG now = ::GetTickCount64();
      if (scroll_mode == 2) {
        TriggerActionExpand(st, now);
        return 0;
      }
      if (wheel_state != WebPageWheelState::kAtTop) {
        st->at_top_wheel_streak = 0;
        st->last_at_top_wheel_tick = 0;
        return 0;
      }
      if (st->last_at_top_wheel_tick > 0 &&
          now - st->last_at_top_wheel_tick <= 2000) {
        ++st->at_top_wheel_streak;
      } else {
        st->at_top_wheel_streak = 1;
      }
      st->last_at_top_wheel_tick = now;
      if (st->at_top_wheel_streak >= 2) {
        st->at_top_wheel_streak = 0;
        st->last_at_top_wheel_tick = 0;
        TriggerActionExpand(st, now);
      }
      return 0;
    }
    case kMsgPageExpand: {
      auto& mgr = GetMgr();
      if (!mgr.runtime_enabled || !config.IsTopBarExpandOnPageChange()) {
        return 0;
      }
      HWND target_hwnd = reinterpret_cast<HWND>(wParam);
      auto it = mgr.states.find(target_hwnd);
      if (it == mgr.states.end() || !it->second) {
        return 0;
      }
      WindowState* st = it->second.get();
      const ULONGLONG now = ::GetTickCount64();
      st->last_user_input_tick = now;
      st->link_check_until = 0;
      TriggerActionExpand(st, now);
      return 0;
    }
    case kMsgLinkClickStart: {
      auto& mgr = GetMgr();
      if (!mgr.runtime_enabled || !config.IsTopBarExpandOnPageChange()) {
        return 0;
      }
      HWND target_hwnd = reinterpret_cast<HWND>(wParam);
      auto it = mgr.states.find(target_hwnd);
      if (it == mgr.states.end() || !it->second) {
        return 0;
      }
      WindowState* st = it->second.get();
      const ULONGLONG now = ::GetTickCount64();
      if (lParam == 0) {
        // Pre-click (mousedown): capture baseline before click executes.
        SyncPageBaseline(st);
        st->link_check_base_tabs = st->last_tab_count;
      } else {
        // Post-click (mouseup): arm short tab-count watcher for target=_blank
        // or middle-clicked background tabs.
        if (st->link_check_base_tabs <= 0) {
          SyncPageBaseline(st);
          st->link_check_base_tabs = st->last_tab_count;
        }
        st->link_check_until = now + 900;
        st->next_link_check_tick = now + 120;
      }
      return 0;
    }
    case kMsgSuppressPageExpand: {
      auto& mgr = GetMgr();
      HWND target_hwnd = reinterpret_cast<HWND>(wParam);
      auto it = mgr.states.find(target_hwnd);
      if (it == mgr.states.end() || !it->second) {
        return 0;
      }
      WindowState* st = it->second.get();
      const ULONGLONG now = ::GetTickCount64();
      const ULONGLONG duration_ms =
          lParam > 0 ? static_cast<ULONGLONG>(lParam) : 2500ULL;
      st->suppress_page_expand_until =
          std::max(st->suppress_page_expand_until, now + duration_ms);
      st->link_check_until = 0;
      return 0;
    }
    case kMsgRefresh: {
      auto& mgr = GetMgr();
      const std::wstring hk = config.GetTopBarToggleHotkey();
      if (!hk.empty()) {
        const UINT parsed = ParseHotkeys(hk, /*no_repeat=*/false);
        mgr.toggle_mods = LOWORD(parsed);
        mgr.toggle_vk = HIWORD(parsed);
      } else {
        mgr.toggle_mods = 0;
        mgr.toggle_vk = 0;
      }
      const ULONGLONG refresh_now = ::GetTickCount64();
      const ULONGLONG max_expand_until =
          refresh_now +
          static_cast<ULONGLONG>(config.GetTopBarActionExpandMs());
      for (auto& [root, st] : mgr.states) {
        st->last_metrics_tick = 0;
        if (st->force_expand_until > max_expand_until) {
          st->force_expand_until = max_expand_until;
        }
      }
      const bool cfg_enabled = config.IsTopBarAutoHide();
      if (!mgr.initialized_effective) {
        mgr.runtime_enabled = cfg_enabled;
        mgr.last_config_auto_hide = cfg_enabled;
        mgr.last_effective_enabled = cfg_enabled;
        mgr.initialized_effective = true;
      } else {
        if (cfg_enabled != mgr.last_config_auto_hide) {
          mgr.runtime_enabled = cfg_enabled;
          mgr.last_config_auto_hide = cfg_enabled;
        }
        const bool effective = mgr.runtime_enabled;
        if (effective != mgr.last_effective_enabled) {
          ShowTopBarToggleToast(effective);
          mgr.last_effective_enabled = effective;
        }
      }
      mgr.initialized_effective = true;
      TickTopBarAutoHide();
      return 0;
    }
  }
  return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

WindowState* FindStateFromPointOrForeground(POINT pt) {
  auto& mgr = GetMgr();
  HWND root = GetChromeRootWindowAt(pt);
  if (!root) {
    HWND fg = ::GetForegroundWindow();
    root = fg ? ::GetAncestor(fg, GA_ROOT) : nullptr;
  }
  if (!root) {
    return nullptr;
  }
  auto it = mgr.states.find(root);
  return (it != mgr.states.end()) ? it->second.get() : nullptr;
}

bool TopBarMouseHandler(WPARAM wParam, LPARAM lParam) {
  auto& mgr = GetMgr();
  if (!mgr.runtime_enabled) {
    return false;
  }

  const ULONGLONG now = ::GetTickCount64();
  const auto* pmouse = reinterpret_cast<const MOUSEHOOKSTRUCT*>(lParam);

  if (wParam == WM_XBUTTONDOWN || wParam == WM_XBUTTONUP) {
    if (pmouse) {
      if (WindowState* st = FindStateFromPointOrForeground(pmouse->pt)) {
        st->last_user_input_tick = now;
        st->suppress_page_expand_until =
            std::max(st->suppress_page_expand_until, now + 2500);
        st->link_check_until = 0;
        if (mgr.coordinator_hwnd) {
          ::PostMessageW(mgr.coordinator_hwnd, kMsgSuppressPageExpand,
                         reinterpret_cast<WPARAM>(st->hwnd), 2500);
        }
      }
    }
    return false;
  }

  if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN ||
      wParam == WM_MBUTTONDOWN || wParam == WM_LBUTTONUP ||
      wParam == WM_MBUTTONUP) {
    if (pmouse) {
      if (WindowState* st = FindStateFromPointOrForeground(pmouse->pt)) {
        st->last_user_input_tick = now;
        const int topbar_bottom =
            st->base_frame_rc.top +
            (st->is_shift_mode ? (st->visible_top_h - st->current_hide_px)
                               : st->visible_top_h);
        if (pmouse->pt.y < topbar_bottom) {
          if ((wParam == WM_LBUTTONDOWN || wParam == WM_MBUTTONDOWN ||
               wParam == WM_LBUTTONUP) &&
              !config.IsTopBarExpandOnTabSwitch() &&
              pmouse->pt.y < st->base_frame_rc.top + ScalePx(48, st->dpi) &&
              mgr.coordinator_hwnd) {
            ::PostMessageW(mgr.coordinator_hwnd, kMsgSuppressPageExpand,
                           reinterpret_cast<WPARAM>(st->hwnd), 1500);
          }
        } else if (config.IsTopBarExpandOnPageChange() &&
                   mgr.coordinator_hwnd && wParam != WM_RBUTTONDOWN) {
          const LPARAM phase =
              (wParam == WM_LBUTTONUP || wParam == WM_MBUTTONUP) ? 1 : 0;
          ::PostMessageW(mgr.coordinator_hwnd, kMsgLinkClickStart,
                         reinterpret_cast<WPARAM>(st->hwnd), phase);
        }
      }
    }
    return false;
  }

  if (wParam == WM_MOUSEWHEEL && pmouse) {
    const auto* pwheel = reinterpret_cast<const MOUSEHOOKSTRUCTEX*>(lParam);
    const int delta = GET_WHEEL_DELTA_WPARAM(pwheel->mouseData);
    WindowState* st = FindStateFromPointOrForeground(pmouse->pt);
    if (!st) {
      return false;
    }
    st->last_user_input_tick = now;

    if (delta > 0 && !IsKeyPressed(VK_RBUTTON)) {
      const int scroll_mode = config.GetTopBarExpandOnScrollUp();
      if ((scroll_mode == 1 || scroll_mode == 2) && mgr.coordinator_hwnd) {
        st->wheel_up_accum += delta;
        if (st->wheel_up_accum >= WHEEL_DELTA) {
          st->wheel_up_accum = 0;
          ::PostMessageW(mgr.coordinator_hwnd, kMsgWheelUpCheck,
                         reinterpret_cast<WPARAM>(st->hwnd),
                         MAKELPARAM(pmouse->pt.x, pmouse->pt.y));
        }
      }
    } else if (delta < 0) {
      st->wheel_up_accum = 0;
      st->at_top_wheel_streak = 0;
      st->last_at_top_wheel_tick = 0;
    }
    return false;
  }

  if (wParam == WM_MOUSEMOVE) {
    if (pmouse) {
      if (WindowState* st = FindStateFromPointOrForeground(pmouse->pt)) {
        st->last_user_input_tick = now;
      }
    }
    if (mgr.coordinator_hwnd) {
      static ULONGLONG last_ping = 0;
      if (now - last_ping >= 25) {
        last_ping = now;
        ::PostMessageW(mgr.coordinator_hwnd, kMsgMousePing, 0, 0);
      }
    }
  }
  return false;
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

bool TopBarKeyboardHandler(WPARAM wParam, LPARAM lParam) {
  if (lParam & 0x80000000) {
    return false;
  }
  auto& mgr = GetMgr();

  if (MatchesHotkey(mgr.toggle_vk, mgr.toggle_mods, wParam)) {
    mgr.runtime_enabled = !mgr.runtime_enabled;
    RefreshTopBarAutoHide();
    return true;
  }

  if (!mgr.runtime_enabled) {
    return false;
  }

  HWND fg = ::GetForegroundWindow();
  HWND root = fg ? ::GetAncestor(fg, GA_ROOT) : nullptr;
  if (!root) {
    return false;
  }
  auto it = mgr.states.find(root);
  if (it == mgr.states.end()) {
    return false;
  }
  WindowState* st = it->second.get();
  const ULONGLONG now = ::GetTickCount64();
  st->last_user_input_tick = now;

  const bool ctrl = IsKeyPressed(VK_CONTROL);
  const bool alt = IsKeyPressed(VK_MENU);
  const bool shift = IsKeyPressed(VK_SHIFT);

  const bool is_topbar_shortcut =
      config.IsTopBarExpandOnShortcut() &&
      ((ctrl && !alt && !shift &&
        (wParam == 'L' || wParam == 'T' || wParam == 'K')) ||
       (alt && !ctrl && !shift && wParam == 'D') ||
       (ctrl && shift && !alt && (wParam == 'B' || wParam == 'O')) ||
       (!ctrl && !alt && !shift && wParam == VK_F6));

  const bool is_tab_switch_key_raw =
      (ctrl && !alt &&
       (wParam == VK_TAB || wParam == VK_PRIOR || wParam == VK_NEXT)) ||
      (ctrl && !alt && !shift &&
       ((wParam >= '1' && wParam <= '9') || wParam == 'W')) ||
      (ctrl && !alt && shift && wParam == 'T') ||
      (ctrl && !alt && !shift && wParam == VK_F4);

  const bool is_tab_switch_key =
      config.IsTopBarExpandOnTabSwitch() && is_tab_switch_key_raw;

  const bool is_back_fwd_reload_key =
      (alt && !ctrl && !shift && (wParam == VK_LEFT || wParam == VK_RIGHT)) ||
      (!alt && wParam == VK_F5) || (ctrl && !alt && wParam == 'R') ||
      wParam == VK_BROWSER_BACK || wParam == VK_BROWSER_FORWARD ||
      wParam == VK_BROWSER_REFRESH;

  if (is_back_fwd_reload_key ||
      (is_tab_switch_key_raw && !config.IsTopBarExpandOnTabSwitch())) {
    const ULONGLONG hold_suppress = is_back_fwd_reload_key ? 2500ULL : 1500ULL;
    st->suppress_page_expand_until =
        std::max(st->suppress_page_expand_until, now + hold_suppress);
    st->link_check_until = 0;
  }

  if (is_topbar_shortcut || is_tab_switch_key) {
    TriggerActionExpand(st, now);
  }
  return false;
}

}  // namespace

void TopBarAutoHide() {
  auto& mgr = GetMgr();
  if (!mgr.class_registered) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = CoordinatorWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kCoordinatorClassName;
    ::RegisterClassExW(&wc);
    mgr.class_registered = true;
  }

  if (!mgr.coordinator_hwnd) {
    mgr.coordinator_hwnd = ::CreateWindowExW(
        0, kCoordinatorClassName, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE,
        nullptr, hInstance, nullptr);
    if (mgr.coordinator_hwnd) {
      UpdateTimerInterval(kIdleIntervalMs);
    }
  }

  if (!mgr.win_event_hook) {
    mgr.win_event_hook = ::SetWinEventHook(
        EVENT_OBJECT_DESTROY, EVENT_OBJECT_NAMECHANGE, nullptr,
        WinEventProc, ::GetCurrentProcessId(), ::GetCurrentThreadId(),
        WINEVENT_OUTOFCONTEXT);
  }

  const std::wstring hk = config.GetTopBarToggleHotkey();
  if (!hk.empty()) {
    const UINT parsed = ParseHotkeys(hk, /*no_repeat=*/false);
    mgr.toggle_mods = LOWORD(parsed);
    mgr.toggle_vk = HIWORD(parsed);
  }
  mgr.runtime_enabled = config.IsTopBarAutoHide();
  mgr.last_config_auto_hide = mgr.runtime_enabled;
  mgr.last_effective_enabled = mgr.runtime_enabled;
  mgr.initialized_effective = true;

  RegisterMouseHandler(TopBarMouseHandler, HandlerPriority::kLow);
  RegisterKeyboardHandler(TopBarKeyboardHandler, HandlerPriority::kHigh);
}

void RefreshTopBarAutoHide() {
  HWND coord = GetMgr().coordinator_hwnd;
  if (coord && ::IsWindow(coord)) {
    ::PostMessageW(coord, kMsgRefresh, 0, 0);
  }
}

bool IsTopBarHiddenForWindow(HWND chrome_root) {
  if (!chrome_root) {
    return false;
  }
  const auto& mgr = GetMgr();
  if (!mgr.runtime_enabled) {
    return false;
  }
  auto it = mgr.states.find(chrome_root);
  if (it == mgr.states.end()) {
    return false;
  }
  return it->second->current_hide_px > 0;
}

bool GetTopBarBaseFrameRect(HWND chrome_root, RECT* out_rect) {
  if (!chrome_root || !out_rect) {
    return false;
  }
  const auto& mgr = GetMgr();
  if (!mgr.runtime_enabled) {
    return false;
  }
  auto it = mgr.states.find(chrome_root);
  if (it == mgr.states.end() || !it->second) {
    return false;
  }
  const RECT& base_rc = it->second->base_frame_rc;
  if (base_rc.right - base_rc.left < 200 ||
      base_rc.bottom - base_rc.top < 200) {
    return false;
  }
  *out_rect = base_rc;
  return true;
}

void NotifyTopBarPageExpand(HWND chrome_root) {
  if (!chrome_root) {
    return;
  }
  HWND coord = GetMgr().coordinator_hwnd;
  if (coord && ::IsWindow(coord)) {
    ::PostMessageW(coord, kMsgPageExpand, reinterpret_cast<WPARAM>(chrome_root),
                   0);
  }
}
