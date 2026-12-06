#ifndef CHROME_PLUS_SRC_RECYCLE_BIN_H_
#define CHROME_PLUS_SRC_RECYCLE_BIN_H_

#include <windows.h>

#include <string>

void RecycleBin();
void RefreshRecycleBin();
bool IsRecycleBinPopupOpen();
void RecordClosedTab(HWND chrome_root,
                     const std::wstring& title,
                     const std::wstring& url);

#endif  // CHROME_PLUS_SRC_RECYCLE_BIN_H_
