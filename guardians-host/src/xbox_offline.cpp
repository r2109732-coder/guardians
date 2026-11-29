// xbox_offline.cpp - console services that are offline here, as the game expects to find them (it throws when their
// activation fails): Windows.Networking.Connectivity.NetworkInformation (no network profiles), the party chat
// (Windows.Xbox.Multiplayer.PartyChat: never active) and the store (Windows.Xbox.ApplicationModel.Store.Product: its
// requests fail with "network unreachable"). Their slots come from the game's calls (XboxLiveServicesWrapperLib).
// Each answers any interface asked with its one, as the game only calls it through the statics interface.
#include "winrt_coll.h"

static const HRESULT OFFLINE = HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE);
struct Offline : WObject { WEvent ev[4]; };
static HRESULT STDMETHODCALLTYPE out_null(void *, void **v) { if (v) *v = NULL; return S_OK; }
static HRESULT STDMETHODCALLTYPE out_null2(void *, void *, void **v) { if (v) *v = NULL; return S_OK; }
static HRESULT STDMETHODCALLTYPE out_null3(void *, void *, void *, void **v) { if (v) *v = NULL; return S_OK; }
static HRESULT STDMETHODCALLTYPE out_false(void *, boolean *v) { if (v) *v = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE ok0(void *) { return S_OK; }
static HRESULT STDMETHODCALLTYPE ok1(void *, uint64_t) { return S_OK; }
#define EV(N)                                                                                                               \
    static HRESULT STDMETHODCALLTYPE add##N(void *s, void *h, EventRegistrationToken *t) { return wobj<Offline>(s)->ev[N].add(h, t); } \
    static HRESULT STDMETHODCALLTYPE remove##N(void *s, EventRegistrationToken t) { return wobj<Offline>(s)->ev[N].remove(t); }
EV(0) EV(1)

// INetworkInformationStatics: 0 GetConnectionProfiles, 1 GetInternetConnectionProfile, 2 GetLanIdentifiers,
// 3 GetHostNames, 4 GetProxyConfigurationAsync(uri, &op), 5 GetSortedEndpointPairs(pairs, options, &list),
// 6/7 NetworkStatusChanged add / remove
static WIfaceDesc d_net = {"INetworkInformationStatics", wguid("5074f851-950d-4165-9c15-365619481eea"), 8};
static HRESULT STDMETHODCALLTYPE net_proxy(void *, void *, void **op) {
    if (!op) return E_POINTER;
    *op = wdefault(make_async_op(piid(sig_async_op("Guardians.ProxyConfiguration")), ELEM_OBJECT, 0, OFFLINE, "NetworkInformation proxy configuration"));
    return S_OK;
}
static WObject *make_network() {
    d_net.impl = {{0, (void *)out_null}, {1, (void *)out_null}, {2, (void *)out_null}, {3, (void *)out_null}, {4, (void *)net_proxy},
                  {5, (void *)out_null3}, {6, (void *)add0}, {7, (void *)remove0}};
    Offline *o = new Offline();
    o->class_name = L"Windows.Networking.Connectivity.NetworkInformation";
    o->any_iid = true;
    wadd(o, d_net);
    hlog("offline: NetworkInformation (no network profiles)");
    return o;
}

// IPartyChatStatics: 0-2 unused by the game, 3 IsPartyChatActive, 4 IsPartyChatSuppressed, 5 put suppressed,
// 6/7 and 8/9 two events add / remove
static WIfaceDesc d_party = {"IPartyChatStatics", wguid("cc1bcf39-99f3-42a2-afb6-cdc07b29755f"), 10};
static WObject *make_party() {
    d_party.impl = {{0, (void *)out_null}, {1, (void *)out_null}, {2, (void *)out_null}, {3, (void *)out_false}, {4, (void *)out_false},
                    {5, (void *)ok1}, {6, (void *)add0}, {7, (void *)remove0}, {8, (void *)add1}, {9, (void *)remove1}};
    Offline *o = new Offline();
    o->class_name = L"Windows.Xbox.Multiplayer.PartyChat";
    o->any_iid = true;
    wadd(o, d_party);
    hlog("offline: PartyChat (never active)");
    return o;
}

// IProductStatics: 0 (a, b, &op), 5 (a, b, c, d, &op): requests that fail (network unreachable; an operation that is
// already failed: a missing one crashed the game's wrapper, which makes a task of it at once); 7/8 an event; the
// rest accepted
static WIfaceDesc d_store = {"IProductStatics", wguid("00000000-0000-0000-0000-000000000000"), 13};
static GUID store_op() { return piid(sig_async_op("Guardians.StoreQuery")); }
static HRESULT STDMETHODCALLTYPE store_req3(void *, void *, void *, void **op) {
    if (!op) return E_POINTER;
    *op = wdefault(make_async_op(store_op(), ELEM_OBJECT, 0, OFFLINE, "store request"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE store_req5(void *, void *, void *, void *, void *, void **op) {
    if (!op) return E_POINTER;
    *op = wdefault(make_async_op(store_op(), ELEM_OBJECT, 0, OFFLINE, "store request"));
    return S_OK;
}
static WObject *make_store() {
    d_store.impl = {{0, (void *)store_req3}, {1, (void *)ok0}, {2, (void *)ok0}, {3, (void *)ok0}, {4, (void *)ok0}, {5, (void *)store_req5},
                    {6, (void *)ok0}, {7, (void *)add0}, {8, (void *)remove0}, {9, (void *)ok0}, {10, (void *)ok0}, {11, (void *)ok0},
                    {12, (void *)ok0}};
    Offline *o = new Offline();
    o->class_name = L"Windows.Xbox.ApplicationModel.Store.Product";
    o->any_iid = true;
    wadd(o, d_store);
    hlog("offline: the store (its requests fail: network unreachable)");
    return o;
}

static struct Reg {
    Reg() {
        winrt_register(L"Windows.Networking.Connectivity.NetworkInformation", make_network);
        winrt_register(L"Windows.Xbox.Multiplayer.PartyChat", make_party);
        winrt_register(L"Windows.Xbox.ApplicationModel.Store.Product", make_store);
    }
} g_reg;
