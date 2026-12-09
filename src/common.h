// LiteWall - shared helpers: Windows headers, a tiny COM smart pointer, logging.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <cstdint>
#include <string>
#include <utility>

namespace lw {

// Minimal intrusive COM pointer (avoids pulling in WRL/ATL).
template <class T>
class ComPtr {
public:
    ComPtr() = default;
    ComPtr(std::nullptr_t) {}
    ComPtr(const ComPtr& o) : p_(o.p_) { if (p_) p_->AddRef(); }
    ComPtr(ComPtr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    ~ComPtr() { Reset(); }
    ComPtr& operator=(const ComPtr& o) {
        if (this != &o) { if (o.p_) o.p_->AddRef(); Reset(); p_ = o.p_; }
        return *this;
    }
    ComPtr& operator=(ComPtr&& o) noexcept {
        if (this != &o) { Reset(); p_ = o.p_; o.p_ = nullptr; }
        return *this;
    }
    ComPtr& operator=(std::nullptr_t) { Reset(); return *this; }

    void Reset() { if (p_) { T* t = p_; p_ = nullptr; t->Release(); } }
    T* Get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    // Releases the current pointer and returns the address for an out-param.
    T** Put() { Reset(); return &p_; }
    void** PutVoid() { return reinterpret_cast<void**>(Put()); }

    template <class U>
    HRESULT As(ComPtr<U>& out) const {
        if (!p_) return E_POINTER;
        return p_->QueryInterface(__uuidof(U), out.PutVoid());
    }

private:
    T* p_ = nullptr;
};

// Debug logging via OutputDebugString (view with DebugView / a debugger).
// Compiled to a no-op unless LITEWALL_LOGGING is defined (Debug builds).
void Log(const wchar_t* fmt, ...);

// Process-wide flag: set when running in --window debug mode.
std::wstring ExeDirectory();
std::wstring AppDataDirectory();  // %APPDATA%\LiteWall (created on demand)

// Monotonic clock in seconds.
double NowSeconds();

}  // namespace lw
