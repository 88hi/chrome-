#ifndef CHROME_PLUS_SRC_TOPBAR_AUTOHIDE_H_
#define CHROME_PLUS_SRC_TOPBAR_AUTOHIDE_H_

#include <windows.h>

void TopBarAutoHide();
void RefreshTopBarAutoHide();
bool IsTopBarHiddenForWindow(HWND chrome_root);

#endif  // CHROME_PLUS_SRC_TOPBAR_AUTOHIDE_H_
