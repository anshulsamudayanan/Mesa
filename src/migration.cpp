// =============================================================================
// MIGRATION FROM "LiteWall" (versions up to 1.0.x)  --  REMOVE IN A LATER VERSION
// =============================================================================
// The app was renamed from LiteWall to Mesa. On first start this moves:
//   - %APPDATA%\LiteWall -> %APPDATA%\Mesa (settings, thumbnails), renaming the
//     INI section [LiteWall] to [Mesa] and dropping the stale shader cache;
//   - the HKCU ...\Run "LiteWall" value -> a "Mesa" value for this exe.
// This file is the only place (besides CHANGELOG history) that still uses the
// old name. To remove the migration: delete this file and migration.h, the
// call in main.cpp, and the entry in CMakeLists.txt.
#include "migration.h"

#include <shlobj.h>

#include <string>
#include <vector>

namespace mesa {

namespace {

constexpr wchar_t kOldFolder[] = L"\\LiteWall";
constexpr wchar_t kNewFolder[] = L"\\Mesa";
constexpr wchar_t kOldRunValue[] = L"LiteWall";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

std::wstring RoamingAppData() {
    PWSTR p = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) dir = p;
    CoTaskMemFree(p);
    return dir;
}

bool IsDirectory(const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// settings.ini is UTF-16LE (with BOM); rename its section header.
void RenameIniSection(const std::wstring& file) {
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    std::vector<wchar_t> buf;
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart > 2 && size.QuadPart < (1 << 20);
    if (ok) {
        buf.resize(static_cast<size_t>(size.QuadPart) / sizeof(wchar_t));
        DWORD read = 0;
        ok = ReadFile(h, buf.data(), static_cast<DWORD>(buf.size() * sizeof(wchar_t)), &read, nullptr) &&
             read == buf.size() * sizeof(wchar_t);
    }
    CloseHandle(h);
    if (!ok || buf.empty() || buf[0] != 0xFEFF) return;
    std::wstring text(buf.begin(), buf.end());
    const size_t pos = text.find(L"[LiteWall]");
    if (pos == std::wstring::npos) return;
    text.replace(pos, 10, L"[Mesa]");
    h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, text.data(), static_cast<DWORD>(text.size() * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(h);
}

// The shader cache key includes the app's cache tag, which changed: old
// entries would never be hit again, so delete them.
void ClearDirectoryFiles(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

void MigrateFolder() {
    const std::wstring base = RoamingAppData();
    if (base.empty()) return;
    const std::wstring oldDir = base + kOldFolder, newDir = base + kNewFolder;
    if (!IsDirectory(oldDir) || GetFileAttributesW(newDir.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    if (!MoveFileExW(oldDir.c_str(), newDir.c_str(), 0)) return;   // same volume: a rename
    RenameIniSection(newDir + L"\\settings.ini");
    ClearDirectoryFiles(newDir + L"\\cache");
}

void MigrateAutostart() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key) != ERROR_SUCCESS) return;
    const bool hadOld = RegQueryValueExW(key, kOldRunValue, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    if (hadOld) RegDeleteValueW(key, kOldRunValue);
    RegCloseKey(key);
    // Same setting, now pointing at this executable under the new value name.
    if (hadOld) SetAutostart(true);
}

}  // namespace

void MigrateFromOldName() {
    MigrateFolder();
    MigrateAutostart();
}

}  // namespace mesa
