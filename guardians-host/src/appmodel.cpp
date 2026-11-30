// appmodel.cpp - the app model: Windows.ApplicationModel.Core.CoreApplication (Run drives the game's view: CreateView,
// Initialize, SetWindow, Load, the Activated event, Run, Uninitialize), the main CoreApplicationView, the launch's
// activation arguments, Windows.UI.Core.CoreWindow (a Win32 window of class "Guardians", which guardians-engine.dll
// presents to) and its CoreDispatcher (the message pump). Interfaces and their method order: the Windows SDK's
// (MinGW's windows.applicationmodel.core.h, windows.ui.core.h, windows.applicationmodel.activation.h).
#include "winrt_coll.h"
#include <deque>
void storage_quiesce();                           // storage.cpp

struct WSize { float Width, Height; };
struct WRect { float X, Y, Width, Height; };
struct WPoint { float X, Y; };
static WObject *g_window_obj, *g_view_obj, *g_dispatcher_obj, *g_app_obj;
static HWND g_hwnd;
static DWORD g_ui_thread;
static bool g_closed;

// ---------------------------------------------------------------------------------------------------------------
// window event arguments: ICoreWindowEventArgs (Handled) plus the event's own
static WIfaceDesc d_cwe = {"ICoreWindowEventArgs", wguid("272b1ef3-c633-4da5-a26c-c6d0f56b29da"), 2};
static WIfaceDesc d_wsce = {"IWindowSizeChangedEventArgs", wguid("5a200ec7-0426-47dc-b86c-6f475915e451"), 1};
static WIfaceDesc d_vce = {"IVisibilityChangedEventArgs", wguid("bf9918ea-d801-4564-a495-b1e84f8ad085"), 1};
static WIfaceDesc d_wae = {"IWindowActivatedEventArgs", wguid("179d65e7-4658-4cb6-aa13-41d094ea255e"), 1};
struct WinArgs : WObject {
    boolean handled = 0;
    float w = 0, h = 0;
    boolean visible = 1;
    int activation = 0;        // CoreWindowActivationState: 0 CodeActivated, 1 Deactivated, 2 PointerActivated
};
static HRESULT STDMETHODCALLTYPE cwe_get_handled(void *s, boolean *v) { if (!v) return E_POINTER; *v = wobj<WinArgs>(s)->handled; return S_OK; }
static HRESULT STDMETHODCALLTYPE cwe_put_handled(void *s, boolean v) { wobj<WinArgs>(s)->handled = v; return S_OK; }
static HRESULT STDMETHODCALLTYPE wsce_get_size(void *s, WSize *v) {
    if (!v) return E_POINTER;
    v->Width = wobj<WinArgs>(s)->w; v->Height = wobj<WinArgs>(s)->h;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE vce_get_visible(void *s, boolean *v) { if (!v) return E_POINTER; *v = wobj<WinArgs>(s)->visible; return S_OK; }
static HRESULT STDMETHODCALLTYPE wae_get_state(void *s, int *v) { if (!v) return E_POINTER; *v = wobj<WinArgs>(s)->activation; return S_OK; }
static WinArgs *win_args(WIfaceDesc *own, const wchar_t *cls) {
    WinArgs *a = new WinArgs();
    a->class_name = cls;
    if (own) wadd(a, *own);
    wadd(a, d_cwe);
    return a;
}

// ---------------------------------------------------------------------------------------------------------------
// CoreDispatcher: ProcessEvents pumps the window's messages (and runs what RunAsync queued)
struct Dispatcher : WObject {
    std::deque<std::pair<void *, WObject *>> queue;      // (IDispatchedHandler, its async action)
    CRITICAL_SECTION cs;
    Dispatcher() { InitializeCriticalSection(&cs); }
};
static WIfaceDesc d_disp = {"ICoreDispatcher", wguid("60db2fa8-b705-4fde-a7d6-ebbb1891d39e"), 4};
static void run_queued(Dispatcher *d) {
    for (;;) {
        EnterCriticalSection(&d->cs);
        if (d->queue.empty()) { LeaveCriticalSection(&d->cs); return; }
        auto item = d->queue.front();
        d->queue.pop_front();
        LeaveCriticalSection(&d->cs);
        com_call(item.first, 3);                     // IDispatchedHandler::Invoke()
        com_release(item.first);
        async_action_complete(item.second, S_OK);
        wrelease(item.second);
    }
}
static HRESULT STDMETHODCALLTYPE disp_has_access(void *, boolean *v) { *v = GetCurrentThreadId() == g_ui_thread; return S_OK; }
// CoreProcessEventsOption: 0 ProcessOneAndAllPending, 1 ProcessOneIfPresent, 2 ProcessUntilQuit, 3 ProcessAllIfPresent
static HRESULT STDMETHODCALLTYPE disp_process(void *s, int option) {
    Dispatcher *d = wobj<Dispatcher>(s);
    MSG m;
    run_queued(d);
    if (option == 2) {
        while (!g_closed && GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); run_queued(d); }
        return S_OK;
    }
    if (option == 0 && !g_closed) { if (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); } }
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
        if (option == 1) break;
    }
    run_queued(d);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE disp_run_async(void *s, int priority, void *handler, void **action) {
    Dispatcher *d = wobj<Dispatcher>(s);
    WObject *a = make_async_action_pending("CoreDispatcher.RunAsync");
    com_addref(handler);
    waddref(a);
    EnterCriticalSection(&d->cs);
    d->queue.push_back({handler, a});
    LeaveCriticalSection(&d->cs);
    if (g_hwnd) PostMessageW(g_hwnd, WM_NULL, 0, 0);
    if (action) *action = wdefault(a); else wrelease(a);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE disp_run_idle_async(void *s, void *handler, void **action) { return disp_run_async(s, -1, handler, action); }

// ---------------------------------------------------------------------------------------------------------------
// CoreWindow
struct Window : WObject {
    WEvent activated, closed, size_changed, visibility_changed, key_down, key_up, chars, input_enabled, pointer[8], touch, automation;
    boolean visible = 1;
};
// the console's ICoreWindow (its metadata keeps 31 of Windows' 52 methods, in Windows' order): Bounds, Dispatcher,
// IsInputEnabled get / put, Visible, Activate, Close, GetAsyncKeyState, GetKeyState, then add / remove of Activated,
// CharacterReceived, Closed, InputEnabled, KeyDown, KeyUp, PointerEntered, PointerExited, PointerMoved, SizeChanged,
// VisibilityChanged
static WIfaceDesc d_win = {"ICoreWindow", wguid("79b9d5f2-879e-4b89-b798-79e47598030c"), 31};
static HRESULT STDMETHODCALLTYPE win_get_bounds(void *, WRect *r) {
    RECT c = {};
    GetClientRect(g_hwnd, &c);
    POINT o = {0, 0};
    ClientToScreen(g_hwnd, &o);
    r->X = (float)o.x; r->Y = (float)o.y; r->Width = (float)(c.right - c.left); r->Height = (float)(c.bottom - c.top);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE win_get_dispatcher(void *, void **d) { *d = wdefault(g_dispatcher_obj); waddref(g_dispatcher_obj); return S_OK; }
static HRESULT STDMETHODCALLTYPE win_get_flow(void *, int *v) { *v = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE win_put_flow(void *, int) { return S_OK; }
static HRESULT STDMETHODCALLTYPE win_get_input_enabled(void *, boolean *v) { *v = 1; return S_OK; }
static HRESULT STDMETHODCALLTYPE win_put_input_enabled(void *, boolean) { return S_OK; }
static HRESULT STDMETHODCALLTYPE win_get_cursor(void *, void **v) { *v = NULL; return S_OK; }
static HRESULT STDMETHODCALLTYPE win_put_cursor(void *, void *) { return S_OK; }
static HRESULT STDMETHODCALLTYPE win_get_pointer(void *, WPoint *p) {
    POINT c;
    GetCursorPos(&c);
    p->X = (float)c.x; p->Y = (float)c.y;
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE win_get_visible(void *s, boolean *v) { *v = wobj<Window>(s)->visible; return S_OK; }
static HRESULT STDMETHODCALLTYPE win_activate(void *) {
    static bool once;
    if (!once) {
        once = true;
        wchar_t bg[8];
        bool background = GetEnvironmentVariableW(L"GUARDIANS_BACKGROUND", bg, 8) && bg[0] == L'1';   // test runs: never focused
        // test runs: shown behind every other window (SW_SHOWNOACTIVATE alone still put it on top of the user's windows)
        if (background) SetWindowPos(g_hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        else { ShowWindow(g_hwnd, SW_SHOW); SetForegroundWindow(g_hwnd); }
        hlog("window: activated (%s)", background ? "in the background" : "in front");
    }
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE win_close(void *) { PostMessageW(g_hwnd, WM_CLOSE, 0, 0); return S_OK; }
static HRESULT STDMETHODCALLTYPE win_key_state(void *, int key, int *state) { *state = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE win_capture(void *) { return S_OK; }
#define EVENT_FNS(NAME, FIELD)                                                                                          \
    static HRESULT STDMETHODCALLTYPE win_add_##NAME(void *s, void *h, EventRegistrationToken *t) { return wobj<Window>(s)->FIELD.add(h, t); } \
    static HRESULT STDMETHODCALLTYPE win_remove_##NAME(void *s, EventRegistrationToken t) { return wobj<Window>(s)->FIELD.remove(t); }
EVENT_FNS(activated, activated)
EVENT_FNS(automation, automation)
EVENT_FNS(chars, chars)
EVENT_FNS(closed, closed)
EVENT_FNS(input_enabled, input_enabled)
EVENT_FNS(key_down, key_down)
EVENT_FNS(key_up, key_up)
EVENT_FNS(p0, pointer[0])
EVENT_FNS(p1, pointer[1])
EVENT_FNS(p2, pointer[2])
EVENT_FNS(p3, pointer[3])
EVENT_FNS(p4, pointer[4])
EVENT_FNS(p5, pointer[5])
EVENT_FNS(touch, touch)
EVENT_FNS(p6, pointer[6])
EVENT_FNS(size_changed, size_changed)
EVENT_FNS(visibility_changed, visibility_changed)

static void fire_size(Window *w) {
    RECT c = {};
    GetClientRect(g_hwnd, &c);
    WinArgs *a = win_args(&d_wsce, L"Windows.UI.Core.WindowSizeChangedEventArgs");
    a->w = (float)(c.right - c.left); a->h = (float)(c.bottom - c.top);
    w->size_changed.invoke(wdefault(w), wdefault(a));
    wrelease(a);
}
static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    Window *w = (Window *)g_window_obj;
    switch (msg) {
    case WM_SIZE:
        if (w && wp != SIZE_MINIMIZED) fire_size(w);
        break;
    case WM_ACTIVATE:
        if (w) {
            WinArgs *a = win_args(&d_wae, L"Windows.UI.Core.WindowActivatedEventArgs");
            a->activation = LOWORD(wp) == WA_INACTIVE ? 1 : 0;
            w->activated.invoke(wdefault(w), wdefault(a));
            wrelease(a);
        }
        break;
    case WM_CLOSE:
        {   // the game has no quit of its own (a console title is ended by the system): once it has heard of the close,
            // the process ends - after any save being written is done, at most 2 s later
            static bool once;
            if (!once) {
                once = true;
                HANDLE t = CreateThread(NULL, 0, [](void *) -> DWORD {
                    Sleep(1500);
                    input_rec_flush();
                    storage_quiesce();
                    hlog("session ended: the window was closed");
                    TerminateProcess(GetCurrentProcess(), 0);
                    return 0;
                }, NULL, 0, NULL);
                if (t) CloseHandle(t);
            }
        }
        if (w) {
            hlog("window: closed");
            WinArgs *a = win_args(NULL, L"Windows.UI.Core.CoreWindowEventArgs");
            w->closed.invoke(wdefault(w), wdefault(a));
            wrelease(a);
        }
        g_closed = true;
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    case WM_KEYDOWN:                                      // F8: a marker in the input recording (and a screenshot)
        if (wp == VK_F8 && !(lp & (1 << 30))) input_rec_marker();
        break;
    case WM_SETCURSOR:                                    // in play the mouse turns the view: no cursor over the game
        if (LOWORD(lp) == HTCLIENT && kbm_hides_cursor()) { SetCursor(NULL); return TRUE; }
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
HWND game_window() { return g_hwnd; }
static HWND make_window() {
    WNDCLASSEXW wc = {sizeof wc};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"Guardians";
    wc.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
    RegisterClassExW(&wc);
    std::wstring display = setting(L"launcher", L"display", L"windowed");
    wchar_t ov[32];
    if (GetEnvironmentVariableW(L"GUARDIANS_DISPLAY", ov, 32)) display = ov;     // test runs: windowed
    bool full = _wcsicmp(display.c_str(), L"fullscreen") == 0;
    HMONITOR mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = {sizeof mi};
    GetMonitorInfoW(mon, &mi);
    DWORD style = full ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    RECT r = full ? mi.rcMonitor : RECT{0, 0, 1920, 1080};
    if (!full) {
        AdjustWindowRect(&r, style, FALSE);
        int ww = r.right - r.left, hh = r.bottom - r.top;
        r.left = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - ww) / 2;
        r.top = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - hh) / 2;
        r.right = r.left + ww; r.bottom = r.top + hh;
    }
    HWND h = CreateWindowExW(0, L"Guardians", L"Halo 5: Guardians", style, r.left, r.top, r.right - r.left, r.bottom - r.top, NULL, NULL,
                             GetModuleHandleW(NULL), NULL);
    hlog("window: %p, %s, %ldx%ld", (void *)h, full ? "fullscreen" : "windowed", r.right - r.left, r.bottom - r.top);
    return h;
}

// ---------------------------------------------------------------------------------------------------------------
// activation arguments: IActivatedEventArgs + ILaunchActivatedEventArgs (a launch from the dashboard)
static WIfaceDesc d_ae = {"IActivatedEventArgs", wguid("cf651713-cd08-4fd8-b697-a281b6544e2e"), 3};
static WIfaceDesc d_lae = {"ILaunchActivatedEventArgs", wguid("fbc93e26-a14a-4b4f-82b0-33bed920af52"), 2};
static HRESULT STDMETHODCALLTYPE ae_get_kind(void *, int *v) { *v = 0; return S_OK; }                 // ActivationKind_Launch
static HRESULT STDMETHODCALLTYPE ae_get_prev(void *, int *v) { *v = 0; return S_OK; }                 // NotRunning
static HRESULT STDMETHODCALLTYPE ae_get_splash(void *, void **v) { *v = NULL; return S_OK; }
static HRESULT STDMETHODCALLTYPE lae_get_args(void *, HSTRING *v) { *v = NULL; return S_OK; }
static HRESULT STDMETHODCALLTYPE lae_get_tile(void *, HSTRING *v) { *v = hs_make(L"App"); return S_OK; }

// ---------------------------------------------------------------------------------------------------------------
// CoreApplicationView (the main one)
struct View : WObject { WEvent activated; };
static WIfaceDesc d_view = {"ICoreApplicationView", wguid("638bb2db-451d-4661-b099-414f34ffb9f1"), 5};
static HRESULT STDMETHODCALLTYPE view_get_window(void *, void **w) {
    if (!g_window_obj) { *w = NULL; return S_OK; }
    *w = wdefault(g_window_obj);
    waddref(g_window_obj);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE view_add_activated(void *s, void *h, EventRegistrationToken *t) { return wobj<View>(s)->activated.add(h, t); }
static HRESULT STDMETHODCALLTYPE view_remove_activated(void *s, EventRegistrationToken t) { return wobj<View>(s)->activated.remove(t); }
static HRESULT STDMETHODCALLTYPE view_is_main(void *, boolean *v) { *v = 1; return S_OK; }
static HRESULT STDMETHODCALLTYPE view_is_hosted(void *, boolean *v) { *v = 0; return S_OK; }

// ---------------------------------------------------------------------------------------------------------------
// CoreApplication's statics: ICoreApplication, ICoreApplicationExit, ICoreImmersiveApplication
struct App : WObject {
    WEvent suspending, resuming, exiting, resource_availability_changed;
    boolean kinect_gpu_reservation_disabled = 0;
};
static WIfaceDesc d_app = {"ICoreApplication", wguid("0aacf7a4-5e1d-49df-8034-fb6a68bc5ed1"), 9};
static WIfaceDesc d_appexit = {"ICoreApplicationExit", wguid("cf86461d-261e-4b72-9acd-44ed2ace6a29"), 3};
static WIfaceDesc d_appimm = {"ICoreImmersiveApplication", wguid("1ada0e3e-e4a2-4123-b451-dc96bf800419"), 3};
static HRESULT STDMETHODCALLTYPE app_get_id(void *, HSTRING *v) { *v = hs_make(L"App"); return S_OK; }
static HRESULT STDMETHODCALLTYPE app_add_suspending(void *s, void *h, EventRegistrationToken *t) { return wobj<App>(s)->suspending.add(h, t); }
static HRESULT STDMETHODCALLTYPE app_remove_suspending(void *s, EventRegistrationToken t) { return wobj<App>(s)->suspending.remove(t); }
static HRESULT STDMETHODCALLTYPE app_add_resuming(void *s, void *h, EventRegistrationToken *t) { return wobj<App>(s)->resuming.add(h, t); }
static HRESULT STDMETHODCALLTYPE app_remove_resuming(void *s, EventRegistrationToken t) { return wobj<App>(s)->resuming.remove(t); }
static HRESULT STDMETHODCALLTYPE app_get_view(void *, void **v) { *v = wdefault(g_view_obj); waddref(g_view_obj); return S_OK; }
static HRESULT STDMETHODCALLTYPE app_run(void *, void *source) {
    hlog("app: CoreApplication.Run");
    if (!source) return E_INVALIDARG;
    g_ui_thread = GetCurrentThreadId();
    void *view = NULL;
    HRESULT hr = com_call(source, 6, &view);                 // IFrameworkViewSource::CreateView
    hlog("app: CreateView -> 0x%08lx", (unsigned long)hr);
    if (FAILED(hr) || !view) return hr;
    hr = com_call(view, 6, wdefault(g_view_obj));            // IFrameworkView::Initialize(view)
    hlog("app: Initialize -> 0x%08lx", (unsigned long)hr);
    g_hwnd = make_window();
    kbm_start(g_hwnd);                                       // the keyboard and mouse, the in-game menu's hotkeys
    Window *w = new Window();
    w->class_name = L"Windows.UI.Core.CoreWindow";
    wadd(w, d_win);
    g_window_obj = w;
    hr = com_call(view, 7, wdefault(w));                     // SetWindow(window)
    hlog("app: SetWindow -> 0x%08lx", (unsigned long)hr);
    HSTRING ep = hs_make(L"Halo5.App");
    hr = com_call(view, 8, ep);                              // Load(entry point)
    hs_free(ep);
    hlog("app: Load -> 0x%08lx", (unsigned long)hr);
    {   // the launch: Activated(view, launch arguments)
        WObject *a = new WObject();
        a->class_name = L"Windows.ApplicationModel.Activation.LaunchActivatedEventArgs";
        wadd(a, d_lae);
        wadd(a, d_ae);
        ((View *)g_view_obj)->activated.invoke(wdefault(g_view_obj), a->ifaces[1]);
        wrelease(a);
        hlog("app: Activated sent");
    }
    hr = com_call(view, 9);                                  // Run()
    hlog("app: Run -> 0x%08lx", (unsigned long)hr);
    com_call(view, 10);                                      // Uninitialize()
    com_release(view);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE app_exit(void *) { hlog("app: Exit"); if (g_hwnd) PostMessageW(g_hwnd, WM_CLOSE, 0, 0); return S_OK; }
static HRESULT STDMETHODCALLTYPE app_add_exiting(void *s, void *h, EventRegistrationToken *t) { return wobj<App>(s)->exiting.add(h, t); }
static HRESULT STDMETHODCALLTYPE app_remove_exiting(void *s, EventRegistrationToken t) { return wobj<App>(s)->exiting.remove(t); }
static HRESULT STDMETHODCALLTYPE app_get_main_view(void *s, void **v) { return app_get_view(s, v); }
// the console's own CoreApplication interfaces (no public headers; their layout from the game's calls):
// 9ff3799e: ResourceAvailability (0 = Full: the title has all its resources; it never changes here) + its Changed event
static WIfaceDesc d_appres = {"ICoreApplicationResourceAvailability", wguid("9ff3799e-6e83-468c-a5b0-501ce6bb0fa1"), 3};
static HRESULT STDMETHODCALLTYPE appres_get(void *, int *v) { if (!v) return E_POINTER; *v = 0; return S_OK; }
static HRESULT STDMETHODCALLTYPE appres_add(void *s, void *h, EventRegistrationToken *t) { return wobj<App>(s)->resource_availability_changed.add(h, t); }
static HRESULT STDMETHODCALLTYPE appres_remove(void *s, EventRegistrationToken t) { return wobj<App>(s)->resource_availability_changed.remove(t); }
// 42a6a529: a boolean the title sets at start (the Kinect GPU reservation switch); kept, nothing else to do on a PC
static WIfaceDesc d_appgpu = {"ICoreApplicationGpuPolicy", wguid("42a6a529-3cc6-4867-b5b7-6d1faf5325f9"), 2};
static HRESULT STDMETHODCALLTYPE appgpu_get(void *s, boolean *v) { if (!v) return E_POINTER; *v = wobj<App>(s)->kinect_gpu_reservation_disabled; return S_OK; }
static HRESULT STDMETHODCALLTYPE appgpu_put(void *s, boolean v) {
    wobj<App>(s)->kinect_gpu_reservation_disabled = v;
    hlog("app: GPU policy switch set to %d", (int)v);
    return S_OK;
}
// 55c3aa69: the title restarts itself (method 0 with launch arguments, method 2 with arguments + a user): we start a
// new copy of the host and end this one; test runs (GUARDIANS_BACKGROUND) just end
static WIfaceDesc d_apprestart = {"ICoreApplicationRestart", wguid("55c3aa69-234f-48a7-adbb-236b4e4f7fb0"), 3};
static HRESULT restart(HSTRING args) {
    std::wstring a = hs_str(args);
    hlog("app: the game restarts itself%s%s", a.empty() ? "" : " with arguments ", narrow(a).c_str());
    wchar_t bg[8];
    if (!(GetEnvironmentVariableW(L"GUARDIANS_BACKGROUND", bg, 8) && bg[0] == L'1')) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(NULL, exe, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\"";
        if (!a.empty()) cmd += L" " + a;
        STARTUPINFOW si = {sizeof si};
        PROCESS_INFORMATION pi = {};
        if (CreateProcessW(exe, &cmd[0], NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { CloseHandle(pi.hProcess); CloseHandle(pi.hThread); }
    }
    TerminateProcess(GetCurrentProcess(), 0);
    return S_OK;
}
static HRESULT STDMETHODCALLTYPE apprestart_0(void *, HSTRING args) { return restart(args); }
static HRESULT STDMETHODCALLTYPE apprestart_2(void *, HSTRING args, void *user) { return restart(args); }

// CoreWindow's statics: ICoreWindowStatic::GetForCurrentThread
static WIfaceDesc d_winstatic = {"ICoreWindowStatic", wguid("4d239005-3c2a-41b1-9022-536bb9cf93b1"), 1};
static HRESULT STDMETHODCALLTYPE winstatic_current(void *, void **w) {
    if (!g_window_obj || GetCurrentThreadId() != g_ui_thread) { *w = NULL; return S_OK; }
    *w = wdefault(g_window_obj);
    waddref(g_window_obj);
    return S_OK;
}

// ---------------------------------------------------------------------------------------------------------------
static void init_descs() {
    std::lock_guard<std::recursive_mutex> g(winrt_lock());
    static bool done;
    if (done) return;
    done = true;
    d_app.impl = {{0, (void *)app_get_id}, {1, (void *)app_add_suspending}, {2, (void *)app_remove_suspending}, {3, (void *)app_add_resuming},
                  {4, (void *)app_remove_resuming}, {6, (void *)app_get_view}, {7, (void *)app_run}};
    d_appexit.impl = {{0, (void *)app_exit}, {1, (void *)app_add_exiting}, {2, (void *)app_remove_exiting}};
    // the console's ICoreImmersiveApplication keeps one method: MainView (method 0)
    d_appimm.impl = {{0, (void *)app_get_main_view}, {2, (void *)app_get_main_view}};
    d_appres.impl = {{0, (void *)appres_get}, {1, (void *)appres_add}, {2, (void *)appres_remove}};
    d_appgpu.impl = {{0, (void *)appgpu_get}, {1, (void *)appgpu_put}};
    d_apprestart.impl = {{0, (void *)apprestart_0}, {2, (void *)apprestart_2}};
    d_view.impl = {{0, (void *)view_get_window}, {1, (void *)view_add_activated}, {2, (void *)view_remove_activated}, {3, (void *)view_is_main},
                   {4, (void *)view_is_hosted}};
    d_ae.impl = {{0, (void *)ae_get_kind}, {1, (void *)ae_get_prev}, {2, (void *)ae_get_splash}};
    d_lae.impl = {{0, (void *)lae_get_args}, {1, (void *)lae_get_tile}};
    d_disp.impl = {{0, (void *)disp_has_access}, {1, (void *)disp_process}, {2, (void *)disp_run_async}, {3, (void *)disp_run_idle_async}};
    d_cwe.impl = {{0, (void *)cwe_get_handled}, {1, (void *)cwe_put_handled}};
    d_wsce.impl = {{0, (void *)wsce_get_size}};
    d_vce.impl = {{0, (void *)vce_get_visible}};
    d_wae.impl = {{0, (void *)wae_get_state}};
    d_win.impl = {{0, (void *)win_get_bounds}, {1, (void *)win_get_dispatcher}, {2, (void *)win_get_input_enabled}, {3, (void *)win_put_input_enabled},
                  {4, (void *)win_get_visible}, {5, (void *)win_activate}, {6, (void *)win_close}, {7, (void *)win_key_state},
                  {8, (void *)win_key_state}, {9, (void *)win_add_activated}, {10, (void *)win_remove_activated}, {11, (void *)win_add_chars},
                  {12, (void *)win_remove_chars}, {13, (void *)win_add_closed}, {14, (void *)win_remove_closed}, {15, (void *)win_add_input_enabled},
                  {16, (void *)win_remove_input_enabled}, {17, (void *)win_add_key_down}, {18, (void *)win_remove_key_down},
                  {19, (void *)win_add_key_up}, {20, (void *)win_remove_key_up}, {21, (void *)win_add_p0}, {22, (void *)win_remove_p0},
                  {23, (void *)win_add_p1}, {24, (void *)win_remove_p1}, {25, (void *)win_add_p2}, {26, (void *)win_remove_p2},
                  {27, (void *)win_add_size_changed}, {28, (void *)win_remove_size_changed}, {29, (void *)win_add_visibility_changed},
                  {30, (void *)win_remove_visibility_changed}};
    d_winstatic.impl = {{0, (void *)winstatic_current}};
}
static WObject *make_app() {
    std::lock_guard<std::recursive_mutex> g(winrt_lock());
    init_descs();
    if (g_app_obj) return g_app_obj;
    View *v = new View();
    v->class_name = L"Windows.ApplicationModel.Core.CoreApplicationView";
    wadd(v, d_view);
    g_view_obj = v;
    Dispatcher *d = new Dispatcher();
    d->class_name = L"Windows.UI.Core.CoreDispatcher";
    wadd(d, d_disp);
    g_dispatcher_obj = d;
    App *a = new App();
    a->class_name = L"Windows.ApplicationModel.Core.CoreApplication";
    wadd(a, d_app);
    wadd(a, d_appexit);
    wadd(a, d_appres);
    wadd(a, d_appgpu);
    wadd(a, d_appimm);
    wadd(a, d_apprestart);
    g_app_obj = a;
    return a;
}
static WObject *make_window_statics() {
    make_app();                                              // the descriptions, the view and the dispatcher
    WObject *o = new WObject();
    o->class_name = L"Windows.UI.Core.CoreWindow";
    wadd(o, d_winstatic);
    return o;
}
static struct Reg {
    Reg() {
        winrt_register(L"Windows.ApplicationModel.Core.CoreApplication", make_app);
        winrt_register(L"Windows.UI.Core.CoreWindow", make_window_statics);
    }
} g_reg;
