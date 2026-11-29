// xbox_live.cpp - the console's Xbox Live configuration and secure-networking templates, from the game's manifest:
// Windows.Xbox.Services.XboxLiveConfiguration (TitleId, PrimaryServiceConfigId, SandboxId "RETAIL") and
// Windows.Xbox.Networking.SecureDeviceAssociationTemplate (its templates and socket descriptions; the network
// features themselves are offline here: associations, certificates and subscriptions are not available).
#include "winrt_coll.h"
#include <mutex>

struct SocketDesc { std::wstring name; bool tcp = false; uint16_t port = 0; };
struct TemplateDesc { std::wstring name, initiator, acceptor; };
static std::vector<SocketDesc> g_sockets;
static std::vector<TemplateDesc> g_templates;
static std::wstring g_title_id, g_scid;

static std::wstring attr(const std::string &tag, const char *k) {
    std::string key = std::string(" ") + k + "=\"";
    size_t p = tag.find(key);
    if (p == std::string::npos) return L"";
    p += key.size();
    return widen(tag.substr(p, tag.find('"', p) - p));
}
static void read_manifest_once();
static void read_manifest() {
    // no std::call_once (its thread-local state sits inside the game's TLS block): a static's initializer runs once
    static const bool done = (read_manifest_once(), true);
    (void)done;
}
static void read_manifest_once() {
    {
        std::wstring path = g_game + L"Mount\\AppxManifest.xml";
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        std::string x;
        if (f != INVALID_HANDLE_VALUE) {
            x.resize(GetFileSize(f, NULL));
            DWORD got = 0;
            ReadFile(f, &x[0], (DWORD)x.size(), &got, NULL);
            x.resize(got);
            CloseHandle(f);
        }
        auto tags = [&](const char *name, auto fn) {
            std::string open = std::string("<") + name + " ";
            for (size_t p = x.find(open); p != std::string::npos; p = x.find(open, p + 1)) fn(x.substr(p, x.find('>', p) - p));
        };
        tags("mx:XboxLive", [&](const std::string &t) { g_title_id = attr(t, "TitleId"); g_scid = attr(t, "PrimaryServiceConfigId"); });
        tags("mx:SocketDescription", [&](const std::string &t) {
            SocketDesc s;
            s.name = attr(t, "Name");
            s.tcp = !_wcsicmp(attr(t, "SecureIpProtocol").c_str(), L"Tcp");
            s.port = (uint16_t)_wtoi(attr(t, "BoundPort").c_str());
            g_sockets.push_back(s);
        });
        tags("mx:SecureDeviceAssociationTemplate", [&](const std::string &t) {
            g_templates.push_back({attr(t, "Name"), attr(t, "InitiatorSocketDescription"), attr(t, "AcceptorSocketDescription")});
        });
        hlog("xbox live: title %s, service configuration %s; %zu secure templates, %zu socket descriptions (offline)", narrow(g_title_id).c_str(),
             narrow(g_scid).c_str(), g_templates.size(), g_sockets.size());
    }
}

static HRESULT not_here(const char *what) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 20) hlog("xbox live: %s is not available offline", what);
    return E_NOTIMPL;
}

// ---- XboxLiveConfiguration's statics: TitleId, PrimaryServiceConfigId, SandboxId
static WIfaceDesc d_cfg = {"IXboxLiveConfigurationStatics", wguid("00193376-6a84-4c67-84a5-3b8a8aaea712"), 3};
static HRESULT STDMETHODCALLTYPE cfg_title(void *, HSTRING *v) { if (!v) return E_POINTER; read_manifest(); *v = hs_make(g_title_id.c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE cfg_scid(void *, HSTRING *v) { if (!v) return E_POINTER; read_manifest(); *v = hs_make(g_scid.c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE cfg_sandbox(void *, HSTRING *v) { if (!v) return E_POINTER; *v = hs_make(L"RETAIL"); return S_OK; }
static WObject *make_cfg() {
    d_cfg.impl = {{0, (void *)cfg_title}, {1, (void *)cfg_scid}, {2, (void *)cfg_sandbox}};
    read_manifest();
    WObject *o = new WObject();
    o->class_name = L"Windows.Xbox.Services.XboxLiveConfiguration";
    wadd(o, d_cfg);
    return o;
}

// ---- SecureDeviceSocketDescription: 0 Name, 1 (1), 2 / 3 the bound port (range low / high), 4 protocol flags
struct Sock : WObject { SocketDesc d; };
static WIfaceDesc d_sock = {"ISecureDeviceSocketDescription", wguid("9835ed01-7b1e-41fc-b64d-7d20448892d6"), 5};
static HRESULT STDMETHODCALLTYPE sock_name(void *s, HSTRING *v) { if (!v) return E_POINTER; *v = hs_make(wobj<Sock>(s)->d.name.c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE sock_one(void *, uint32_t *v) { if (!v) return E_POINTER; *v = 1; return S_OK; }
static HRESULT STDMETHODCALLTYPE sock_port(void *s, uint16_t *v) { if (!v) return E_POINTER; *v = wobj<Sock>(s)->d.port; return S_OK; }
static HRESULT STDMETHODCALLTYPE sock_flags(void *s, uint32_t *v) { if (!v) return E_POINTER; *v = 0x30300u | (wobj<Sock>(s)->d.tcp ? 1u : 2u); return S_OK; }
static WObject *make_sock(const std::wstring &name) {
    Sock *o = new Sock();
    o->class_name = L"Windows.Xbox.Networking.SecureDeviceSocketDescription";
    for (auto &s : g_sockets) if (s.name == name) o->d = s;
    if (o->d.name.empty()) o->d.name = name;
    wadd(o, d_sock);
    return o;
}

// ---- SecureDeviceAssociationTemplate: 6 Name, 7 / 8 initiator / acceptor socket descriptions; the rest offline
struct Tpl : WObject { TemplateDesc d; };
static WIfaceDesc d_tpl = {"ISecureDeviceAssociationTemplate", wguid("5479611e-35fa-4241-95ba-df8e8338c739"), 15};
static HRESULT STDMETHODCALLTYPE tpl_name(void *s, HSTRING *v) { if (!v) return E_POINTER; *v = hs_make(wobj<Tpl>(s)->d.name.c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE tpl_initiator(void *s, void **v) { if (!v) return E_POINTER; *v = wdefault(make_sock(wobj<Tpl>(s)->d.initiator)); return S_OK; }
static HRESULT STDMETHODCALLTYPE tpl_acceptor(void *s, void **v) { if (!v) return E_POINTER; *v = wdefault(make_sock(wobj<Tpl>(s)->d.acceptor)); return S_OK; }
#define OFF(N, WHAT) static HRESULT STDMETHODCALLTYPE tpl_off##N(void *) { return not_here(WHAT); }
OFF(0, "incoming association subscription") OFF(1, "incoming association removal") OFF(2, "creating a secure association")
OFF(3, "a secure association for ports") OFF(4, "a certificate request") OFF(5, "installing a certificate")
OFF(9, "a template's AllowedUsages") OFF(10, "a template's RelyingParty") OFF(11, "a template's ProtocolParsers")
OFF(12, "a template's QosPriorities") OFF(13, "a template's SessionRequirement") OFF(14, "a template's Associations")

// ---- SecureDeviceAssociationTemplate's statics: 0 GetTemplateByName(name, &template), 1 Templates (offline)
static WIfaceDesc d_tplstat = {"ISecureDeviceAssociationTemplateStatics", wguid("46745a18-697a-47e1-bb62-cc71de0fdd8c"), 2};
static HRESULT STDMETHODCALLTYPE tplstat_by_name(void *, HSTRING name, void **v) {
    if (!v) return E_POINTER;
    *v = NULL;
    read_manifest();
    std::wstring n = hs_str(name);
    for (auto &t : g_templates)
        if (t.name == n) {
            Tpl *o = new Tpl();
            o->class_name = L"Windows.Xbox.Networking.SecureDeviceAssociationTemplate";
            o->d = t;
            wadd(o, d_tpl);
            *v = wdefault(o);
            return S_OK;
        }
    hlog("xbox live: no secure template named %s", narrow(n).c_str());
    return E_INVALIDARG;
}
static HRESULT STDMETHODCALLTYPE tplstat_all(void *, void **v) { if (v) *v = NULL; return not_here("the list of secure templates"); }
static WObject *make_tplstat() {
    d_tpl.impl = {{0, (void *)tpl_off0}, {1, (void *)tpl_off1}, {2, (void *)tpl_off2}, {3, (void *)tpl_off3}, {4, (void *)tpl_off4},
                  {5, (void *)tpl_off5}, {6, (void *)tpl_name}, {7, (void *)tpl_initiator}, {8, (void *)tpl_acceptor}, {9, (void *)tpl_off9},
                  {10, (void *)tpl_off10}, {11, (void *)tpl_off11}, {12, (void *)tpl_off12}, {13, (void *)tpl_off13}, {14, (void *)tpl_off14}};
    d_sock.impl = {{0, (void *)sock_name}, {1, (void *)sock_one}, {2, (void *)sock_port}, {3, (void *)sock_port}, {4, (void *)sock_flags}};
    d_tplstat.impl = {{0, (void *)tplstat_by_name}, {1, (void *)tplstat_all}};
    read_manifest();
    WObject *o = new WObject();
    o->class_name = L"Windows.Xbox.Networking.SecureDeviceAssociationTemplate";
    wadd(o, d_tplstat);
    return o;
}

static struct Reg {
    Reg() {
        winrt_register(L"Windows.Xbox.Services.XboxLiveConfiguration", make_cfg);
        winrt_register(L"Windows.Xbox.Networking.SecureDeviceAssociationTemplate", make_tplstat);
    }
} g_reg;
