#include "ui_font.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>

#include "config.h"
#include "detours.h"
#include "utils.h"

namespace {

using SystemParametersInfoWFn = BOOL(WINAPI*)(UINT, UINT, PVOID, UINT);
using SystemParametersInfoForDpiFn =
    BOOL(WINAPI*)(UINT, UINT, PVOID, UINT, UINT);

SystemParametersInfoWFn RawSystemParametersInfoW = ::SystemParametersInfoW;
SystemParametersInfoForDpiFn RawSystemParametersInfoForDpi = nullptr;

void ScaleLogFontHeight(LOGFONTW& lf, int scale_pct) {
  if (lf.lfHeight == 0) {
    return;
  }
  const double scaled =
      static_cast<double>(lf.lfHeight) * (static_cast<double>(scale_pct) / 100.0);
  LONG h = static_cast<LONG>(std::lround(scaled));
  if (lf.lfHeight < 0) {
    h = std::clamp<LONG>(h, -72, -6);
  } else {
    h = std::clamp<LONG>(h, 6, 72);
  }
  lf.lfHeight = h;
}

void ApplyUiFontScaleToNonClientMetrics(UINT uiAction,
                                         UINT uiParam,
                                         PVOID pvParam) {
  if (uiAction != SPI_GETNONCLIENTMETRICS || !pvParam ||
      uiParam < sizeof(NONCLIENTMETRICSW)) {
    return;
  }
  const int scale_pct = config.GetUiFontScale();
  if (scale_pct == 100) {
    return;
  }
  auto* ncm = reinterpret_cast<NONCLIENTMETRICSW*>(pvParam);
  ScaleLogFontHeight(ncm->lfCaptionFont, scale_pct);
  ScaleLogFontHeight(ncm->lfSmCaptionFont, scale_pct);
  ScaleLogFontHeight(ncm->lfMenuFont, scale_pct);
  ScaleLogFontHeight(ncm->lfStatusFont, scale_pct);
  ScaleLogFontHeight(ncm->lfMessageFont, scale_pct);
}

BOOL WINAPI MySystemParametersInfoW(UINT uiAction,
                                    UINT uiParam,
                                    PVOID pvParam,
                                    UINT fWinIni) {
  const BOOL ok = RawSystemParametersInfoW(uiAction, uiParam, pvParam, fWinIni);
  if (ok) {
    ApplyUiFontScaleToNonClientMetrics(uiAction, uiParam, pvParam);
  }
  return ok;
}

BOOL WINAPI MySystemParametersInfoForDpi(UINT uiAction,
                                         UINT uiParam,
                                         PVOID pvParam,
                                         UINT fWinIni,
                                         UINT dpi) {
  const BOOL ok =
      RawSystemParametersInfoForDpi(uiAction, uiParam, pvParam, fWinIni, dpi);
  if (ok) {
    ApplyUiFontScaleToNonClientMetrics(uiAction, uiParam, pvParam);
  }
  return ok;
}

BOOL CALLBACK NotifySettingChangeProc(HWND hwnd, LPARAM lParam) {
  const DWORD target_pid = static_cast<DWORD>(lParam);
  DWORD pid = 0;
  ::GetWindowThreadProcessId(hwnd, &pid);
  if (pid == target_pid && IsChromeWindow(hwnd)) {
    ::PostMessageW(hwnd, WM_SETTINGCHANGE, SPI_SETNONCLIENTMETRICS, 0);
  }
  return TRUE;
}

}  // namespace

void UiFont() {
  HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
  if (!user32) {
    user32 = ::LoadLibraryW(L"user32.dll");
  }
  if (user32) {
    RawSystemParametersInfoForDpi =
        reinterpret_cast<SystemParametersInfoForDpiFn>(
            ::GetProcAddress(user32, "SystemParametersInfoForDpi"));
  }

  DetourTransactionBegin();
  DetourUpdateThread(::GetCurrentThread());
  DetourAttach(
      reinterpret_cast<PVOID*>(&RawSystemParametersInfoW),
      reinterpret_cast<PVOID>(MySystemParametersInfoW));
  if (RawSystemParametersInfoForDpi) {
    DetourAttach(
        reinterpret_cast<PVOID*>(&RawSystemParametersInfoForDpi),
        reinterpret_cast<PVOID>(MySystemParametersInfoForDpi));
  }
  const LONG status = DetourTransactionCommit();
  if (status != NO_ERROR) {
    DebugLog(L"UiFont hook failed: {}", status);
  }
}

void RefreshUiFont() {
  ::EnumWindows(NotifySettingChangeProc,
                static_cast<LPARAM>(::GetCurrentProcessId()));
}
