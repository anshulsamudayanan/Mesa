// LiteWall - UI Automation providers for the flyout, so Narrator and other
// assistive tools can read and operate every control.
//
// The tree: root (the flyout window) -> top-level controls, plus three groups
// (the wallpaper list and the two segmented controls) that contain their
// selectable items. UIAutomationCore.dll is loaded only when a UIA client asks
// for the root (WM_GETOBJECT with UiaRootObjectId); without a screen reader
// nothing here runs.
#include "flyout.h"

#include <oleauto.h>

#include <algorithm>
#include <climits>
#include <cwchar>
#include <uiautomation.h>

namespace lw {

void FlyoutPostActivate(HWND wnd, int controlId);   // flyout.cpp

namespace {

using UiaReturnRawElementProviderFn = LRESULT(WINAPI*)(HWND, WPARAM, LPARAM, IRawElementProviderSimple*);
using UiaHostProviderFromHwndFn = HRESULT(WINAPI*)(HWND, IRawElementProviderSimple**);
using UiaRaiseAutomationEventFn = HRESULT(WINAPI*)(IRawElementProviderSimple*, EVENTID);
using UiaRaisePropertyChangedFn = HRESULT(WINAPI*)(IRawElementProviderSimple*, PROPERTYID, VARIANT, VARIANT);
using UiaDisconnectProviderFn = HRESULT(WINAPI*)(IRawElementProviderSimple*);

struct UiaApi {
    bool loaded = false;
    UiaReturnRawElementProviderFn returnProvider = nullptr;
    UiaHostProviderFromHwndFn hostFromHwnd = nullptr;
    UiaRaiseAutomationEventFn raiseEvent = nullptr;
    UiaRaisePropertyChangedFn raiseProperty = nullptr;
    UiaDisconnectProviderFn disconnect = nullptr;   // Windows 8+
} g_uia;

template <class T>
T UiaProc(HMODULE m, const char* name) {
    return reinterpret_cast<T>(reinterpret_cast<void*>(GetProcAddress(m, name)));
}

bool LoadUia() {
    if (g_uia.loaded) return g_uia.returnProvider != nullptr;
    g_uia.loaded = true;
    HMODULE m = LoadLibraryExW(L"UIAutomationCore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) return false;
    g_uia.returnProvider = UiaProc<UiaReturnRawElementProviderFn>(m, "UiaReturnRawElementProvider");
    g_uia.hostFromHwnd = UiaProc<UiaHostProviderFromHwndFn>(m, "UiaHostProviderFromHwnd");
    g_uia.raiseEvent = UiaProc<UiaRaiseAutomationEventFn>(m, "UiaRaiseAutomationEvent");
    g_uia.raiseProperty = UiaProc<UiaRaisePropertyChangedFn>(m, "UiaRaiseAutomationPropertyChangedEvent");
    g_uia.disconnect = UiaProc<UiaDisconnectProviderFn>(m, "UiaDisconnectProvider");
    if (!g_uia.returnProvider || !g_uia.hostFromHwnd || !g_uia.raiseEvent || !g_uia.raiseProperty) {
        g_uia.returnProvider = nullptr;
        return false;
    }
    return true;
}

VARIANT VarBool(bool b) { VARIANT v; VariantInit(&v); v.vt = VT_BOOL; v.boolVal = b ? VARIANT_TRUE : VARIANT_FALSE; return v; }
VARIANT VarI4(int i) { VARIANT v; VariantInit(&v); v.vt = VT_I4; v.lVal = i; return v; }
VARIANT VarR8(double d) { VARIANT v; VariantInit(&v); v.vt = VT_R8; v.dblVal = d; return v; }

// Element ids: 0 = root, > 0 = control id, < 0 = group (-Flyout::Group).
constexpr int kRootId = 0;

}  // namespace

class UiaElement;

struct UiaOwner {
    Flyout* flyout = nullptr;   // null once the window is gone
    HWND wnd = nullptr;
    LONG refs = 1;               // 1 for the flyout, 1 per live element
    std::vector<UiaElement*> cache;
    void AddRef() { ++refs; }
    void Release() { if (--refs == 0) delete this; }
    UiaElement* Get(int id);     // cached, not AddRef'd
};

class UiaElement final : public IRawElementProviderSimple,
                         public IRawElementProviderFragment,
                         public IRawElementProviderFragmentRoot,
                         public IInvokeProvider,
                         public IToggleProvider,
                         public ISelectionItemProvider,
                         public ISelectionProvider,
                         public IRangeValueProvider {
public:
    UiaElement(UiaOwner* owner, int id) : owner_(owner), id_(id) { owner_->AddRef(); }
    int Id() const { return id_; }

    // ---- IUnknown ----
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        const Flyout::Control* c = Ctl();
        const Flyout::Kind k = c ? c->kind : Flyout::Kind::Group;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IRawElementProviderSimple)) {
            *out = static_cast<IRawElementProviderSimple*>(this);
        } else if (riid == __uuidof(IRawElementProviderFragment)) {
            *out = static_cast<IRawElementProviderFragment*>(this);
        } else if (riid == __uuidof(IRawElementProviderFragmentRoot) && id_ == kRootId) {
            *out = static_cast<IRawElementProviderFragmentRoot*>(this);
        } else if (riid == __uuidof(IInvokeProvider) && c && IsInvoke(k)) {
            *out = static_cast<IInvokeProvider*>(this);
        } else if (riid == __uuidof(IToggleProvider) && c && k == Flyout::Kind::Switch) {
            *out = static_cast<IToggleProvider*>(this);
        } else if (riid == __uuidof(ISelectionItemProvider) && c && IsSelectable(k)) {
            *out = static_cast<ISelectionItemProvider*>(this);
        } else if (riid == __uuidof(ISelectionProvider) && id_ < 0) {
            *out = static_cast<ISelectionProvider*>(this);
        } else if (riid == __uuidof(IRangeValueProvider) && c && k == Flyout::Kind::Slider) {
            *out = static_cast<IRangeValueProvider*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG r = InterlockedDecrement(&refs_);
        if (r == 0) { owner_->Release(); delete this; }
        return static_cast<ULONG>(r);
    }

    // ---- IRawElementProviderSimple ----
    HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* r) override {
        if (!r) return E_POINTER;
        *r = static_cast<ProviderOptions>(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID pattern, IUnknown** r) override {
        if (!r) return E_POINTER;
        *r = nullptr;
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        const Flyout::Control* c = Ctl();
        const Flyout::Kind k = c ? c->kind : Flyout::Kind::Group;
        IUnknown* p = nullptr;
        if (pattern == UIA_InvokePatternId && c && IsInvoke(k)) p = static_cast<IInvokeProvider*>(this);
        else if (pattern == UIA_TogglePatternId && c && k == Flyout::Kind::Switch) p = static_cast<IToggleProvider*>(this);
        else if (pattern == UIA_SelectionItemPatternId && c && IsSelectable(k)) p = static_cast<ISelectionItemProvider*>(this);
        else if (pattern == UIA_SelectionPatternId && id_ < 0) p = static_cast<ISelectionProvider*>(this);
        else if (pattern == UIA_RangeValuePatternId && c && k == Flyout::Kind::Slider) p = static_cast<IRangeValueProvider*>(this);
        if (p) { p->AddRef(); *r = p; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID prop, VARIANT* r) override {
        if (!r) return E_POINTER;
        VariantInit(r);
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        Flyout* f = owner_->flyout;
        const Flyout::Control* c = Ctl();
        switch (prop) {
            case UIA_ControlTypePropertyId: *r = VarI4(ControlType()); break;
            case UIA_NamePropertyId: {
                std::wstring name;
                if (id_ == kRootId) name = L"LiteWall";
                else if (id_ < 0) name = Flyout::GroupName(-id_);
                else if (c) name = f->AccessibleName(*c);
                r->vt = VT_BSTR;
                r->bstrVal = SysAllocString(name.c_str());
                break;
            }
            case UIA_AutomationIdPropertyId: {
                wchar_t buf[32];
                swprintf(buf, 32, id_ == kRootId ? L"flyout" : (id_ < 0 ? L"group%d" : L"control%d"), id_ < 0 ? -id_ : id_);
                r->vt = VT_BSTR;
                r->bstrVal = SysAllocString(buf);
                break;
            }
            case UIA_HelpTextPropertyId:
                if (c && c->kind == Flyout::Kind::Switch) {
                    static const wchar_t* const hints[3] = {L"Saves power when unplugged",
                                                            L"Games, videos and maximized windows",
                                                            L"Launch quietly to the tray"};
                    r->vt = VT_BSTR;
                    r->bstrVal = SysAllocString(hints[c->value % 3]);
                }
                break;
            case UIA_LocalizedControlTypePropertyId:
                if (c && c->kind == Flyout::Kind::Switch) {
                    r->vt = VT_BSTR;
                    r->bstrVal = SysAllocString(L"toggle switch");
                }
                break;
            case UIA_IsKeyboardFocusablePropertyId: *r = VarBool(c != nullptr); break;
            case UIA_HasKeyboardFocusPropertyId: *r = VarBool(c != nullptr && FocusedId() == id_); break;
            case UIA_IsEnabledPropertyId: *r = VarBool(true); break;
            default: break;   // VT_EMPTY: UIA uses the default / host value
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** r) override {
        if (!r) return E_POINTER;
        *r = nullptr;
        if (id_ == kRootId && owner_->wnd && g_uia.hostFromHwnd) return g_uia.hostFromHwnd(owner_->wnd, r);
        return S_OK;
    }

    // ---- IRawElementProviderFragment ----
    HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection dir, IRawElementProviderFragment** r) override {
        if (!r) return E_POINTER;
        *r = nullptr;
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        int target = INT_MIN;
        if (dir == NavigateDirection_Parent) {
            if (id_ != kRootId) target = ParentOf(id_);
        } else if (dir == NavigateDirection_FirstChild || dir == NavigateDirection_LastChild) {
            const std::vector<int> kids = ChildrenOf(id_);
            if (!kids.empty()) target = dir == NavigateDirection_FirstChild ? kids.front() : kids.back();
        } else if (id_ != kRootId) {
            const std::vector<int> sib = ChildrenOf(ParentOf(id_));
            for (size_t i = 0; i < sib.size(); ++i) {
                if (sib[i] != id_) continue;
                if (dir == NavigateDirection_NextSibling && i + 1 < sib.size()) target = sib[i + 1];
                if (dir == NavigateDirection_PreviousSibling && i > 0) target = sib[i - 1];
            }
        }
        if (target != INT_MIN) {
            UiaElement* e = owner_->Get(target);
            if (e) { e->AddRef(); *r = static_cast<IRawElementProviderFragment*>(e); }
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** r) override {
        if (!r) return E_POINTER;
        *r = nullptr;
        if (id_ == kRootId) return S_OK;   // the host window supplies the root's id
        SAFEARRAY* sa = SafeArrayCreateVector(VT_I4, 0, 2);
        if (!sa) return E_OUTOFMEMORY;
        LONG idx = 0;
        int v = UiaAppendRuntimeId;
        SafeArrayPutElement(sa, &idx, &v);
        idx = 1;
        v = id_ < 0 ? 1000 - id_ : id_;
        SafeArrayPutElement(sa, &idx, &v);
        *r = sa;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect* r) override {
        if (!r) return E_POINTER;
        *r = UiaRect{0, 0, 0, 0};
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (id_ == kRootId) return S_OK;   // host window provides it
        RECT b{};
        bool any = false;
        for (const Flyout::Control& c : owner_->flyout->Controls()) {
            if (c.id != id_ && !(id_ < 0 && c.group == -id_)) continue;
            const RECT cr = owner_->flyout->ControlScreenRect(c);
            if (!any) { b = cr; any = true; }
            else { UnionRect(&b, &b, &cr); }
        }
        if (any) {
            r->left = b.left;
            r->top = b.top;
            r->width = b.right - b.left;
            r->height = b.bottom - b.top;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** r) override {
        if (!r) return E_POINTER;
        *r = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetFocus() override {
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        const int index = IndexOf(id_);
        if (index >= 0) owner_->flyout->SetFocus(index, true);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** r) override {
        if (!r) return E_POINTER;
        *r = nullptr;
        UiaElement* root = owner_->Get(kRootId);
        if (root) { root->AddRef(); *r = static_cast<IRawElementProviderFragmentRoot*>(root); }
        return S_OK;
    }

    // ---- IRawElementProviderFragmentRoot ----
    HRESULT STDMETHODCALLTYPE ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** r) override {
        if (!r) return E_POINTER;
        *r = nullptr;
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        for (const Flyout::Control& c : owner_->flyout->Controls()) {
            const RECT cr = owner_->flyout->ControlScreenRect(c);
            if (x >= cr.left && x < cr.right && y >= cr.top && y < cr.bottom) {
                UiaElement* e = owner_->Get(c.id);
                if (e) { e->AddRef(); *r = static_cast<IRawElementProviderFragment*>(e); }
                return S_OK;
            }
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFocus(IRawElementProviderFragment** r) override {
        if (!r) return E_POINTER;
        *r = nullptr;
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        const int id = FocusedId();
        if (id > 0) {
            UiaElement* e = owner_->Get(id);
            if (e) { e->AddRef(); *r = static_cast<IRawElementProviderFragment*>(e); }
        }
        return S_OK;
    }

    // ---- IInvokeProvider ----
    HRESULT STDMETHODCALLTYPE Invoke() override { return Activate(); }

    // ---- IToggleProvider ----
    HRESULT STDMETHODCALLTYPE Toggle() override { return Activate(); }
    HRESULT STDMETHODCALLTYPE get_ToggleState(ToggleState* r) override {
        if (!r) return E_POINTER;
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        const Flyout::Control* c = Ctl();
        *r = c && owner_->flyout->IsToggledOn(*c) ? ToggleState_On : ToggleState_Off;
        return S_OK;
    }

    // ---- ISelectionItemProvider ----
    HRESULT STDMETHODCALLTYPE Select() override {
        BOOL sel = FALSE;
        get_IsSelected(&sel);
        return sel ? S_OK : Activate();
    }
    HRESULT STDMETHODCALLTYPE AddToSelection() override { return Select(); }
    HRESULT STDMETHODCALLTYPE RemoveFromSelection() override {
        BOOL sel = FALSE;
        get_IsSelected(&sel);
        return sel ? static_cast<HRESULT>(UIA_E_INVALIDOPERATION) : S_OK;   // one item is always selected
    }
    HRESULT STDMETHODCALLTYPE get_IsSelected(BOOL* r) override {
        if (!r) return E_POINTER;
        *r = FALSE;
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        const Flyout::Control* c = Ctl();
        *r = c && owner_->flyout->IsSelected(*c) ? TRUE : FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_SelectionContainer(IRawElementProviderSimple** r) override {
        if (!r) return E_POINTER;
        *r = nullptr;
        const Flyout::Control* c = Ctl();
        if (c && c->group != Flyout::kGroupNone) {
            UiaElement* g = owner_->Get(-c->group);
            if (g) { g->AddRef(); *r = static_cast<IRawElementProviderSimple*>(g); }
        }
        return S_OK;
    }

    // ---- ISelectionProvider (groups) ----
    HRESULT STDMETHODCALLTYPE GetSelection(SAFEARRAY** r) override {
        if (!r) return E_POINTER;
        *r = nullptr;
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        std::vector<UiaElement*> sel;
        for (const Flyout::Control& c : owner_->flyout->Controls()) {
            if (c.group == -id_ && owner_->flyout->IsSelected(c)) {
                if (UiaElement* e = owner_->Get(c.id)) sel.push_back(e);
            }
        }
        SAFEARRAY* sa = SafeArrayCreateVector(VT_UNKNOWN, 0, static_cast<ULONG>(sel.size()));
        if (!sa) return E_OUTOFMEMORY;
        for (size_t i = 0; i < sel.size(); ++i) {
            LONG idx = static_cast<LONG>(i);
            SafeArrayPutElement(sa, &idx, static_cast<IUnknown*>(static_cast<IRawElementProviderSimple*>(sel[i])));
        }
        *r = sa;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_CanSelectMultiple(BOOL* r) override {
        if (!r) return E_POINTER;
        *r = FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_IsSelectionRequired(BOOL* r) override {
        if (!r) return E_POINTER;
        *r = TRUE;
        return S_OK;
    }

    // ---- IRangeValueProvider (speed slider) ----
    HRESULT STDMETHODCALLTYPE SetValue(double v) override {
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (v < 0.25 || v > 2.0) return E_INVALIDARG;
        owner_->flyout->SetSpeedFromUia(v);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Value(double* r) override {
        if (!r) return E_POINTER;
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        *r = owner_->flyout->SpeedValue();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_IsReadOnly(BOOL* r) override { if (!r) return E_POINTER; *r = FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Maximum(double* r) override { if (!r) return E_POINTER; *r = 2.0; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Minimum(double* r) override { if (!r) return E_POINTER; *r = 0.25; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_LargeChange(double* r) override { if (!r) return E_POINTER; *r = 0.25; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_SmallChange(double* r) override { if (!r) return E_POINTER; *r = 0.25; return S_OK; }

private:
    ~UiaElement() = default;

    bool Alive() const { return owner_->flyout != nullptr && owner_->wnd != nullptr; }

    const Flyout::Control* Ctl() const {
        if (id_ <= 0 || !owner_->flyout) return nullptr;
        for (const Flyout::Control& c : owner_->flyout->Controls()) {
            if (c.id == id_) return &c;
        }
        return nullptr;
    }
    int IndexOf(int id) const {
        if (!owner_->flyout) return -1;
        const std::vector<Flyout::Control>& cs = owner_->flyout->Controls();
        for (size_t i = 0; i < cs.size(); ++i) {
            if (cs[i].id == id) return static_cast<int>(i);
        }
        return -1;
    }
    int FocusedId() const {
        if (!owner_->flyout) return -1;
        const int f = owner_->flyout->FocusedIndex();
        const std::vector<Flyout::Control>& cs = owner_->flyout->Controls();
        return f >= 0 && f < static_cast<int>(cs.size()) ? cs[static_cast<size_t>(f)].id : -1;
    }
    static bool IsInvoke(Flyout::Kind k) {
        return k == Flyout::Kind::PauseButton || k == Flyout::Kind::Link || k == Flyout::Kind::AddTile ||
               k == Flyout::Kind::IconButton;
    }
    static bool IsSelectable(Flyout::Kind k) { return k == Flyout::Kind::Tile || k == Flyout::Kind::Segment; }

    int ControlType() const {
        if (id_ == kRootId) return UIA_PaneControlTypeId;
        if (id_ < 0) return -id_ == Flyout::kGroupTiles ? UIA_ListControlTypeId : UIA_GroupControlTypeId;
        const Flyout::Control* c = Ctl();
        if (!c) return UIA_CustomControlTypeId;
        switch (c->kind) {
            case Flyout::Kind::Link: return UIA_HyperlinkControlTypeId;
            case Flyout::Kind::Tile: return UIA_ListItemControlTypeId;
            case Flyout::Kind::Segment: return UIA_RadioButtonControlTypeId;
            case Flyout::Kind::Slider: return UIA_SliderControlTypeId;
            default: return UIA_ButtonControlTypeId;   // buttons and the toggle switches
        }
    }

    std::vector<int> ChildrenOf(int id) const {
        std::vector<int> out;
        if (!owner_->flyout || id > 0) return out;
        for (const Flyout::Control& c : owner_->flyout->Controls()) {
            if (id == kRootId) {
                if (c.group == Flyout::kGroupNone) out.push_back(c.id);
                else if (std::find(out.begin(), out.end(), -c.group) == out.end()) out.push_back(-c.group);
            } else if (c.group == -id) {
                out.push_back(c.id);
            }
        }
        return out;
    }
    int ParentOf(int id) const {
        if (id <= 0) return kRootId;
        const Flyout::Control* c = nullptr;
        for (const Flyout::Control& x : owner_->flyout->Controls()) {
            if (x.id == id) c = &x;
        }
        return c && c->group != Flyout::kGroupNone ? -c->group : kRootId;
    }

    HRESULT Activate() {
        if (!Alive()) return UIA_E_ELEMENTNOTAVAILABLE;
        // Run on the flyout's own message loop, not inside the UIA call: some
        // actions open menus or dialogs.
        FlyoutPostActivate(owner_->wnd, id_);
        return S_OK;
    }

    UiaOwner* owner_;
    int id_;
    LONG refs_ = 1;
};

UiaElement* UiaOwner::Get(int id) {
    for (UiaElement* e : cache) {
        if (e->Id() == id) return e;
    }
    if (!flyout) return nullptr;
    UiaElement* e = new UiaElement(this, id);   // the cache holds this reference
    cache.push_back(e);
    return e;
}

// =============================================================================
// Hooks called by flyout.cpp
// =============================================================================

LRESULT FlyoutUiaGetObject(Flyout* f, HWND wnd, WPARAM wp, LPARAM lp, UiaElement** root, UiaOwner** owner) {
    if (static_cast<LONG>(lp) != UiaRootObjectId) return DefWindowProcW(wnd, WM_GETOBJECT, wp, lp);
    if (!LoadUia()) return DefWindowProcW(wnd, WM_GETOBJECT, wp, lp);
    if (!*owner) {
        *owner = new UiaOwner();
        (*owner)->flyout = f;
        (*owner)->wnd = wnd;
    }
    *root = (*owner)->Get(kRootId);
    return g_uia.returnProvider(wnd, wp, lp, static_cast<IRawElementProviderSimple*>(*root));
}

void FlyoutUiaShutdown(HWND wnd, UiaElement** root, UiaOwner** owner) {
    if (*owner) {
        UiaOwner* o = *owner;
        if (g_uia.disconnect) {
            for (UiaElement* e : o->cache) g_uia.disconnect(static_cast<IRawElementProviderSimple*>(e));
        }
        o->flyout = nullptr;
        o->wnd = nullptr;
        std::vector<UiaElement*> cache;
        cache.swap(o->cache);
        for (UiaElement* e : cache) e->Release();
        o->Release();   // the flyout's reference; clients may still hold elements
        // Tell UIA the window no longer provides anything.
        if (g_uia.returnProvider) g_uia.returnProvider(wnd, 0, 0, nullptr);
    }
    *owner = nullptr;
    *root = nullptr;
}

namespace {
UiaElement* Lookup(UiaOwner* owner, int controlId) {
    if (!owner || !owner->flyout || !g_uia.raiseEvent) return nullptr;
    return owner->Get(controlId);
}
}  // namespace

void FlyoutUiaRaiseFocus(UiaOwner* owner, int controlId) {
    if (UiaElement* e = Lookup(owner, controlId)) {
        g_uia.raiseEvent(static_cast<IRawElementProviderSimple*>(e), UIA_AutomationFocusChangedEventId);
    }
}

void FlyoutUiaRaiseToggle(UiaOwner* owner, int controlId, bool on) {
    if (UiaElement* e = Lookup(owner, controlId)) {
        g_uia.raiseProperty(static_cast<IRawElementProviderSimple*>(e), UIA_ToggleToggleStatePropertyId,
                            VarI4(on ? ToggleState_Off : ToggleState_On), VarI4(on ? ToggleState_On : ToggleState_Off));
    }
}

void FlyoutUiaRaiseValue(UiaOwner* owner, int controlId, double oldV, double newV) {
    if (UiaElement* e = Lookup(owner, controlId)) {
        g_uia.raiseProperty(static_cast<IRawElementProviderSimple*>(e), UIA_RangeValueValuePropertyId, VarR8(oldV),
                            VarR8(newV));
    }
}

void FlyoutUiaRaiseSelected(UiaOwner* owner, int controlId) {
    if (UiaElement* e = Lookup(owner, controlId)) {
        g_uia.raiseEvent(static_cast<IRawElementProviderSimple*>(e), UIA_SelectionItem_ElementSelectedEventId);
    }
}

void FlyoutUiaRaiseName(UiaOwner* owner, int controlId) {
    if (UiaElement* e = Lookup(owner, controlId)) {
        VARIANT empty;
        VariantInit(&empty);
        VARIANT name;
        VariantInit(&name);
        if (Flyout* f = owner->flyout) {
            for (const Flyout::Control& c : f->Controls()) {
                if (c.id == controlId) {
                    name.vt = VT_BSTR;
                    name.bstrVal = SysAllocString(f->AccessibleName(c).c_str());
                }
            }
        }
        g_uia.raiseProperty(static_cast<IRawElementProviderSimple*>(e), UIA_NamePropertyId, empty, name);
        VariantClear(&name);
    }
}

}  // namespace lw
