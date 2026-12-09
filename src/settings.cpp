#include "settings.h"

#include <cwchar>
#include <cwctype>

namespace lw {

namespace {

constexpr wchar_t kSection[] = L"LiteWall";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"LiteWall";

std::wstring ReadString(const std::wstring& file, const wchar_t* key, const wchar_t* def) {
    wchar_t buf[MAX_PATH * 2] = {};
    GetPrivateProfileStringW(kSection, key, def, buf, static_cast<DWORD>(_countof(buf)), file.c_str());
    return buf;
}

int ReadInt(const std::wstring& file, const wchar_t* key, int def) {
    return static_cast<int>(GetPrivateProfileIntW(kSection, key, def, file.c_str()));
}

void WriteString(const std::wstring& file, const wchar_t* key, const std::wstring& v) {
    WritePrivateProfileStringW(kSection, key, v.c_str(), file.c_str());
}

void WriteInt(const std::wstring& file, const wchar_t* key, int v) {
    WriteString(file, key, std::to_wstring(v));
}

int Clamp(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

}  // namespace

std::wstring Settings::FilePath() { return AppDataDirectory() + L"\\settings.ini"; }

void Settings::Load() {
    const std::wstring f = FilePath();
    std::wstring src = ReadString(f, L"source", L"builtin");
    if (src == L"shader") source = SourceType::ShaderFile;
    else if (src == L"video") source = SourceType::Video;
    else source = SourceType::Builtin;
    builtinIndex = ReadInt(f, L"builtin", 0);
    path = ReadString(f, L"path", L"");
    fps = Clamp(ReadInt(f, L"fps", 30), 1, 240);
    paused = ReadInt(f, L"paused", 0) != 0;
    pauseOnBattery = ReadInt(f, L"pause_on_battery", 0) != 0;
    pauseOnMaximized = ReadInt(f, L"pause_on_maximized", 1) != 0;
    pauseOnFullscreen = ReadInt(f, L"pause_on_fullscreen", 1) != 0;
    renderScale = static_cast<float>(Clamp(ReadInt(f, L"render_scale_percent", 100), 25, 100)) / 100.0f;
    releaseAfterSeconds = Clamp(ReadInt(f, L"release_after_seconds", 30), 1, 86400);
    std::wstring fit = ReadString(f, L"video_fit", L"cover");
    videoFit = fit == L"contain" ? VideoFit::Contain
             : fit == L"stretch" ? VideoFit::Stretch : VideoFit::Cover;
    ecoQos = ReadInt(f, L"eco_qos", 1) != 0;
    watchdog = ReadInt(f, L"watchdog", 1) != 0;
    speed = static_cast<double>(Clamp(ReadInt(f, L"speed_percent", 100), 25, 200) / 25 * 25) / 100.0;
    recent.clear();
    for (size_t i = 0; i < kMaxRecent; ++i) {
        const std::wstring key = L"recent" + std::to_wstring(i);
        std::wstring e = ReadString(f, key.c_str(), L"");
        SourceType t;
        int b;
        std::wstring p;
        if (DecodeSource(e, t, b, p)) recent.push_back(e);
    }
    PushRecent();
}

std::wstring Settings::EncodeSource(SourceType type, int builtin, const std::wstring& p) {
    if (type == SourceType::Builtin) return L"builtin:" + std::to_wstring(builtin);
    return (type == SourceType::Video ? L"video:" : L"shader:") + p;
}

bool Settings::DecodeSource(const std::wstring& e, SourceType& type, int& builtin, std::wstring& p) {
    builtin = 0;
    p.clear();
    if (e.compare(0, 8, L"builtin:") == 0 && e.size() > 8) {
        type = SourceType::Builtin;
        builtin = _wtoi(e.c_str() + 8);
        return builtin >= 0;
    }
    if (e.compare(0, 7, L"shader:") == 0 && e.size() > 7) { type = SourceType::ShaderFile; p = e.substr(7); return true; }
    if (e.compare(0, 6, L"video:") == 0 && e.size() > 6) { type = SourceType::Video; p = e.substr(6); return true; }
    return false;
}

void Settings::PushRecent() {
    const std::wstring cur = EncodeSource(source, builtinIndex, path);
    for (size_t i = 0; i < recent.size(); ++i) {
        if (_wcsicmp(recent[i].c_str(), cur.c_str()) == 0) { recent.erase(recent.begin() + static_cast<long>(i)); break; }
    }
    recent.insert(recent.begin(), cur);
    if (recent.size() > kMaxRecent) recent.resize(kMaxRecent);
}

void Settings::Save() const {
    const std::wstring f = FilePath();
    if (GetFileAttributesW(f.c_str()) == INVALID_FILE_ATTRIBUTES) {
        // A UTF-16LE BOM makes WritePrivateProfileStringW store Unicode, so
        // paths with non-ASCII characters survive a round trip.
        HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            const unsigned char bom[2] = {0xFF, 0xFE};
            DWORD w = 0;
            WriteFile(h, bom, 2, &w, nullptr);
            CloseHandle(h);
        }
    }
    WriteString(f, L"source", source == SourceType::ShaderFile ? L"shader"
                            : source == SourceType::Video ? L"video" : L"builtin");
    WriteInt(f, L"builtin", builtinIndex);
    WriteString(f, L"path", path);
    WriteInt(f, L"fps", fps);
    WriteInt(f, L"paused", paused ? 1 : 0);
    WriteInt(f, L"pause_on_battery", pauseOnBattery ? 1 : 0);
    WriteInt(f, L"pause_on_maximized", pauseOnMaximized ? 1 : 0);
    WriteInt(f, L"pause_on_fullscreen", pauseOnFullscreen ? 1 : 0);
    WriteInt(f, L"render_scale_percent", static_cast<int>(renderScale * 100.0f + 0.5f));
    WriteInt(f, L"release_after_seconds", releaseAfterSeconds);
    WriteString(f, L"video_fit", videoFit == VideoFit::Contain ? L"contain"
                               : videoFit == VideoFit::Stretch ? L"stretch" : L"cover");
    WriteInt(f, L"eco_qos", ecoQos ? 1 : 0);
    WriteInt(f, L"watchdog", watchdog ? 1 : 0);
    WriteInt(f, L"speed_percent", static_cast<int>(speed * 100.0 + 0.5));
    for (size_t i = 0; i < kMaxRecent; ++i) {
        const std::wstring key = L"recent" + std::to_wstring(i);
        WriteString(f, key.c_str(), i < recent.size() ? recent[i] : std::wstring());
    }
}

bool IsAutostartEnabled() {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) {
        return false;
    }
    // Only count it as enabled if it points at this executable.
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return wcsstr(buf, exe) != nullptr || _wcsicmp(buf, exe) == 0 ||
           (buf[0] == L'"' && _wcsnicmp(buf + 1, exe, wcslen(exe)) == 0);
}

bool SetAutostart(bool enable) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                        nullptr) != ERROR_SUCCESS) {
        return false;
    }
    LSTATUS st;
    if (enable) {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring cmd = L"\"";
        cmd += exe;
        cmd += L"\"";
        st = RegSetValueExW(key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(cmd.c_str()),
                            static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        st = RegDeleteValueW(key, kRunValue);
        if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return st == ERROR_SUCCESS;
}

}  // namespace lw
