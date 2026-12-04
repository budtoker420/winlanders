// SPDX-License-Identifier: GPL-2.0-or-later
// Winlanders release version. Bump here only: the window title, the log and the exe's file
// properties (runtime/assets/winlanders.rc) all read it.
//   patch (0.1.x): bug fixes   minor (0.x.0): new features   1.0.0: whole game, no known bugs
#pragma once

#define WL_VERSION_MAJOR 0
#define WL_VERSION_MINOR 8
#define WL_VERSION_PATCH 0

#define WL_STR2(x) #x
#define WL_STR(x) WL_STR2(x)
#ifdef WL_HIGHFPS
#define WL_VERSION_SUFFIX "-highfps"
#else
#define WL_VERSION_SUFFIX ""
#endif
#define WL_VERSION WL_STR(WL_VERSION_MAJOR) "." WL_STR(WL_VERSION_MINOR) "." WL_STR(WL_VERSION_PATCH) WL_VERSION_SUFFIX
