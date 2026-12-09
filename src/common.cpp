#include "common.h"

#include <shlobj.h>
#include <cstdarg>
#include <cwchar>

namespace lw {

void Log(const wchar_t* fmt, ...) {
#if defined(LITEWALL_LOGGING)
    wchar_t buf[1024];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, args);
    va_end(args);
    OutputDebugStringW(L"[LiteWall] ");
    OutputDebugStringW(buf);
    OutputDebugStringW(L"\n");
#else
    (void)fmt;
#endif
}

std::wstring ExeDirectory() {
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path, n);
    size_t slash = s.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : s.substr(0, slash);
}

std::wstring AppDataDirectory() {
    wchar_t* roaming = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &roaming)) && roaming) {
        dir = roaming;
        dir += L"\\LiteWall";
    }
    if (roaming) CoTaskMemFree(roaming);
    if (dir.empty()) dir = ExeDirectory();
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

double NowSeconds() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / static_cast<double>(freq.QuadPart);
}

}  // namespace lw
