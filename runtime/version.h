/* PCX release version. Bump here only: the window title, the log, the exe's
 * file properties (runtime/pcx.rc) and the release zip (tools/package.ps1)
 * all read it.
 *   patch (0.1.x): bug fixes   minor (0.x.0): new features
 *   1.0.0: plays the games it supports with no known bugs */
#pragma once

#define PCX_VERSION_MAJOR 0
#define PCX_VERSION_MINOR 4
#define PCX_VERSION_PATCH 1

#define PCX_STR2(x) #x
#define PCX_STR(x) PCX_STR2(x)
#define PCX_VERSION PCX_STR(PCX_VERSION_MAJOR) "." PCX_STR(PCX_VERSION_MINOR) "." PCX_STR(PCX_VERSION_PATCH)
