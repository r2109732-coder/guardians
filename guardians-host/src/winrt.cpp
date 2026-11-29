// winrt.cpp - our WinRT classes by name: the console's platform classes the game activates (app model, window, input,
// users, storage, networking...). Each class registers its statics / factory object (appmodel.cpp, ...); until a class
// is written its activation goes to Windows' own (modules.cpp logs each one: that log is the list of classes to write).
#include "winrt_obj.h"
#include <map>
#include <mutex>
#include <string>

static std::map<std::wstring, statics_fn> &registry() { static std::map<std::wstring, statics_fn> m; return m; }
static std::map<std::wstring, WObject *> &made() { static std::map<std::wstring, WObject *> m; return m; }
void winrt_register(const wchar_t *name, statics_fn fn) { registry()[name] = fn; }

// activations come from many threads at once: the registry and the statics made are under one lock (recursive: a
// class's statics may activate another class)
std::recursive_mutex &winrt_lock() { static std::recursive_mutex m; return m; }
void *winrt_factory(const wchar_t *name, const GUID &iid, HRESULT *hr) {
    if (!name) return NULL;
    std::lock_guard<std::recursive_mutex> g(winrt_lock());
    auto it = registry().find(name);
    if (it == registry().end()) return NULL;
    WObject *&o = made()[name];
    if (!o) o = it->second();
    void *out = NULL;
    *hr = wquery(o, iid, &out);
    if (FAILED(*hr)) {
        hlog("activation: %s has no factory interface {%s}", narrow(name).c_str(), wguid_str(iid).c_str());
        return NULL;
    }
    return out;
}
