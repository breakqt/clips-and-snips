#pragma once
#include <windows.h>

// The clip browser: list, preview, trim and export. Runs until its window
// closes. An empty folder means the one in config.json.
int runBrowser(HINSTANCE inst, int show, const wchar_t* folder);
