// xbox_user.cpp - the console's users: Windows.Xbox.System.User (its statics, one signed-in user), the user's
// UserDisplayInfo, and Windows.Xbox.ApplicationModel.Core.CoreApplicationContext (CurrentUser). One local player,
// signed in, offline: Xbox Live requests (token and signature) fail with "network unreachable", which the game handles
// as playing offline. The gamertag is the launcher's player_name setting.
// The console's interfaces have no public headers; their IIDs and method order come from the game's calls.
#include "winrt_coll.h"

static const GUID IID_IUser = wguid("a2c2223e-2f00-44e2-897e-015bceb87717");
static const GUID IID_IUserDisplayInfo = wguid("b86dc0dc-caef-4a9b-91c0-2d1b67fccdf1");
static const uint64_t XUID = 0x0009000000000000ull;          // our player's Xbox user id
static const HRESULT OFFLINE = HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE);

static std::wstring gamertag() {
    static std::wstring t = setting(L"launcher", L"player_name", L"Player 1");
    return t;
}

// ---------------------------------------------------------------------------------------------------------------
// UserDisplayInfo
static WIfaceDesc d_info = {"IUserDisplayInfo", IID_IUserDisplayInfo, 9};
static HRESULT STDMETHODCALLTYPE info_name(void *, HSTRING *v) { if (!v) return E_POINTER; *v = hs_make(gamertag().c_str()); return S_OK; }
static HRESULT STDMETHODCALLTYPE info_zero(void *, uint32_t *v) { if (!v) return E_POINTER; *v = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE info_three(void *, uint32_t *v) { if (!v) return E_POINTER; *v = 3; return S_OK; }
static HRESULT STDMETHODCALLTYPE info_privileges(void *, void **v) {        // the privileges: an empty list of uint32
    if (!v) return E_POINTER;
    *v = wdefault(make_vector(vec_iids("u4"), ELEM_U4, {}, "privileges"));
    return S_OK;
}
static GUID unknown_op_iid(const char *what) { return piid(sig_async_op(std::string("Guardians.") + what)); }
static HRESULT STDMETHODCALLTYPE info_picture(void *, uint32_t, void *, void **op) {   // the gamer picture: offline
    if (!op) return E_POINTER;
    *op = wdefault(make_async_op(unknown_op_iid("GamerPicture"), ELEM_OBJECT, 0, OFFLINE, "UserDisplayInfo gamer picture"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE info_check(void *, uint32_t, void *, void **op) {
    if (!op) return E_POINTER;
    *op = wdefault(make_async_op(unknown_op_iid("PrivilegeCheck"), ELEM_OBJECT, 0, OFFLINE, "UserDisplayInfo method 8"));
    return S_OK;
}

// ---------------------------------------------------------------------------------------------------------------
// User
struct User : WObject { WObject *info; };
static WIfaceDesc d_user = {"IUser", IID_IUser, 13};
static HRESULT STDMETHODCALLTYPE user_id(void *, uint32_t *v) { if (!v) return E_POINTER; *v = 1; return S_OK; }
static HRESULT STDMETHODCALLTYPE user_audio_devices(void *, void **v) {     // none: an empty list
    if (!v) return E_POINTER;
    static const VecIids ids = {wguid("2dbce3c8-0d1b-5181-af07-9c35ad0c556e"), wguid("06fa315b-19fd-5597-a6a1-bab72607a84e"),
                                wguid("f413b08d-3277-54c5-9517-b8d8bebdaf22")};
    *v = wdefault(make_vector(ids, ELEM_OBJECT, {}, "audio devices"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE user_controllers(void *, void **v);       // xbox_input.cpp's controllers, when it exists
static HRESULT STDMETHODCALLTYPE user_display_info(void *s, void **v) {
    if (!v) return E_POINTER;
    User *u = wobj<User>(s);
    *v = wdefault(u->info);
    waddref(u->info);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE user_false(void *, boolean *v) { if (!v) return E_POINTER; *v = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE user_true(void *, boolean *v) { if (!v) return E_POINTER; *v = 1; return S_OK; }
static HRESULT STDMETHODCALLTYPE user_zero(void *, uint32_t *v) { if (!v) return E_POINTER; *v = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE user_null(void *, void **v) { if (!v) return E_POINTER; *v = NULL; return S_OK; }
static HRESULT STDMETHODCALLTYPE user_hash(void *, HSTRING *v) { if (!v) return E_POINTER; *v = hs_make(L"1"); return S_OK; }
static HRESULT STDMETHODCALLTYPE user_xuid(void *, HSTRING *v) {
    if (!v) return E_POINTER;
    *v = hs_make(std::to_wstring(XUID).c_str());
    return S_OK;
}
// token and signature for Xbox Live requests (method, url, headers [, body]): offline
static HRESULT STDMETHODCALLTYPE user_token3(void *, HSTRING, HSTRING, HSTRING, void **op) {
    if (!op) return E_POINTER;
    *op = wdefault(make_async_op(unknown_op_iid("TokenAndSignature"), ELEM_OBJECT, 0, OFFLINE, "User token and signature"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE user_token_body(void *, HSTRING, HSTRING, HSTRING, uint32_t n, uint8_t *body, void **op) {
    if (!op) return E_POINTER;
    *op = NULL;
    if (n && !body) return E_INVALIDARG;
    *op = wdefault(make_async_op(unknown_op_iid("TokenAndSignature"), ELEM_OBJECT, 0, OFFLINE, "User token and signature (with a body)"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE user_token4(void *, HSTRING, HSTRING, HSTRING, HSTRING, void **op) {
    if (!op) return E_POINTER;
    *op = wdefault(make_async_op(unknown_op_iid("TokenAndSignature"), ELEM_OBJECT, 0, OFFLINE, "User token and signature (string body)"));
    return S_OK;
}

static User *g_user;
static User *the_user() {
    std::lock_guard<std::recursive_mutex> g(winrt_lock());
    if (g_user) return g_user;
    d_info.impl = {{0, (void *)info_name}, {1, (void *)info_zero}, {2, (void *)info_name}, {3, (void *)info_name}, {4, (void *)info_zero},
                   {5, (void *)info_three}, {6, (void *)info_privileges}, {7, (void *)info_picture}, {8, (void *)info_check}};
    d_user.impl = {{0, (void *)user_id}, {1, (void *)user_audio_devices}, {2, (void *)user_controllers}, {3, (void *)user_display_info},
                   {4, (void *)user_false}, {5, (void *)user_true}, {6, (void *)user_zero}, {7, (void *)user_null}, {8, (void *)user_hash},
                   {9, (void *)user_xuid}, {10, (void *)user_token3}, {11, (void *)user_token_body}, {12, (void *)user_token4}};
    WObject *info = new WObject();
    info->class_name = L"Windows.Xbox.System.UserDisplayInfo";
    wadd(info, d_info);
    User *u = new User();
    u->class_name = L"Windows.Xbox.System.User";
    u->info = info;
    wadd(u, d_user);
    g_user = u;
    hlog("users: signed in as \"%s\" (xuid %llu)", narrow(gamertag()).c_str(), (unsigned long long)XUID);
    return u;
}
void *xbox_user() { return wdefault(the_user()); }      // for other modules (no reference added)

// the user's controllers: the input module provides them (weak so this builds before it exists)
WObject *xbox_input_controllers_for_user() __attribute__((weak));
static HRESULT STDMETHODCALLTYPE user_controllers(void *, void **v) {
    if (!v) return E_POINTER;
    if (xbox_input_controllers_for_user) { *v = wdefault(xbox_input_controllers_for_user()); return S_OK; }
    *v = NULL;
    return E_NOTIMPL;
}

// ---------------------------------------------------------------------------------------------------------------
// User's statics
struct UserStatics : WObject { WEvent ev[10]; };
static WIfaceDesc d_ustat = {"IUserStatics", wguid("b4f23a93-7fc6-4a50-b153-950016389e50"), 27};
static HRESULT STDMETHODCALLTYPE us_get0(void *, uint32_t *v) { if (!v) return E_POINTER; *v = 1; return S_OK; }
static HRESULT STDMETHODCALLTYPE us_users(void *, void **v) {
    if (!v) return E_POINTER;
    std::string e = sig_rc("Windows.Xbox.System.User", IID_IUser);
    *v = wdefault(make_vector(vec_iids(e), ELEM_OBJECT, {(uint64_t)xbox_user()}, "users"));
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE us_user_by_id(void *, uint32_t id, void **v) {
    if (!v) return E_POINTER;
    *v = NULL;
    if (id == 1) { *v = xbox_user(); com_addref(*v); }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE us_token3(void *, HSTRING, HSTRING, HSTRING, void **op) { return user_token3(NULL, NULL, NULL, NULL, op); }
static HRESULT STDMETHODCALLTYPE us_token_body(void *, HSTRING, HSTRING, HSTRING, uint32_t n, uint8_t *b, void **op) { return user_token_body(NULL, NULL, NULL, NULL, n, b, op); }
static HRESULT STDMETHODCALLTYPE us_token4(void *, HSTRING, HSTRING, HSTRING, HSTRING, void **op) { return user_token4(NULL, NULL, NULL, NULL, NULL, op); }
static HRESULT STDMETHODCALLTYPE us_zero16(void *, void *, uint8_t *out) { if (!out) return E_POINTER; memset(out, 0, 16); return S_OK; }
#define US_EVENT(N)                                                                                                         \
    static HRESULT STDMETHODCALLTYPE us_add##N(void *s, void *h, EventRegistrationToken *t) { return wobj<UserStatics>(s)->ev[N].add(h, t); } \
    static HRESULT STDMETHODCALLTYPE us_remove##N(void *s, EventRegistrationToken t) { return wobj<UserStatics>(s)->ev[N].remove(t); }
US_EVENT(0) US_EVENT(1) US_EVENT(2) US_EVENT(3) US_EVENT(4) US_EVENT(5) US_EVENT(6) US_EVENT(7) US_EVENT(8) US_EVENT(9)
static WObject *make_user_statics() {
    d_ustat.impl = {{0, (void *)us_get0}, {1, (void *)us_add0}, {2, (void *)us_remove0}, {3, (void *)us_users}, {4, (void *)us_add1},
                    {5, (void *)us_remove1}, {6, (void *)us_add2}, {7, (void *)us_remove2}, {8, (void *)us_user_by_id}, {9, (void *)us_token3},
                    {10, (void *)us_token_body}, {11, (void *)us_token4}, {12, (void *)us_add3}, {13, (void *)us_remove3}, {14, (void *)us_add4},
                    {15, (void *)us_remove4}, {16, (void *)us_add5}, {17, (void *)us_remove5}, {18, (void *)us_add6}, {19, (void *)us_remove6},
                    {20, (void *)us_add7}, {21, (void *)us_remove7}, {22, (void *)us_add8}, {23, (void *)us_remove8}, {24, (void *)us_add9},
                    {25, (void *)us_remove9}, {26, (void *)us_zero16}};
    the_user();
    UserStatics *o = new UserStatics();
    o->class_name = L"Windows.Xbox.System.User";
    wadd(o, d_ustat);
    return o;
}

// ---------------------------------------------------------------------------------------------------------------
// CoreApplicationContext's statics: CurrentUser + CurrentUserChanged
struct ContextStatics : WObject { WEvent changed; };
static WIfaceDesc d_ctx = {"ICoreApplicationContextStatics", wguid("d8d4c59f-b9ac-4d41-842d-a01c59b617e7"), 3};
static HRESULT STDMETHODCALLTYPE ctx_user(void *, void **v) { if (!v) return E_POINTER; *v = xbox_user(); com_addref(*v); return S_OK; }
static HRESULT STDMETHODCALLTYPE ctx_add(void *s, void *h, EventRegistrationToken *t) { return wobj<ContextStatics>(s)->changed.add(h, t); }
static HRESULT STDMETHODCALLTYPE ctx_remove(void *s, EventRegistrationToken t) { return wobj<ContextStatics>(s)->changed.remove(t); }
static WObject *make_context_statics() {
    d_ctx.impl = {{0, (void *)ctx_user}, {1, (void *)ctx_add}, {2, (void *)ctx_remove}};
    the_user();
    ContextStatics *o = new ContextStatics();
    o->class_name = L"Windows.Xbox.ApplicationModel.Core.CoreApplicationContext";
    wadd(o, d_ctx);
    return o;
}

static struct Reg {
    Reg() {
        winrt_register(L"Windows.Xbox.System.User", make_user_statics);
        winrt_register(L"Windows.Xbox.ApplicationModel.Core.CoreApplicationContext", make_context_statics);
    }
} g_reg;
