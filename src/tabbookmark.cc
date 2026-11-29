#include "tabbookmark.h"

#include <windows.h>

#include <cstdlib>
#include <cwctype>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "config.h"
#include "inputhook.h"
#include "uia.h"
#include "utils.h"

namespace {

constexpr UINT kDefaultDpi = 96;
POINT lbutton_down_point = {-1, -1};

constexpr UINT_PTR kHoverTabTimerId = 0x68764254;  // 'hvBT'
// Non-null while a dwell timer is armed on that top-level window.
HWND hover_tab_root = nullptr;
// Screen position of the last WM_MOUSEMOVE handled by HandleHoverTab.
// Windows posts a synthetic same-position WM_MOUSEMOVE to the window under
// the cursor whenever the HWND arrangement beneath it may have changed
// (https://devblogs.microsoft.com/oldnewthing/20031001-00/?p=42343), and a
// tab switch does exactly that by showing/hiding
// `Chrome_RenderWidgetHostHWND`. Chromium drops such moves too, see
// `HWNDMessageHandler::OnMouseRange` in ui/views/win/hwnd_message_handler.cc.
std::optional<POINT> last_hover_move_point;
// Anchor of the last wheel-driven tab switch. While set, hover activation is
// suspended: rolling the wheel nudges the cursor a pixel or two, which would
// otherwise re-arm the dwell and select the tab still under the cursor,
// reverting the switch the user just made. Cleared once the cursor travels
// beyond the jitter threshold.
std::optional<POINT> wheel_switch_point;

constexpr UINT_PTR kClipboardNewTabTimerId = 0x636C4E54;  // 'clNT'
constexpr UINT kClipboardNewTabPollMs = 10;
constexpr UINT kClipboardNewTabSubmitDelayMs = 20;
constexpr UINT kClipboardNewTabRevertDelayMs = 20;
constexpr int kClipboardNewTabMaxPolls = 40;

enum class ClipboardNewTabStage {
  kIdle,
  kWaitingForFocus,
  kWaitingToSubmit,
  kWaitingToRevertOmnibox,
};

enum class NewTabNavMode {
  kNewTabClipboard,
  kOmniboxForeground,
  kOmniboxBackground,
};

HWND clipboard_new_tab_root = nullptr;
ClipboardNewTabStage clipboard_new_tab_stage = ClipboardNewTabStage::kIdle;
NewTabNavMode clipboard_new_tab_mode = NewTabNavMode::kNewTabClipboard;
std::optional<int> clipboard_new_tab_initial_count;
std::optional<std::wstring> clipboard_new_tab_text;
int clipboard_new_tab_polls = 0;
bool suppress_next_open_url_new_tab = false;

constexpr UINT_PTR kHomeRestoreTabTimerId = 0x686D5254;  // 'hmRT'
HWND home_restore_root = nullptr;
Microsoft::WRL::ComPtr<IUIAutomationElement> home_restore_tab;

enum class KeepTabTrigger {
  kRightClick = 0,
  kMiddleClick,
  kCloseButton,
  kKeyboardShortcut,
  kCount,
};

// This implements tick fault tolerance to prevent users from directly closing
// the window when they click too fast. Also uses pre-computed `tab_count` to
// avoid redundant `FindPageTabPane` traversal.
bool IsNeedKeep(int tab_count, KeepTabTrigger trigger) {
  // `tab_count` will be 0 if `config.IsKeepLastTab()` is false.
  if (tab_count == 0) {
    return false;
  }

  bool keep_tab = (tab_count == 1);
  static ULONGLONG
      last_closing_tab_ticks[static_cast<int>(KeepTabTrigger::kCount)] = {};
  const int trigger_index = static_cast<int>(trigger);
  const ULONGLONG now = GetTickCount64();
  const ULONGLONG tick = now - last_closing_tab_ticks[trigger_index];
  last_closing_tab_ticks[trigger_index] = now;
  if (tick > 50 && tick <= 250 && tab_count == 2) {
    keep_tab = true;
  }
  return keep_tab;
}

// Closing the only tab this way leaves the window open.
void ReplaceLastTab(HWND hwnd) {
  ExecuteCommand(IDC_NEW_TAB, hwnd);
  ExecuteCommand(IDC_WINDOW_CLOSE_OTHER_TABS, hwnd);
}

bool IsAnyMouseButtonPressed() {
  return IsKeyPressed(VK_LBUTTON) || IsKeyPressed(VK_RBUTTON) ||
         IsKeyPressed(VK_MBUTTON);
}

// https://github.com/Bush2021/chrome_plus/issues/226
UINT GetWindowDpiSafe(HWND hwnd) {
  // `GetDpiForWindow` requires Windows 10, version 1607 or later.
  const HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (!user32) {
    return kDefaultDpi;
  }
  using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
  const auto fn = reinterpret_cast<GetDpiForWindowFn>(
      GetProcAddress(user32, "GetDpiForWindow"));
  if (!fn) {
    return kDefaultDpi;
  }
  const UINT dpi = fn(hwnd);
  return dpi ? dpi : kDefaultDpi;
}

void CancelHoverTabTimer() {
  if (!hover_tab_root) {
    return;
  }
  KillTimer(hover_tab_root, kHoverTabTimerId);
  hover_tab_root = nullptr;
}

void CALLBACK HoverTabTimerProc(HWND hwnd, UINT, UINT_PTR event_id, DWORD) {
  // SetTimer is periodic, not one-shot; kill it immediately so a dwell only
  // ever fires once, before any of the checks below can early-return.
  KillTimer(hwnd, event_id);
  // KillTimer does not flush a WM_TIMER already generated, so a stale fire
  // for a previously canceled window may still land here; do not clobber the
  // bookkeeping of a timer since armed on another window.
  if (hover_tab_root == hwnd) {
    hover_tab_root = nullptr;
  }

  // A stale fire may also land after a wheel switch already canceled the
  // timer; hover stays suspended until real cursor movement, so activating
  // here would revert the switch.
  if (wheel_switch_point) {
    return;
  }

  // The timer firing only proves the mouse went quiet; the window, cursor,
  // and capture state must all be re-checked here since they may have
  // changed since the timer was armed.
  if (IsAnyMouseButtonPressed() || GetCapture() != nullptr) {
    return;
  }

  POINT pt;
  if (!GetCursorPos(&pt)) {
    return;
  }

  if (GetChromeRootWindowAt(pt) != hwnd) {
    return;
  }

  if (GetForegroundWindow() != hwnd) {
    return;
  }

  const auto hit = FindTabHitResult(pt, false, true);
  if (!hit || hit->on_close_button) {
    return;
  }

  SelectTab(*hit);
}

void HandleHoverTab(const MOUSEHOOKSTRUCT* pmouse) {
  if (!config.IsHoverTab()) {
    return;
  }

  // A same-position move is synthetic (see `last_hover_move_point`), not
  // hover intent; leave any pending dwell untouched.
  if (last_hover_move_point && last_hover_move_point->x == pmouse->pt.x &&
      last_hover_move_point->y == pmouse->pt.y) {
    return;
  }
  last_hover_move_point = pmouse->pt;

  if (wheel_switch_point) {
    // Scale by DPI the same way as the drag threshold in `HandleDrag`.
    constexpr UINT kWheelJitterThreshold = 8;
    const UINT dx = std::abs(pmouse->pt.x - wheel_switch_point->x);
    const UINT dy = std::abs(pmouse->pt.y - wheel_switch_point->y);
    const UINT dpi = GetWindowDpiSafe(pmouse->hwnd);
    const UINT threshold = MulDiv(kWheelJitterThreshold, dpi, kDefaultDpi);
    if (dx <= threshold && dy <= threshold) {
      return;
    }
    wheel_switch_point.reset();
  }

  if (IsAnyMouseButtonPressed() || GetCapture() != nullptr) {
    CancelHoverTabTimer();
    return;
  }

  // Moves over web content target the Chrome_RenderWidgetHostHWND child, so
  // this class gate keeps the hot path off the page area entirely with no
  // UIA involvement; tab-strip moves target the Chrome_WidgetWin_* frame
  // itself.
  if (!IsChromeWindow(pmouse->hwnd)) {
    CancelHoverTabTimer();
    return;
  }

  const HWND root = GetAncestor(pmouse->hwnd, GA_ROOT);
  if (!root) {
    CancelHoverTabTimer();
    return;
  }

  if (root != hover_tab_root) {
    CancelHoverTabTimer();
  }

  // Re-issuing SetTimer with the same hwnd/id restarts the countdown, which
  // is exactly the stationary-dwell semantics: any movement resets the
  // clock. A zero delay is clamped by the system to USER_TIMER_MINIMUM.
  if (SetTimer(root, kHoverTabTimerId, config.GetHoverTabDelay(),
               HoverTabTimerProc)) {
    hover_tab_root = root;
  } else {
    hover_tab_root = nullptr;
  }
}

// Use the mouse wheel to switch tabs
bool HandleMouseWheel(LPARAM lParam, const MOUSEHOOKSTRUCT* pmouse) {
  if (!config.IsWheelTab() && !config.IsWheelTabWhenPressRightButton()) {
    return false;
  }

  HWND hwnd = GetFocus();
  const auto* pwheel = reinterpret_cast<const MOUSEHOOKSTRUCTEX*>(lParam);
  const int delta = GET_WHEEL_DELTA_WPARAM(pwheel->mouseData);

  auto switch_tabs = [&]() {
    hwnd = GetTopWnd(hwnd);
    if (delta > 0) {
      ExecuteCommand(IDC_SELECT_PREVIOUS_TAB, hwnd);
    } else {
      ExecuteCommand(IDC_SELECT_NEXT_TAB, hwnd);
    }
    return true;
  };

  // If it is used to switch tabs when the right button is held.
  if (config.IsWheelTabWhenPressRightButton() && IsKeyPressed(VK_RBUTTON)) {
    return switch_tabs();
  }

  // If the mouse wheel is used to switch tabs when the mouse is on the tab bar.
  if (config.IsWheelTab() && IsOnTabBar(pmouse->pt)) {
    return switch_tabs();
  }

  return false;
}

// Double-click to close tab.
bool HandleDoubleClick(const MOUSEHOOKSTRUCT* pmouse) {
  if (!config.IsDoubleClickClose()) {
    return false;
  }

  const POINT pt = pmouse->pt;
  HWND hwnd = WindowFromPoint(pt);
  const auto hit = FindTabHitResult(pt, config.IsKeepLastTab(), true);
  if (!hit || hit->on_close_button) {
    return false;
  }
  if (hit->tab_count == 1) {
    ReplaceLastTab(hwnd);
  } else {
    ExecuteCommand(IDC_CLOSE_TAB, hwnd);
  }
  return true;
}

// Right-click to close tab (Hold Shift to show the original menu).
bool HandleRightClick(const MOUSEHOOKSTRUCT* pmouse) {
  if (IsKeyPressed(VK_SHIFT) || !config.IsRightClickClose()) {
    return false;
  }

  const POINT pt = pmouse->pt;
  HWND hwnd = WindowFromPoint(pt);
  const auto hit = FindTabHitResult(pt, config.IsKeepLastTab(), false);
  if (!hit) {
    return false;
  }
  if (IsNeedKeep(hit->tab_count, KeepTabTrigger::kRightClick)) {
    ReplaceLastTab(hwnd);
  } else {
    // The injected middle click carries `GetMagicCode()`, so `MouseProc`
    // passes it to Chrome instead of handling it again.
    SendKey({VK_MBUTTON});
  }
  return true;
}

bool HasClipboardText() {
  if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
    return false;
  }
  if (!OpenClipboard(nullptr)) {
    return false;
  }

  bool has_text = false;
  if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
    if (const auto* text = static_cast<const wchar_t*>(GlobalLock(data))) {
      for (const wchar_t* p = text; *p != L'\0'; ++p) {
        if (!std::iswspace(*p)) {
          has_text = true;
          break;
        }
      }
      GlobalUnlock(data);
    }
  }
  CloseClipboard();
  return has_text;
}

void SendUnicodeText(const std::wstring& text) {
  if (text.empty()) {
    return;
  }
  std::vector<INPUT> inputs;
  inputs.reserve(text.size() * 2);
  for (wchar_t ch : text) {
    INPUT down = {};
    down.type = INPUT_KEYBOARD;
    down.ki.wScan = static_cast<WORD>(ch);
    down.ki.dwFlags = KEYEVENTF_UNICODE;
    down.ki.dwExtraInfo = GetMagicCode();
    inputs.push_back(down);

    INPUT up = down;
    up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    inputs.push_back(up);
  }
  ::SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
}

void CancelClipboardNewTabTimer() {
  if (clipboard_new_tab_root) {
    KillTimer(clipboard_new_tab_root, kClipboardNewTabTimerId);
    clipboard_new_tab_root = nullptr;
  }
  clipboard_new_tab_stage = ClipboardNewTabStage::kIdle;
  clipboard_new_tab_mode = NewTabNavMode::kNewTabClipboard;
  clipboard_new_tab_initial_count.reset();
  clipboard_new_tab_text.reset();
  clipboard_new_tab_polls = 0;
}

void CALLBACK ClipboardNewTabTimerProc(HWND hwnd,
                                       UINT,
                                       UINT_PTR event_id,
                                       DWORD) {
  if (clipboard_new_tab_root != hwnd ||
      clipboard_new_tab_stage == ClipboardNewTabStage::kIdle) {
    KillTimer(hwnd, event_id);
    return;
  }

  if (GetForegroundWindow() != hwnd) {
    CancelClipboardNewTabTimer();
    return;
  }

  if (clipboard_new_tab_stage == ClipboardNewTabStage::kWaitingForFocus) {
    bool ready = IsOmniboxFocused();
    if (ready && clipboard_new_tab_initial_count.has_value()) {
      const auto current_count = FindTabCount(hwnd);
      ready = current_count && *current_count > *clipboard_new_tab_initial_count;
    }

    if (!ready) {
      if (++clipboard_new_tab_polls >= kClipboardNewTabMaxPolls) {
        CancelClipboardNewTabTimer();
      }
      return;
    }

    if (clipboard_new_tab_text.has_value()) {
      const bool set_sync = SetOmniboxText(*clipboard_new_tab_text);
      if (!set_sync) {
        SendUnicodeText(*clipboard_new_tab_text);
      }
      clipboard_new_tab_text.reset();

      // `SetOmniboxText` updates the omnibox synchronously, so we can submit
      // and revert in the same tick without waiting for extra timer frames
      // (eliminating the visible omnibox dropdown flicker).
      if (set_sync &&
          clipboard_new_tab_mode == NewTabNavMode::kOmniboxBackground) {
        CancelClipboardNewTabTimer();
        suppress_next_open_url_new_tab = true;
        SendKey({VK_SHIFT, VK_MENU, VK_RETURN});
        SendKey({VK_ESCAPE});
        return;
      }
      if (set_sync &&
          clipboard_new_tab_mode == NewTabNavMode::kOmniboxForeground) {
        CancelClipboardNewTabTimer();
        suppress_next_open_url_new_tab = true;
        SendKey({VK_MENU, VK_RETURN});
        return;
      }
    } else {
      SendKey({VK_CONTROL, 'V'});
    }
    clipboard_new_tab_stage = ClipboardNewTabStage::kWaitingToSubmit;
    if (!SetTimer(hwnd, kClipboardNewTabTimerId, kClipboardNewTabSubmitDelayMs,
                  ClipboardNewTabTimerProc)) {
      CancelClipboardNewTabTimer();
    }
    return;
  }

  if (clipboard_new_tab_stage == ClipboardNewTabStage::kWaitingToSubmit) {
    if (!IsOmniboxFocused()) {
      CancelClipboardNewTabTimer();
      return;
    }
    suppress_next_open_url_new_tab = true;
    if (clipboard_new_tab_mode == NewTabNavMode::kOmniboxBackground) {
      // Shift+Alt+Enter opens the omnibox URL/search in a background tab
      // immediately to the right of the current tab with zero tab-switch
      // flicker (repeated drags stack right-to-left next to the current tab).
      SendKey({VK_SHIFT, VK_MENU, VK_RETURN});
      clipboard_new_tab_stage = ClipboardNewTabStage::kWaitingToRevertOmnibox;
      if (!SetTimer(hwnd, kClipboardNewTabTimerId,
                    kClipboardNewTabRevertDelayMs,
                    ClipboardNewTabTimerProc)) {
        CancelClipboardNewTabTimer();
      }
      return;
    }

    if (clipboard_new_tab_mode == NewTabNavMode::kOmniboxForeground) {
      SendKey({VK_MENU, VK_RETURN});
    } else {
      SendKey({VK_RETURN});
    }
    CancelClipboardNewTabTimer();
    return;
  }

  // `kWaitingToRevertOmnibox`: revert the current tab's omnibox back to its
  // original URL and close any omnibox dropdown.
  CancelClipboardNewTabTimer();
  if (IsOmniboxFocused()) {
    SendKey({VK_ESCAPE});
  }
}

void StartNewTabNavigation(HWND root,
                           std::optional<std::wstring> text,
                           NewTabNavMode mode) {
  if (!root) {
    return;
  }

  CancelClipboardNewTabTimer();
  clipboard_new_tab_mode = mode;
  clipboard_new_tab_text = std::move(text);
  clipboard_new_tab_polls = 0;
  clipboard_new_tab_stage = ClipboardNewTabStage::kWaitingForFocus;

  if (mode == NewTabNavMode::kNewTabClipboard) {
    clipboard_new_tab_initial_count = FindTabCount(root);
    ExecuteCommand(IDC_NEW_TAB, root);
  } else {
    clipboard_new_tab_initial_count.reset();
    ExecuteCommand(IDC_FOCUS_LOCATION, root);
  }

  if (SetTimer(root, kClipboardNewTabTimerId, kClipboardNewTabPollMs,
               ClipboardNewTabTimerProc)) {
    clipboard_new_tab_root = root;
  } else {
    CancelClipboardNewTabTimer();
  }
}

// Right-click the New Tab (+) button to open clipboard text as a URL or search
// query in a new tab (Hold Shift to show the original menu).
bool HandleRightClickNewTabButton(const MOUSEHOOKSTRUCT* pmouse) {
  if (IsKeyPressed(VK_SHIFT) || !config.IsRightClickNewTabClipboard()) {
    return false;
  }

  const POINT pt = pmouse->pt;
  if (!IsOnNewTabButton(pt) || !HasClipboardText()) {
    return false;
  }

  const HWND root = GetChromeRootWindowAt(pt);
  if (!root) {
    return false;
  }

  StartNewTabNavigation(root, std::nullopt, NewTabNavMode::kNewTabClipboard);
  return true;
}

// Preserve the last tab when the middle button is clicked on the tab.
bool HandleMiddleClick(const MOUSEHOOKSTRUCT* pmouse) {
  if (!config.IsKeepLastTab()) {
    return false;
  }

  const POINT pt = pmouse->pt;
  HWND hwnd = WindowFromPoint(pt);
  const auto hit = FindTabHitResult(pt, config.IsKeepLastTab(), false);
  if (!hit) {
    return false;
  }

  if (IsNeedKeep(hit->tab_count, KeepTabTrigger::kMiddleClick)) {
    ReplaceLastTab(hwnd);
    return true;
  }
  return false;
}

bool HandleCloseButton(const MOUSEHOOKSTRUCT* pmouse) {
  if (!config.IsKeepLastTab()) {
    return false;
  }

  const POINT pt = pmouse->pt;
  HWND hwnd = WindowFromPoint(pt);
  const auto hit = FindTabHitResult(pt, config.IsKeepLastTab(), true);
  if (!hit || !hit->on_close_button) {
    return false;
  }
  if (!IsNeedKeep(hit->tab_count, KeepTabTrigger::kCloseButton)) {
    return false;
  }
  ReplaceLastTab(hwnd);
  return true;
}

// Check if mouse movement is a drag operation.
// Since `MouseProc` hook doesn't handle any drag-related events,
// this detection can return early to avoid interference.
bool HandleDrag(const MOUSEHOOKSTRUCT* pmouse) {
  // https://source.chromium.org/chromium/chromium/src/+/main:ui/views/view.cc;l=127;drc=f67ec84a19893049f899352c79fa990872da2ff7
  constexpr UINT kDragThreshold = 8;
  const UINT dx = std::abs(pmouse->pt.x - lbutton_down_point.x);
  const UINT dy = std::abs(pmouse->pt.y - lbutton_down_point.y);
  if (dx <= kDragThreshold && dy <= kDragThreshold) {
    return false;
  }

  const UINT dpi = GetWindowDpiSafe(WindowFromPoint(pmouse->pt));
  // We scale it manually since `GetSystemMetricsForDpi` does not work for some
  // reason, see https://github.com/AvaloniaUI/Avalonia/issues/12112
  const UINT threshold = MulDiv(kDragThreshold, dpi, kDefaultDpi);
  const bool is_drag = (dx > threshold || dy > threshold);
  return is_drag;
}

// Open bookmarks in a new tab.
bool HandleBookmark(const MOUSEHOOKSTRUCT* pmouse) {
  const int mode = config.GetBookmarkNewTabMode();
  if (IsKeyPressed(VK_CONTROL) || IsKeyPressed(VK_SHIFT) || mode == 0) {
    return false;
  }

  const POINT pt = pmouse->pt;
  if (!IsOnBookmark(pt)) {
    return false;
  }

  if (!config.IsNewTabDisable() ||
      !IsOnNewTab(GetForegroundWindow(), config.GetDisableTabNames())) {
    // The middle-click below carries no coordinates, so Windows fires it at the
    // live cursor. The cursor can drift off `pt` between the mouse-up and this
    // injection when the hand keeps moving after release, which in a vertical
    // bookmark menu lands the click on the adjacent item. Re-anchor to the
    // validated point so the click opens the bookmark that was actually under
    // the cursor on release.
    SetCursorPos(pt.x, pt.y);
    if (mode == 1) {
      SendKey({VK_MBUTTON, VK_SHIFT});
    } else if (mode == 2) {
      SendKey({VK_MBUTTON});
    }
    return true;
  }
  return false;
}

// Open homepage in a new tab.
bool HandleHomeButton(const MOUSEHOOKSTRUCT* pmouse) {
  const int mode = config.GetHomeNewTabMode();
  if (IsKeyPressed(VK_CONTROL) || IsKeyPressed(VK_SHIFT) || mode == 0) {
    return false;
  }

  const POINT pt = pmouse->pt;
  if (!IsOnHomeButton(pt)) {
    return false;
  }

  if (!config.IsNewTabDisable() ||
      !IsOnNewTab(GetForegroundWindow(), config.GetDisableTabNames())) {
    SetCursorPos(pt.x, pt.y);
    if (mode == 1) {
      SendKey({VK_MBUTTON, VK_SHIFT});
    } else if (mode == 2) {
      SendKey({VK_MBUTTON});
    }
    return true;
  }
  return false;
}

// Mouse handler for tab and bookmark operations
bool TabBookmarkMouseHandler(WPARAM wParam, LPARAM lParam) {
  PMOUSEHOOKSTRUCT pmouse = reinterpret_cast<PMOUSEHOOKSTRUCT>(lParam);

  static bool wheel_tab_ing_with_rbutton = false;
  // Set when a tab-closing handler succeeds. While active, subsequent messages
  // in the same click sequence are swallowed to prevent Windows' consecutive
  // DBLCLK messages from closing extra tabs or crashing vertical tabs.
  // Cleared on the next button-down of the same button. The NC variants must
  // clear too: caption gestures (drag, caption buttons) start with
  // `WM_NCLBUTTONDOWN`, and a flag that only `WM_LBUTTONDOWN` clears outlives
  // the close gesture and swallows the next gesture's `WM_LBUTTONUP` -- a dead
  // first click on caption buttons, or a window that keeps dragging after
  // release (#280).
  static bool closing_tab_by_dblclk = false;
  static bool closing_tab_by_middle = false;
  static bool closing_tab_by_right = false;
  // Windows pairs two nearby clicks into one double-click by time and distance
  // alone, even when the first landed on the new-tab button (or other non-tab
  // chrome) and the second on a tab that shifted under the cursor. Only treat
  // DBLCLK as close when the preceding LBUTTONDOWN was on a tab body (#280).
  static bool last_lbutton_down_on_tab = false;

  switch (wParam) {
    case WM_MOUSEMOVE:
      HandleHoverTab(pmouse);
      return false;
    case WM_LBUTTONDOWN:
    case WM_NCLBUTTONDOWN:
      CancelHoverTabTimer();
      CancelClipboardNewTabTimer();
      closing_tab_by_dblclk = false;
      last_lbutton_down_on_tab = false;
      if (wParam == WM_LBUTTONDOWN) {
        // Simply record the position of `LBUTTONDOWN` for drag detection
        lbutton_down_point = pmouse->pt;
        // Gate on the config so clicks pay the UIA hit test only when
        // double-click close can consume the result.
        if (config.IsDoubleClickClose()) {
          const auto hit = FindTabHitResult(pmouse->pt, false, true);
          last_lbutton_down_on_tab = hit && !hit->on_close_button;
        }
      }
      return false;
    case WM_MBUTTONDOWN:
    case WM_NCMBUTTONDOWN:
      CancelHoverTabTimer();
      CancelClipboardNewTabTimer();
      closing_tab_by_middle = false;
      return false;
    case WM_RBUTTONDOWN:
    case WM_NCRBUTTONDOWN:
      CancelHoverTabTimer();
      CancelClipboardNewTabTimer();
      closing_tab_by_right = false;
      return false;
    case WM_LBUTTONUP:
      if (closing_tab_by_dblclk) {
        return true;
      }
      if (HandleDrag(pmouse)) {
        return false;
      } else if (HandleBookmark(pmouse)) {
        return true;
      } else if (HandleHomeButton(pmouse)) {
        return true;
      } else if (HandleCloseButton(pmouse)) {
        closing_tab_by_dblclk = true;
        return true;
      }
      return false;
    case WM_NCLBUTTONUP:
      // The trailing UP of a double-click close arrives as an NC message when
      // the close leaves caption area (empty tab strip) under the cursor;
      // swallow it like the client-area UP. Any later NC UP belongs to a new
      // gesture whose button-down already cleared the flag.
      return closing_tab_by_dblclk;
    case WM_RBUTTONUP:
      if (closing_tab_by_right) {
        return true;
      }
      if (wheel_tab_ing_with_rbutton) {
        // Swallow the first RBUTTONUP that follows a wheel-based tab switch to
        // suppress Chrome's context menu; the RBUTTONUP arrives after
        // WM_MOUSEWHEEL.
        wheel_tab_ing_with_rbutton = false;
        return true;
      } else if (HandleRightClick(pmouse) ||
                 HandleRightClickNewTabButton(pmouse)) {
        closing_tab_by_right = true;
        return true;
      }
      return false;
    case WM_MOUSEWHEEL:
      // An explicit wheel switch inside the dwell window must not be
      // overridden by the pending hover activation.
      CancelHoverTabTimer();
      if (HandleMouseWheel(lParam, pmouse)) {
        // Suspend hover re-arm until real cursor movement (see
        // `wheel_switch_point`).
        wheel_switch_point = pmouse->pt;
        // Mark it true only when a tab switch is performed via mouse wheel with
        // right button pressed. Otherwise, normal mouse wheel to switch tabs
        // will swallow irrelevant RBUTTONUP events, causing #198.
        wheel_tab_ing_with_rbutton = IsKeyPressed(VK_RBUTTON);
        return true;
      }
      return false;
    case WM_LBUTTONDBLCLK:
      if (closing_tab_by_dblclk) {
        // Windows generates consecutive WM_LBUTTONDBLCLK for rapid clicks
        // at the same position (no WM_LBUTTONDOWN in between). Swallow
        // them to ensure one double-click gesture closes exactly one tab.
        return true;
      }
      // Require the first click of the double-click pair to be on a tab.
      // Otherwise "new tab, then a quick click on a tab" becomes a system
      // DBLCLK and would close that tab.
      if (!last_lbutton_down_on_tab) {
        return false;
      }
      if (HandleDoubleClick(pmouse)) {
        // Swallow the double-click so Chrome does not process it on the
        // now-destroyed tab (prevents crash on vertical tabs, issue #220).
        // Also keep the flag active to suppress the following WM_LBUTTONUP
        // (orphan UP in the DOWN-UP-DBLCLK-UP sequence) and any further
        // consecutive DBLCLK messages from rapid clicking.
        closing_tab_by_dblclk = true;
        return true;
      }
      return false;
    case WM_MBUTTONUP:
      if (closing_tab_by_middle) {
        return true;
      }
      if (HandleMiddleClick(pmouse)) {
        closing_tab_by_middle = true;
        return true;
      }
      return false;
    case WM_MBUTTONDBLCLK:
      return closing_tab_by_middle;
    case WM_RBUTTONDBLCLK:
      return closing_tab_by_right;
  }
  return false;
}

bool HandleKeepTab(WPARAM wParam) {
  if (!config.IsKeepLastTab()) {
    return false;
  }

  if (!(wParam == 'W' && IsKeyPressed(VK_CONTROL) && !IsKeyPressed(VK_SHIFT)) &&
      !(wParam == VK_F4 && IsKeyPressed(VK_CONTROL))) {
    return false;
  }

  HWND foreground = GetForegroundWindow();
  HWND root_owner = GetAncestor(foreground, GA_ROOTOWNER);
  HWND hwnd = root_owner ? root_owner : foreground;

  const auto tab_count = FindTabCount(hwnd);

  // Unknown tab count means this may be a popup or extension window without
  // visible tab UI. Do not apply keep-last-tab; let Chrome handle the close
  // normally.
  if (!tab_count.has_value()) {
    return false;
  }

  const bool need_keep =
      IsNeedKeep(tab_count.value(), KeepTabTrigger::kKeyboardShortcut);
  if (!need_keep) {
    return false;
  }

  ReplaceLastTab(hwnd);
  return true;
}

bool HandleOpenUrlNewTab(WPARAM wParam) {
  if (wParam == VK_RETURN && suppress_next_open_url_new_tab) {
    suppress_next_open_url_new_tab = false;
    return false;
  }

  int mode = config.GetOpenUrlNewTabMode();
  if (mode == 0 || wParam != VK_RETURN || IsKeyPressed(VK_MENU)) {
    return false;
  }

  if (config.IsNewTabDisable() &&
      IsOnNewTab(GetForegroundWindow(), config.GetDisableTabNames())) {
    return false;
  }

  if (!IsOmniboxFocused()) {
    return false;
  }

  if (mode == 1) {
    SendKey({VK_MENU, VK_RETURN});
  } else if (mode == 2) {
    SendKey({VK_SHIFT, VK_MENU, VK_RETURN});
  }
  return true;
}

void CALLBACK HomeRestoreTabTimerProc(HWND hwnd,
                                      UINT,
                                      UINT_PTR event_id,
                                      DWORD) {
  KillTimer(hwnd, event_id);
  if (home_restore_root != hwnd) {
    return;
  }
  auto tab = std::move(home_restore_tab);
  home_restore_root = nullptr;
  if (tab && GetForegroundWindow() == hwnd) {
    SelectTab(tab);
  }
}

bool HandleHomeNewTab(WPARAM wParam) {
  const int mode = config.GetHomeNewTabMode();
  if (mode == 0 || wParam != VK_HOME || !IsKeyPressed(VK_MENU) ||
      IsKeyPressed(VK_CONTROL) || IsKeyPressed(VK_SHIFT)) {
    return false;
  }

  HWND foreground = GetForegroundWindow();
  HWND root_owner = GetAncestor(foreground, GA_ROOTOWNER);
  HWND hwnd = root_owner ? root_owner : foreground;
  if (!hwnd || !FindTabCount(hwnd).has_value()) {
    return false;
  }

  if (config.IsNewTabDisable() &&
      IsOnNewTab(hwnd, config.GetDisableTabNames())) {
    return false;
  }

  Microsoft::WRL::ComPtr<IUIAutomationElement> prev_tab;
  if (mode == 2) {
    prev_tab = FindSelectedTab(hwnd);
  }

  ExecuteCommand(IDC_NEW_TAB, hwnd);
  ExecuteCommand(IDC_HOME, hwnd);

  if (mode == 2 && prev_tab) {
    if (home_restore_root) {
      KillTimer(home_restore_root, kHomeRestoreTabTimerId);
    }
    home_restore_root = hwnd;
    home_restore_tab = std::move(prev_tab);
    if (!SetTimer(hwnd, kHomeRestoreTabTimerId, 50, HomeRestoreTabTimerProc)) {
      home_restore_root = nullptr;
      home_restore_tab.Reset();
    }
  }
  return true;
}

// Keyboard handler for tab and bookmark operations
bool TabBookmarkKeyboardHandler(WPARAM wParam, LPARAM lParam) {
  // Only handle key down events
  if (lParam & 0x80000000) {
    return false;
  }

  // Keyboard tab switching or typing during the dwell window supersedes
  // hover intent.
  CancelHoverTabTimer();

  if (HandleKeepTab(wParam)) {
    return true;
  }

  if (HandleOpenUrlNewTab(wParam)) {
    return true;
  }

  if (HandleHomeNewTab(wParam)) {
    return true;
  }

  return false;
}

}  // namespace

void TabBookmark() {
  RegisterMouseHandler(TabBookmarkMouseHandler, HandlerPriority::kNormal);
  RegisterKeyboardHandler(TabBookmarkKeyboardHandler, HandlerPriority::kNormal);
}

void OpenInNewTab(HWND root, std::wstring text, bool background) {
  if (!root || text.empty()) {
    return;
  }
  StartNewTabNavigation(root, std::move(text),
                        background ? NewTabNavMode::kOmniboxBackground
                                   : NewTabNavMode::kOmniboxForeground);
}

POINT GetLastLButtonDownPoint() {
  return lbutton_down_point;
}
