#ifndef CHROME_PLUS_SRC_TOPBAR_AUTOHIDE_H_
#define CHROME_PLUS_SRC_TOPBAR_AUTOHIDE_H_

#include <windows.h>

void TopBarAutoHide();
void RefreshTopBarAutoHide();
bool IsTopBarHiddenForWindow(HWND chrome_root);
bool GetTopBarBaseFrameRect(HWND chrome_root, RECT* out_rect);
void NotifyTopBarPageExpand(HWND chrome_root);

#endif  // CHROME_PLUS_SRC_TOPBAR_AUTOHIDE_H_
