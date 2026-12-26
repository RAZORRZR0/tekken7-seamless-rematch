// Included by imgui.h via -DIMGUI_USER_CONFIG. Failed ImGui asserts are logged to rematch_mod.log
// instead of calling abort(), which would kill the game. No __FILE__: it puts the builder's folder path in the DLL.
#pragma once
void ImAssertLog(const char* expr, const char* file, int line);
#define IM_ASSERT(_EXPR) ((_EXPR) ? (void)0 : ImAssertLog(#_EXPR, "imgui", __LINE__))
// The overlay is a checkbox and a status line. Dropping unused ImGui features also drops clipboard/ShellExecute
// imports and ~200 KB, both of which count against an unsigned DLL in AV heuristics.
#define IMGUI_DISABLE_DEMO_WINDOWS
#define IMGUI_DISABLE_DEBUG_TOOLS
#define IMGUI_DISABLE_WIN32_DEFAULT_CLIPBOARD_FUNCTIONS
#define IMGUI_DISABLE_WIN32_DEFAULT_IME_FUNCTIONS  // no text input in the overlay
#define IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS
#define IMGUI_DISABLE_FILE_FUNCTIONS  // IniFilename is NULL; nothing reads or writes files
