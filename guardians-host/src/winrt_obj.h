// winrt_obj.h - a small framework for our WinRT objects with hand-written vtables (the console's interfaces have no public
// headers, and the public ones are easier to fill by slot). An object (WObject) is a set of interfaces (WIface: vtable,
// owner, IID) sharing one reference count; QueryInterface finds them by IID. A method is a plain function placed in its
// slot (6 + its index after IInspectable's six); a slot with no function yet gets a generated stub that logs
// "Interface slot N not implemented" and returns E_NOTIMPL. Every QueryInterface for an IID the object lacks is logged
// too: together they are the list of what the game still needs.
#pragma once
#include "host.h"
#include <winstring.h>
#include <eventtoken.h>
#include <vector>
#include <utility>
#include <mutex>

struct WObject;
struct WIface {
    void **vtbl;
    WObject *owner;
    const GUID *iid;
    const char *name;
};
struct WIfaceDesc {
    const char *name;                         // "ICoreWindow"
    GUID iid;
    int methods;                              // after IInspectable's six
    std::vector<std::pair<int, void *>> impl; // (method index from 0, function)
    void **vtbl = nullptr;                    // built at first use
};
struct WObject {
    volatile LONG refs = 1;
    const wchar_t *class_name = L"";
    bool any_iid = false;                     // statics that answer every interface asked with their one (offline stand-ins)
    std::vector<WIface *> ifaces;             // [0]: the default interface
    virtual ~WObject() { for (WIface *i : ifaces) delete i; }
};
WIface *wadd(WObject *o, WIfaceDesc &d);       // gives the object an interface
HRESULT wquery(WObject *o, REFIID iid, void **out);
inline WObject *wowner(void *iface) { return ((WIface *)iface)->owner; }
template <class T> T *wobj(void *iface) { return static_cast<T *>(((WIface *)iface)->owner); }
inline void *wdefault(WObject *o) { return o->ifaces[0]; }
ULONG waddref(WObject *o);
ULONG wrelease(WObject *o);
GUID wguid(const char *s);                     // "79b9d5f2-879e-4b89-b798-79e47598030c"
std::string wguid_str(const GUID &g);

// COM calls on objects we did not make (the game's): IUnknown slots 0-2, then the interface's own
static inline HRESULT com_qi(void *p, REFIID iid, void **out) {
    return ((HRESULT (STDMETHODCALLTYPE *)(void *, REFIID, void **))(*(void ***)p)[0])(p, iid, out);
}
static inline ULONG com_addref(void *p) { return ((ULONG (STDMETHODCALLTYPE *)(void *))(*(void ***)p)[1])(p); }
static inline ULONG com_release(void *p) { return ((ULONG (STDMETHODCALLTYPE *)(void *))(*(void ***)p)[2])(p); }
template <class R = HRESULT, class... A> static inline R com_call(void *p, int slot, A... a) {
    return ((R (STDMETHODCALLTYPE *)(void *, A...))(*(void ***)p)[slot])(p, a...);
}

// an event: handlers (delegates: IUnknown + Invoke(sender, args) at slot 3) by token
struct WEvent {
    std::vector<std::pair<int64_t, void *>> handlers;
    int64_t next = 1;
    SRWLOCK lock = SRWLOCK_INIT;
    HRESULT add(void *handler, EventRegistrationToken *token);
    HRESULT remove(EventRegistrationToken token);
    void invoke(void *sender, void *args);    // each handler's Invoke(sender, args)
};

// HSTRINGs through Windows' own combase
HSTRING hs_make(const wchar_t *s);
void hs_free(HSTRING h);
std::wstring hs_str(HSTRING h);

// the class registry (winrt.cpp)
typedef WObject *(*statics_fn)();              // a class's statics / factory object (made once)
void winrt_register(const wchar_t *name, statics_fn fn);
std::recursive_mutex &winrt_lock();            // held while statics are made (lazy singletons use it too)
