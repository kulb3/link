// Link
#pragma once

// The file and product version in app.rc and the installer. installer\build-installer.ps1 reads the
// LINK_VERSION define and checks Link.exe against it.
#define LINK_VERSION "1.0.1"
#define LINK_VERSION_NUMBERS 1, 0, 0, 0

// The Git commit the binary was built from (build.ps1 writes build\gen\source_commit.h; "-dirty" when the
// tree had uncommitted changes). Logged at startup, so a log or diagnostics ZIP names its exact source.
#ifndef RC_INVOKED // the resource compiler does not know __has_include
#if __has_include("source_commit.h")
#include "source_commit.h"
#endif
#endif
#ifndef LINK_SOURCE_COMMIT
#define LINK_SOURCE_COMMIT "unknown"
#endif
