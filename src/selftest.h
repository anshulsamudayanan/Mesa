#pragma once

#include "common.h"

#include <string>

namespace mesa {

// Returns 0 when every check passes. Writes selftest.txt and BMPs into outDir.
int RunSelfTest(const std::wstring& outDir, const std::wstring& videoPath);

}  // namespace mesa
