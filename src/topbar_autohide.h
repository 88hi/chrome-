#ifndef CHROME_PLUS_SRC_TOPBAR_AUTOHIDE_H_
#define CHROME_PLUS_SRC_TOPBAR_AUTOHIDE_H_

#include <windows.h>

void TopBarAutoHide();
void RefreshTopBarAutoHide();
bool IsTopBarHiddenForWindow(HWND chrome_root);
bool GetTopBarBaseFrameRect(HWND chrome_root, RECT* out_rect);

#endif  // CHROME_PLUS_SRC_TOPBAR_AUTOHIDE_H_
