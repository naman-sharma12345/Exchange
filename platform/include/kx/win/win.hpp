#pragma once
// Single entry point for <windows.h> so every translation unit sees the same macros.
// The build also defines these, so this only matters for tools that compile one file.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif

#include <windows.h>
