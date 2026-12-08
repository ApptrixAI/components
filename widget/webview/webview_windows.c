/*
 * webview_windows.c — WebView2 (Microsoft Edge) embedded in a parent HWND.
 *
 * WebView2Loader.dll is loaded at runtime so the app can gracefully handle
 * the DLL not being present.  The WebView2 COM interfaces are called through
 * manually-defined vtable slot indices to avoid a build-time dependency on
 * the WebView2 SDK headers.
 *
 * Several WebViewInstance objects may coexist in one process: each owns its
 * own environment, controller and core web view, along with its own COM
 * completion/event handlers (which carry a back-pointer to the instance so
 * navigation state lands on the right view).  The parent HWND is subclassed
 * once per window (reference-counted) for focus management.
 */

#include "webview_windows.h"

#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <ole2.h>      /* CreateStreamOnHGlobal, GetHGlobalFromStream */
#include <wincrypt.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>

/* Exported from Go (see the //export directives in webview_windows.go). */
extern void goTitleChanged(uintptr_t goHandle);
extern void goFaviconChanged(uintptr_t goHandle);
extern int  goWebProcessTerminated(uintptr_t goHandle, const char *reason);
/* data is only valid for the call; NULL if the picture could not be taken. */
extern void goSnapshotReady(uintptr_t snapshotID, uint8_t *data, int size);

/* ── COM vtable slot indices ─────────────────────────────────────────── */

/* ICoreWebView2Environment (IUnknown + 3 methods) */
#define ENV_CREATE_CONTROLLER 3

/* ICoreWebView2Controller (IUnknown + 23 methods) */
#define CTL_PUT_IS_VISIBLE    4
#define CTL_PUT_BOUNDS        6
#define CTL_MOVE_FOCUS        12
#define CTL_CLOSE             24
#define CTL_GET_COREWEBVIEW2  25

/* ICoreWebView2 (IUnknown + 57 methods) */
#define WV_GET_SOURCE         4
#define WV_NAVIGATE           5
#define WV_ADD_NAV_STARTING   7
#define WV_ADD_NAV_COMPLETED  15
#define WV_ADD_PROCESS_FAILED 25
#define WV_ADD_SCRIPT_ON_DOC  27  /* AddScriptToExecuteOnDocumentCreated */
#define WV_CAPTURE_PREVIEW    30
#define WV_RELOAD             31
#define WV_ADD_WEB_MESSAGE    34  /* add_WebMessageReceived */
#define WV_GOBACK             40
#define WV_GOFORWARD          41
#define WV_STOP               43

/* ICoreWebView2ProcessFailedEventArgs (IUnknown + 1 method) */
#define WVFAIL_GET_KIND       3   /* get_ProcessFailedKind */
/* COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED */
#define WVFAIL_KIND_RENDER_EXITED 1

/* ICoreWebView2WebMessageReceivedEventArgs (IUnknown + 3 methods) */
#define WVMSG_TRY_GET_STRING  5   /* TryGetWebMessageAsString */


/* ── Vtable accessor ─────────────────────────────────────────────────── */

#define VTBL(obj) (*(void ***)(obj))

/* ── GUIDs ───────────────────────────────────────────────────────────── */

static const GUID IID_IUnknown_local =
    {0x00000000,0x0000,0x0000,{0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46}};

/* ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler */
static const GUID IID_EnvHandler =
    {0x4e8a3389,0xc9d8,0x4bd2,{0xb6,0xb5,0x12,0x4f,0xee,0x6c,0xc1,0x4d}};

/* ICoreWebView2CreateCoreWebView2ControllerCompletedHandler */
static const GUID IID_CtlHandler =
    {0x6c4819f3,0xc9b7,0x4260,{0x81,0x27,0xc9,0xf5,0xbd,0xe7,0xf6,0x8c}};

/* ICoreWebView2NavigationStartingEventHandler */
static const GUID IID_NavStartHandler =
    {0x9adbe429,0xf36d,0x432b,{0x9d,0xdc,0xf8,0x88,0x1f,0xbd,0x76,0xe3}};

/* ICoreWebView2NavigationCompletedEventHandler */
static const GUID IID_NavCompHandler =
    {0xd33a35bf,0x1c49,0x4f98,{0x93,0xab,0x00,0x6e,0x05,0x33,0xfe,0x1c}};

/* ICoreWebView2WebMessageReceivedEventHandler */
static const GUID IID_WebMsgHandler =
    {0x57213f19,0x00e6,0x49fa,{0x8e,0x07,0x89,0x8e,0xa0,0x1e,0xcb,0xd2}};

/* ICoreWebView2ProcessFailedEventHandler */
static const GUID IID_ProcFailedHandler =
    {0x79e0aea4,0x990b,0x42d9,{0xaa,0x1d,0x0f,0xcc,0x2e,0x5b,0xc7,0xf1}};

/* ICoreWebView2CapturePreviewCompletedHandler */
static const GUID IID_CaptureHandler =
    {0x697e05e9,0x3d8f,0x45fa,{0x96,0xf4,0x8f,0xfe,0x1e,0xde,0xda,0xf5}};

/* The AddScriptToExecuteOnDocumentCreated completion handler is only ever
   AddRef'd and Invoked by WebView2 (never QueryInterface'd for its own IID),
   so it advertises IID_IUnknown rather than a hard-coded interface GUID. */

/* Injected at document creation: reports title + favicon (rasterised to RGBA
   via a <canvas>, base64) through window.chrome.webview.postMessage. Mirrors
   the WPE/Linux favicon script; WebView2 exposes no favicon API either. */
static const char *FYNE_META_SCRIPT =
"(function(){"
"  var MAX=64, lastIcon=null, lastTitle=null;"
"  function post(s){try{window.chrome.webview.postMessage(s);}catch(e){}}"
"  function sendTitle(){var t=document.title||'';if(t!==lastTitle){lastTitle=t;post('T'+t);}}"
"  function pick(){"
"    var ls=document.querySelectorAll('link[rel~=\"icon\"]'),best=null,bs=-1;"
"    for(var i=0;i<ls.length;i++){var l=ls[i];if(!l.href)continue;"
"      var s=0,m=l.sizes&&l.sizes.value&&/(\\d+)x(\\d+)/.exec(l.sizes.value);"
"      if(m)s=parseInt(m[1],10);if(s>=bs){bs=s;best=l.href;}}"
"    return best||(location.origin+'/favicon.ico');"
"  }"
"  function sendIcon(u){"
"    var img=new Image();img.crossOrigin='anonymous';"
"    img.onload=function(){try{"
"      var w=img.naturalWidth||img.width,h=img.naturalHeight||img.height;if(!w||!h)return;"
"      if(w>MAX||h>MAX){var sc=MAX/Math.max(w,h);w=Math.round(w*sc);h=Math.round(h*sc);}"
"      var c=document.createElement('canvas');c.width=w;c.height=h;"
"      var x=c.getContext('2d');x.drawImage(img,0,0,w,h);"
"      var d=x.getImageData(0,0,w,h).data;"
"      var b=btoa(String.fromCharCode.apply(null,d));"
"      post('F '+w+' '+h+' '+b);"
"    }catch(e){}};"
"    img.src=u;"
"  }"
"  function update(){sendTitle();var u=pick();if(u!==lastIcon){lastIcon=u;sendIcon(u);}}"
"  update();"
"  try{new MutationObserver(update).observe(document.documentElement,"
"    {childList:true,subtree:true,characterData:true,attributes:true,"
"     attributeFilter:['href','rel','sizes']});}catch(e){}"
"})();";

/* ── Per-instance COM handlers ───────────────────────────────────────── */

typedef struct WebViewInstance WebViewInstance;

/* A handler is passed to WebView2 as an interface pointer.  The shared
   vtable arrays (defined below) provide the method implementations; each
   handler carries a back-pointer to its owning instance so the callback
   can update the right view's state. */
typedef struct {
    void            **lpVtbl;
    LONG              ref;
    const GUID       *iid;
    WebViewInstance  *inst;
} Handler;

/* ── Per-instance state ──────────────────────────────────────────────── */

struct WebViewInstance {
    HWND   parentHwnd;
    void  *environment;  /* ICoreWebView2Environment* */
    void  *controller;   /* ICoreWebView2Controller*  */
    void  *webView;      /* ICoreWebView2*            */
    int    ready;
    int    isLoading;
    int    subclassed;   /* this instance attached the parent-HWND subclass */
    char   urlBuf[4096];

    uintptr_t goHandle;  /* opaque token for goTitleChanged/goFaviconChanged */

    /* Page metadata reported by the injected script, guarded by metaMu and
       read out by the Go side on demand. WebView2 exposes no favicon API, so
       the page rasterises its own icon to RGBA (see FYNE_META_SCRIPT). */
    CRITICAL_SECTION metaMu;
    char           *title;
    uint8_t        *favBuf;   /* RGBA8888, favW*favH*4 bytes, or NULL */
    int             favW;
    int             favH;

    Handler envCompletedHandler;
    Handler ctlCompletedHandler;
    Handler navStartHandler;
    Handler navCompHandler;
    Handler webMsgHandler;
    Handler addScriptHandler;
    Handler procFailedHandler;
};

/* ── Parent HWND subclass for focus management ───────────────────────── */

/*
 * WebView2 creates child HWNDs that capture Win32 keyboard focus.
 * GLFW doesn't call SetFocus on mouse clicks (it assumes it owns the
 * whole window), so clicking on the Fyne area never reclaims focus.
 * We subclass the parent HWND to return focus on any mouse click in
 * the non-WebView2 area.
 *
 * Multiple instances may share a parent window, so the subclass is
 * installed once per HWND and reference-counted via window properties;
 * the original WndProc is stored alongside so it can be restored when the
 * last instance on that window is destroyed.
 */
#define PROP_ORIGPROC  L"FyneWebViewOrigProc"
#define PROP_REFCOUNT  L"FyneWebViewRefCount"

static LRESULT CALLBACK webviewSubclassProc(
        HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WNDPROC orig = (WNDPROC)GetPropW(hwnd, PROP_ORIGPROC);
    switch (msg) {
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
        SetFocus(hwnd);
        break;
    }
    if (orig)
        return CallWindowProcW(orig, hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void subclass_attach(HWND hwnd) {
    intptr_t count = (intptr_t)GetPropW(hwnd, PROP_REFCOUNT);
    if (count == 0) {
        WNDPROC orig = (WNDPROC)SetWindowLongPtrW(
            hwnd, GWLP_WNDPROC, (LONG_PTR)webviewSubclassProc);
        SetPropW(hwnd, PROP_ORIGPROC, (HANDLE)orig);
    }
    SetPropW(hwnd, PROP_REFCOUNT, (HANDLE)(count + 1));
}

static void subclass_detach(HWND hwnd) {
    intptr_t count = (intptr_t)GetPropW(hwnd, PROP_REFCOUNT);
    if (count <= 0)
        return;
    count--;
    if (count == 0) {
        WNDPROC orig = (WNDPROC)GetPropW(hwnd, PROP_ORIGPROC);
        if (orig)
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)orig);
        RemovePropW(hwnd, PROP_ORIGPROC);
        RemovePropW(hwnd, PROP_REFCOUNT);
    } else {
        SetPropW(hwnd, PROP_REFCOUNT, (HANDLE)count);
    }
}

/* ── UTF-8 ↔ UTF-16 helpers ─────────────────────────────────────────── */

static wchar_t *utf8_to_wide(const char *s) {
    if (!s) return NULL;
    int len = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (len <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(len * sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, len);
    return w;
}

static char *wide_to_utf8(const wchar_t *w) {
    if (!w) return NULL;
    int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (len <= 0) return NULL;
    char *s = (char *)malloc(len);
    if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, len, NULL, NULL);
    return s;
}

/* ── Generic COM callback handler ────────────────────────────────────── */

static HRESULT STDMETHODCALLTYPE Handler_QueryInterface(
        Handler *this, const GUID *riid, void **ppv) {
    if (IsEqualGUID(riid, &IID_IUnknown_local) ||
        IsEqualGUID(riid, this->iid)) {
        *ppv = this;
        InterlockedIncrement(&this->ref);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE Handler_AddRef(Handler *this) {
    return InterlockedIncrement(&this->ref);
}

static ULONG STDMETHODCALLTYPE Handler_Release(Handler *this) {
    return InterlockedDecrement(&this->ref);
}

/* ── URL cache helper ────────────────────────────────────────────────── */

/* ICoreWebView2NavigationStartingEventArgs::get_Uri — slot 3 */
#define NAV_ARGS_GET_URI 3

static void cache_url_from_source(WebViewInstance *inst, void *webview) {
    if (!webview) return;
    wchar_t *wurl = NULL;
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, wchar_t **))(
        VTBL(webview)[WV_GET_SOURCE]))(webview, &wurl);
    if (FAILED(hr) || !wurl) return;
    char *utf8 = wide_to_utf8(wurl);
    CoTaskMemFree(wurl);
    if (utf8) {
        strncpy(inst->urlBuf, utf8, sizeof(inst->urlBuf) - 1);
        inst->urlBuf[sizeof(inst->urlBuf) - 1] = '\0';
        free(utf8);
    }
}

/* ── NavigationStarting handler ──────────────────────────────────────── */

static HRESULT STDMETHODCALLTYPE NavStart_Invoke(
        Handler *this, void *sender, void *args) {
    (void)sender;
    WebViewInstance *inst = this->inst;
    inst->isLoading = 1;

    /* Read the target URI from the event args (get_Source on sender
       still returns the old URL at this point). */
    if (args) {
        wchar_t *wurl = NULL;
        HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, wchar_t **))(
            VTBL(args)[NAV_ARGS_GET_URI]))(args, &wurl);
        if (SUCCEEDED(hr) && wurl) {
            char *utf8 = wide_to_utf8(wurl);
            CoTaskMemFree(wurl);
            if (utf8) {
                strncpy(inst->urlBuf, utf8, sizeof(inst->urlBuf) - 1);
                inst->urlBuf[sizeof(inst->urlBuf) - 1] = '\0';
                free(utf8);
            }
        }
    }
    return S_OK;
}

static void *navStartVtbl[] = {
    Handler_QueryInterface, Handler_AddRef, Handler_Release, NavStart_Invoke
};

/* ── NavigationCompleted handler ─────────────────────────────────────── */

static HRESULT STDMETHODCALLTYPE NavComp_Invoke(
        Handler *this, void *sender, void *args) {
    (void)args;
    WebViewInstance *inst = this->inst;
    inst->isLoading = 0;
    /* Update cached URL to the final URL (handles redirects). */
    cache_url_from_source(inst, sender);
    return S_OK;
}

static void *navCompVtbl[] = {
    Handler_QueryInterface, Handler_AddRef, Handler_Release, NavComp_Invoke
};

/* ── WebMessageReceived handler (title/favicon from injected script) ──── */

/* Parses a "T<title>" or "F <w> <h> <base64 RGBA>" message and caches it. */
static void handle_meta_message(WebViewInstance *inst, const wchar_t *wmsg) {
    char *msg = wide_to_utf8(wmsg);
    if (!msg) return;

    if (msg[0] == 'T') {
        EnterCriticalSection(&inst->metaMu);
        free(inst->title);
        inst->title = (msg[1] != '\0') ? strdup(msg + 1) : NULL;
        LeaveCriticalSection(&inst->metaMu);
        free(msg);
        goTitleChanged(inst->goHandle);
        return;
    }

    if (msg[0] == 'F') {
        char *p = msg + 1, *end = NULL;
        long w = strtol(p, &end, 10);
        if (end == p) { free(msg); return; }
        p = end;
        long h = strtol(p, &end, 10);
        if (end == p) { free(msg); return; }
        p = end;
        while (*p == ' ') p++;

        DWORD binLen = 0;
        if (w > 0 && h > 0 &&
            CryptStringToBinaryA(p, 0, CRYPT_STRING_BASE64, NULL, &binLen, NULL, NULL) &&
            binLen == (DWORD)(w * h * 4)) {
            uint8_t *rgba = (uint8_t *)malloc(binLen);
            if (rgba &&
                CryptStringToBinaryA(p, 0, CRYPT_STRING_BASE64, rgba, &binLen, NULL, NULL)) {
                EnterCriticalSection(&inst->metaMu);
                free(inst->favBuf);
                inst->favBuf = rgba;
                inst->favW = (int)w;
                inst->favH = (int)h;
                LeaveCriticalSection(&inst->metaMu);
                free(msg);
                goFaviconChanged(inst->goHandle);
                return;
            }
            free(rgba);
        }
    }

    free(msg);
}

static HRESULT STDMETHODCALLTYPE WebMsg_Invoke(
        Handler *this, void *sender, void *args) {
    (void)sender;
    if (!args) return S_OK;

    wchar_t *wmsg = NULL;
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, wchar_t **))(
        VTBL(args)[WVMSG_TRY_GET_STRING]))(args, &wmsg);
    if (SUCCEEDED(hr) && wmsg) {
        handle_meta_message(this->inst, wmsg);
        CoTaskMemFree(wmsg);
    }
    return S_OK;
}

static void *webMsgVtbl[] = {
    Handler_QueryInterface, Handler_AddRef, Handler_Release, WebMsg_Invoke
};

/* ── ProcessFailed handler (render process crash) ────────────────────── */

/* Only the death of the page's own render process is reported: the view
   survives that and can load another page, which is what an application's
   crash handler will want to do.  The other kinds are either not fatal to the
   page (GPU, utility) or take the whole WebView2 down with them (browser
   process), where there is nothing left to show an error in.  With no crash
   handler set WebView2 is left to show its own error page, as before. */
static HRESULT STDMETHODCALLTYPE ProcFailed_Invoke(
        Handler *this, void *sender, void *args) {
    (void)sender;
    if (!args) return S_OK;

    int kind = -1;
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, int *))(
        VTBL(args)[WVFAIL_GET_KIND]))(args, &kind);
    if (SUCCEEDED(hr) && kind == WVFAIL_KIND_RENDER_EXITED) {
        this->inst->isLoading = 0;
        goWebProcessTerminated(this->inst->goHandle, "crashed");
    }
    return S_OK;
}

static void *procFailedVtbl[] = {
    Handler_QueryInterface, Handler_AddRef, Handler_Release, ProcFailed_Invoke
};

/* ── AddScriptToExecuteOnDocumentCreated completion handler (no-op) ───── */

static HRESULT STDMETHODCALLTYPE AddScript_Invoke(
        Handler *this, HRESULT errorCode, LPCWSTR id) {
    (void)this; (void)errorCode; (void)id;
    return S_OK;
}

static void *addScriptVtbl[] = {
    Handler_QueryInterface, Handler_AddRef, Handler_Release, AddScript_Invoke
};

/* ── CapturePreview completion handler (page snapshot) ───────────────── */

/* Unlike the per-instance handlers above, one of these is allocated for each
   snapshot request and genuinely reference-counted: the picture may arrive
   (or the request be dropped) after the instance that asked for it has been
   destroyed, so it holds no pointer back to that instance. */
typedef struct {
    void     **lpVtbl;
    LONG       ref;
    IStream   *stream;      /* owned; receives the encoded PNG */
    uintptr_t  snapshotID;
} CaptureHandler;

static HRESULT STDMETHODCALLTYPE Capture_QueryInterface(
        CaptureHandler *this, const GUID *riid, void **ppv) {
    if (IsEqualGUID(riid, &IID_IUnknown_local) ||
        IsEqualGUID(riid, &IID_CaptureHandler)) {
        *ppv = this;
        InterlockedIncrement(&this->ref);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE Capture_AddRef(CaptureHandler *this) {
    return InterlockedIncrement(&this->ref);
}

static ULONG STDMETHODCALLTYPE Capture_Release(CaptureHandler *this) {
    LONG ref = InterlockedDecrement(&this->ref);
    if (ref == 0) {
        if (this->stream) IStream_Release(this->stream);
        free(this);
    }
    return ref;
}

static HRESULT STDMETHODCALLTYPE Capture_Invoke(
        CaptureHandler *this, HRESULT errorCode) {
    uint8_t *data = NULL;
    int size = 0;
    HGLOBAL mem = NULL;
    STATSTG stat;

    if (SUCCEEDED(errorCode) &&
        SUCCEEDED(IStream_Stat(this->stream, &stat, STATFLAG_NONAME)) &&
        stat.cbSize.QuadPart > 0 && stat.cbSize.QuadPart <= INT_MAX &&
        SUCCEEDED(GetHGlobalFromStream(this->stream, &mem)) && mem) {
        data = (uint8_t *)GlobalLock(mem);
        if (data) size = (int)stat.cbSize.QuadPart;
    }

    goSnapshotReady(this->snapshotID, data, size);

    if (data) GlobalUnlock(mem);
    return S_OK;
}

static void *captureVtbl[] = {
    Capture_QueryInterface, Capture_AddRef, Capture_Release, Capture_Invoke
};

/* ── ControllerCompleted handler ─────────────────────────────────────── */

static HRESULT STDMETHODCALLTYPE CtlCompleted_Invoke(
        Handler *this, HRESULT result, void *controller) {
    WebViewInstance *inst = this->inst;
    if (FAILED(result) || !controller) {
        fprintf(stderr, "WebView2: controller creation failed (0x%08lx)\n",
                result);
        inst->ready = 1;
        return S_OK;
    }

    inst->controller = controller;
    /* AddRef */
    ((ULONG (STDMETHODCALLTYPE *)(void *))(VTBL(controller)[1]))(controller);

    /* get_CoreWebView2 */
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, void **))(
        VTBL(controller)[CTL_GET_COREWEBVIEW2]))(controller, &inst->webView);
    if (FAILED(hr) || !inst->webView) {
        fprintf(stderr, "WebView2: get_CoreWebView2 failed (0x%08lx)\n", hr);
        inst->ready = 1;
        return S_OK;
    }

    /* Register navigation event handlers for IsLoading tracking. */
    long long token;
    ((HRESULT (STDMETHODCALLTYPE *)(void *, void *, long long *))(
        VTBL(inst->webView)[WV_ADD_NAV_STARTING]))(
            inst->webView, &inst->navStartHandler, &token);
    ((HRESULT (STDMETHODCALLTYPE *)(void *, void *, long long *))(
        VTBL(inst->webView)[WV_ADD_NAV_COMPLETED]))(
            inst->webView, &inst->navCompHandler, &token);

    /* Hear about the page's render process dying. */
    ((HRESULT (STDMETHODCALLTYPE *)(void *, void *, long long *))(
        VTBL(inst->webView)[WV_ADD_PROCESS_FAILED]))(
            inst->webView, &inst->procFailedHandler, &token);

    /* Receive title/favicon messages posted by the injected script, and inject
       that script at document creation for every page. */
    ((HRESULT (STDMETHODCALLTYPE *)(void *, void *, long long *))(
        VTBL(inst->webView)[WV_ADD_WEB_MESSAGE]))(
            inst->webView, &inst->webMsgHandler, &token);

    wchar_t *wscript = utf8_to_wide(FYNE_META_SCRIPT);
    if (wscript) {
        ((HRESULT (STDMETHODCALLTYPE *)(void *, LPCWSTR, void *))(
            VTBL(inst->webView)[WV_ADD_SCRIPT_ON_DOC]))(
                inst->webView, wscript, &inst->addScriptHandler);
        free(wscript);
    }

    inst->ready = 1;
    return S_OK;
}

static void *ctlCompletedVtbl[] = {
    Handler_QueryInterface, Handler_AddRef, Handler_Release,
    CtlCompleted_Invoke
};

/* ── EnvironmentCompleted handler ────────────────────────────────────── */

static HRESULT STDMETHODCALLTYPE EnvCompleted_Invoke(
        Handler *this, HRESULT result, void *env) {
    WebViewInstance *inst = this->inst;
    if (FAILED(result) || !env) {
        fprintf(stderr, "WebView2: environment creation failed (0x%08lx)\n",
                result);
        inst->ready = 1;
        return S_OK;
    }

    inst->environment = env;
    /* AddRef */
    ((ULONG (STDMETHODCALLTYPE *)(void *))(VTBL(env)[1]))(env);

    /* CreateCoreWebView2Controller(HWND, handler) */
    HRESULT hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, HWND, void *))(
        VTBL(env)[ENV_CREATE_CONTROLLER]))(env, inst->parentHwnd,
                                            &inst->ctlCompletedHandler);
    if (FAILED(hr)) {
        fprintf(stderr, "WebView2: CreateController call failed (0x%08lx)\n",
                hr);
        inst->ready = 1;
    }

    return S_OK;
}

static void *envCompletedVtbl[] = {
    Handler_QueryInterface, Handler_AddRef, Handler_Release,
    EnvCompleted_Invoke
};

/* ── WebView2 creation function types ────────────────────────────────── */

/* Exported by WebView2Loader.dll (public SDK API). */
typedef HRESULT (STDMETHODCALLTYPE *CreateWebView2EnvironmentFunc)(
    LPCWSTR, LPCWSTR, void *, void *);

/* Exported by EmbeddedBrowserWebView.dll (runtime-internal API).
   Parameters (from disassembly of the x64 export):
     1. BOOL  — version-match flag          (use FALSE)
     2. int   — runtime type enum           (use 0 = auto)
     3. PCWSTR — userDataFolder             (NULL for default)
     4. void* — ICoreWebView2EnvironmentOptions*  (NULL)
     5. void* — completion handler           (required, non-NULL) */
typedef HRESULT (STDMETHODCALLTYPE *CreateWebView2EnvironmentInternalFunc)(
    BOOL, int, LPCWSTR, void *, void *);

/*
 * find_webview2_module tries to load a DLL that exports
 * CreateCoreWebView2EnvironmentWithOptions:
 *
 *  1. WebView2Loader.dll (app directory or PATH)
 *  2. EmbeddedBrowserWebView.dll from the WebView2 Runtime (registry)
 *  3. EmbeddedBrowserWebView.dll from the Edge browser (registry)
 */
static HMODULE find_webview2_module(void) {
    HMODULE h;

    /* 1. Try WebView2Loader.dll directly. */
    h = LoadLibraryW(L"WebView2Loader.dll");
    if (h) return h;

    /* 2–3. Look up WebView2 Runtime / Edge Stable in the registry.
       The entries live under WOW6432Node on 64-bit Windows, so we
       try both the native and 32-bit registry views. */
    static const wchar_t *subkeys[] = {
        L"SOFTWARE\\Microsoft\\EdgeUpdate\\ClientState\\"
            L"{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}",  /* WebView2 Runtime */
        L"SOFTWARE\\Microsoft\\EdgeUpdate\\ClientState\\"
            L"{56EB18F8-B008-4CBD-B6D2-8C97FE7E9062}",  /* Edge Stable */
        NULL
    };
    static const HKEY roots[] = { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER };
    static const REGSAM views[] = { KEY_WOW64_32KEY, KEY_WOW64_64KEY, 0 };

#ifdef _WIN64
    static const wchar_t *arch = L"x64";
#else
    static const wchar_t *arch = L"x86";
#endif

    for (int r = 0; r < 2; r++) {
        for (int s = 0; subkeys[s]; s++) {
            for (int v = 0; v < 3; v++) {
                HKEY key;
                if (RegOpenKeyExW(roots[r], subkeys[s], 0,
                                  KEY_READ | views[v],
                                  &key) != ERROR_SUCCESS)
                    continue;

                wchar_t val[MAX_PATH];
                DWORD size, type;
                wchar_t dll[MAX_PATH * 2];

                /* Try the "EBWebView" value (full install path). */
                size = sizeof(val);
                if (RegQueryValueExW(key, L"EBWebView", NULL, &type,
                                     (BYTE *)val, &size) == ERROR_SUCCESS
                    && type == REG_SZ && val[0]) {
                    _snwprintf(dll, MAX_PATH * 2,
                        L"%s\\EBWebView\\%s\\EmbeddedBrowserWebView.dll",
                        val, arch);
                    h = LoadLibraryW(dll);
                    if (h) { RegCloseKey(key); return h; }
                }

                /* Try the "pv" value (version) and probe known paths. */
                size = sizeof(val);
                if (RegQueryValueExW(key, L"pv", NULL, &type,
                                     (BYTE *)val, &size) == ERROR_SUCCESS
                    && type == REG_SZ && val[0]) {
                    static const wchar_t *products[] = {
                        L"EdgeWebView", L"Edge", NULL
                    };
                    static const wchar_t *envvars[] = {
                        L"ProgramFiles(x86)", L"ProgramFiles",
                        L"LOCALAPPDATA", NULL
                    };
                    for (int p = 0; products[p]; p++) {
                        for (int e = 0; envvars[e]; e++) {
                            wchar_t base[MAX_PATH];
                            if (!GetEnvironmentVariableW(envvars[e],
                                                         base, MAX_PATH))
                                continue;
                            _snwprintf(dll, MAX_PATH * 2,
                                L"%s\\Microsoft\\%s\\Application\\%s\\"
                                L"EBWebView\\%s\\"
                                L"EmbeddedBrowserWebView.dll",
                                base, products[p], val, arch);
                            h = LoadLibraryW(dll);
                            if (h) { RegCloseKey(key); return h; }
                        }
                    }
                }

                RegCloseKey(key);
            }
        }
    }

    return NULL;
}

/* ── Public API ──────────────────────────────────────────────────────── */

WebViewInstance *WebView_Create(uintptr_t hwnd, uintptr_t goHandle) {
    if (!hwnd) return NULL;

    WebViewInstance *inst = calloc(1, sizeof *inst);
    if (!inst) return NULL;
    inst->parentHwnd = (HWND)(uintptr_t)hwnd;
    inst->goHandle   = goHandle;
    InitializeCriticalSection(&inst->metaMu);

    /* Wire up the per-instance COM handlers (shared vtables, instance
       back-pointer). */
    inst->envCompletedHandler =
        (Handler){ envCompletedVtbl, 1, &IID_EnvHandler,      inst };
    inst->ctlCompletedHandler =
        (Handler){ ctlCompletedVtbl, 1, &IID_CtlHandler,      inst };
    inst->navStartHandler =
        (Handler){ navStartVtbl,     1, &IID_NavStartHandler, inst };
    inst->navCompHandler =
        (Handler){ navCompVtbl,      1, &IID_NavCompHandler,  inst };
    inst->webMsgHandler =
        (Handler){ webMsgVtbl,       1, &IID_WebMsgHandler,   inst };
    inst->addScriptHandler =
        (Handler){ addScriptVtbl,    1, &IID_IUnknown_local,  inst };
    inst->procFailedHandler =
        (Handler){ procFailedVtbl,   1, &IID_ProcFailedHandler, inst };

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    HMODULE loader = find_webview2_module();
    if (!loader) {
        fprintf(stderr,
                "WebView2: could not find WebView2Loader.dll or "
                "EmbeddedBrowserWebView.dll\n");
        WebView_Destroy(inst);
        return NULL;
    }

    HRESULT hr;

    /* Try the public API first (WebView2Loader.dll). */
    CreateWebView2EnvironmentFunc createEnv =
        (CreateWebView2EnvironmentFunc)GetProcAddress(
            loader, "CreateCoreWebView2EnvironmentWithOptions");
    if (createEnv) {
        hr = createEnv(NULL, NULL, NULL, &inst->envCompletedHandler);
    } else {
        /* Fall back to the runtime-internal export
           (EmbeddedBrowserWebView.dll). */
        CreateWebView2EnvironmentInternalFunc createInternal =
            (CreateWebView2EnvironmentInternalFunc)GetProcAddress(
                loader, "CreateWebViewEnvironmentWithOptionsInternal");
        if (!createInternal) {
            fprintf(stderr,
                    "WebView2: no usable creation function found\n");
            FreeLibrary(loader);
            WebView_Destroy(inst);
            return NULL;
        }
        hr = createInternal(FALSE, 0, NULL, NULL, &inst->envCompletedHandler);
    }
    if (FAILED(hr)) {
        fprintf(stderr,
                "WebView2: CreateCoreWebView2EnvironmentWithOptions "
                "failed (0x%08lx)\n", hr);
        WebView_Destroy(inst);
        return NULL;
    }

    /* Pump the message loop until the async creation sequence completes.
       A timeout prevents hanging if something goes wrong. */
    DWORD start = GetTickCount();
    MSG msg;
    while (!inst->ready) {
        if (GetTickCount() - start > 10000) {
            fprintf(stderr, "WebView2: creation timed out\n");
            break;
        }
        if (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        } else {
            Sleep(1);
        }
    }

    /* If the core view never came up, there is nothing usable to hand back. */
    if (!inst->webView) {
        WebView_Destroy(inst);
        return NULL;
    }

    /* Subclass the parent HWND so clicks on the Fyne area reclaim
       keyboard focus from the WebView2 child window. */
    subclass_attach(inst->parentHwnd);
    inst->subclassed = 1;

    /* Undo the initial focus steal — return focus to GLFW. */
    SetFocus(inst->parentHwnd);

    return inst;
}

void WebView_Destroy(WebViewInstance *inst) {
    if (!inst) return;

    /* Closing the controller tears down the WebView2 child HWND and the
       underlying browser process resources for this view. */
    if (inst->controller) {
        ((HRESULT (STDMETHODCALLTYPE *)(void *))(
            VTBL(inst->controller)[CTL_CLOSE]))(inst->controller);
        ((ULONG (STDMETHODCALLTYPE *)(void *))(
            VTBL(inst->controller)[2]))(inst->controller); /* Release */
        inst->controller = NULL;
    }
    if (inst->webView) {
        ((ULONG (STDMETHODCALLTYPE *)(void *))(
            VTBL(inst->webView)[2]))(inst->webView); /* Release */
        inst->webView = NULL;
    }
    if (inst->environment) {
        ((ULONG (STDMETHODCALLTYPE *)(void *))(
            VTBL(inst->environment)[2]))(inst->environment); /* Release */
        inst->environment = NULL;
    }

    if (inst->subclassed) {
        subclass_detach(inst->parentHwnd);
        inst->subclassed = 0;
    }

    free(inst->title);
    free(inst->favBuf);
    DeleteCriticalSection(&inst->metaMu);

    free(inst);
}

void WebView_SetFrame(WebViewInstance *inst, double x, double y, double width, double height) {
    if (!inst || !inst->controller) return;

    RECT bounds;
    bounds.left   = (LONG)x;
    bounds.top    = (LONG)y;
    bounds.right  = (LONG)(x + width);
    bounds.bottom = (LONG)(y + height);

    ((HRESULT (STDMETHODCALLTYPE *)(void *, RECT))(
        VTBL(inst->controller)[CTL_PUT_BOUNDS]))(inst->controller, bounds);
}

void WebView_SetVisible(WebViewInstance *inst, int visible) {
    if (!inst || !inst->controller) return;

    /* Only one tab is shown at a time, so hiding the deselected controllers
       removes the overlap — no child-HWND z-order juggling required. */
    ((HRESULT (STDMETHODCALLTYPE *)(void *, BOOL))(
        VTBL(inst->controller)[CTL_PUT_IS_VISIBLE]))(
            inst->controller, visible ? TRUE : FALSE);
}

void WebView_SetDarkMode(WebViewInstance *inst, int dark) {
    /* WebView2 follows the OS preferred color scheme by default. */
    (void)inst;
    (void)dark;
}

void WebView_Navigate(WebViewInstance *inst, const char *url) {
    if (!inst || !url || !inst->webView) return;

    const char *u = url;
    char buf[4096];
    if (strncmp(url, "http://", 7) != 0 &&
        strncmp(url, "https://", 8) != 0) {
        snprintf(buf, sizeof(buf), "https://%s", url);
        u = buf;
    }

    wchar_t *wurl = utf8_to_wide(u);
    if (!wurl) return;

    ((HRESULT (STDMETHODCALLTYPE *)(void *, LPCWSTR))(
        VTBL(inst->webView)[WV_NAVIGATE]))(inst->webView, wurl);
    free(wurl);
}

void WebView_GoBack(WebViewInstance *inst) {
    if (inst && inst->webView)
        ((HRESULT (STDMETHODCALLTYPE *)(void *))(
            VTBL(inst->webView)[WV_GOBACK]))(inst->webView);
}

void WebView_GoForward(WebViewInstance *inst) {
    if (inst && inst->webView)
        ((HRESULT (STDMETHODCALLTYPE *)(void *))(
            VTBL(inst->webView)[WV_GOFORWARD]))(inst->webView);
}

void WebView_Reload(WebViewInstance *inst) {
    if (inst && inst->webView)
        ((HRESULT (STDMETHODCALLTYPE *)(void *))(
            VTBL(inst->webView)[WV_RELOAD]))(inst->webView);
}

void WebView_Stop(WebViewInstance *inst) {
    if (inst && inst->webView)
        ((HRESULT (STDMETHODCALLTYPE *)(void *))(
            VTBL(inst->webView)[WV_STOP]))(inst->webView);
}

int WebView_IsLoading(WebViewInstance *inst) {
    return inst ? inst->isLoading : 0;
}

const char *WebView_GetURL(WebViewInstance *inst) {
    return inst ? inst->urlBuf : "";
}

void WebView_Snapshot(WebViewInstance *inst, uintptr_t snapshotID) {
    if (!inst || !inst->webView) return;

    CaptureHandler *handler = calloc(1, sizeof *handler);
    if (!handler) return;
    handler->lpVtbl     = captureVtbl;
    handler->ref        = 1;
    handler->snapshotID = snapshotID;

    /* A growable in-memory stream for WebView2 to write the PNG into. */
    HRESULT hr = CreateStreamOnHGlobal(NULL, TRUE, &handler->stream);
    if (SUCCEEDED(hr)) {
        /* CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG = 0,
                          IStream*, handler) */
        hr = ((HRESULT (STDMETHODCALLTYPE *)(void *, int, IStream *, void *))(
            VTBL(inst->webView)[WV_CAPTURE_PREVIEW]))(
                inst->webView, 0, handler->stream, handler);
    }
    if (FAILED(hr)) {
        /* No completion will follow, so report the failure ourselves. */
        goSnapshotReady(snapshotID, NULL, 0);
    }
    /* Drop our reference; WebView2 holds its own until it has called back. */
    Capture_Release(handler);
}

char *WebView_CopyTitle(WebViewInstance *inst) {
    if (!inst) return NULL;
    EnterCriticalSection(&inst->metaMu);
    char *t = inst->title ? strdup(inst->title) : NULL;
    LeaveCriticalSection(&inst->metaMu);
    return t;
}

const uint8_t *WebView_LockFavicon(WebViewInstance *inst, int *out_w, int *out_h) {
    if (!inst) return NULL;
    EnterCriticalSection(&inst->metaMu);
    if (!inst->favBuf) {
        LeaveCriticalSection(&inst->metaMu);
        return NULL;
    }
    *out_w = inst->favW;
    *out_h = inst->favH;
    return inst->favBuf;   /* caller holds metaMu until WebView_UnlockFavicon */
}

void WebView_UnlockFavicon(WebViewInstance *inst) {
    if (!inst) return;
    LeaveCriticalSection(&inst->metaMu);
}

void WebView_Focus(WebViewInstance *inst) {
    if (!inst || !inst->controller) return;
    /* COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC = 0 */
    ((HRESULT (STDMETHODCALLTYPE *)(void *, int))(
        VTBL(inst->controller)[CTL_MOVE_FOCUS]))(inst->controller, 0);
}

void WebView_Unfocus(WebViewInstance *inst) {
    if (!inst || !inst->parentHwnd) return;
    /* Return keyboard focus to the parent (Fyne/GLFW) window. */
    SetFocus(inst->parentHwnd);
}
