// Mesa - one-time migration of settings from the app's previous name.
// TEMPORARY: see migration.cpp for what it does and how to remove it.
#pragma once

#include "common.h"
#include "settings.h"

namespace mesa {

// Safe to call on every start: does nothing once migrated (or for new users).
// Must run before Settings::Load and before anything creates %APPDATA%\Mesa.
void MigrateFromOldName();

}  // namespace mesa
