#include "webview_android.h"
#include <android/log.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "WebViewNative"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

/* ── Process-wide JNI state ────────────────────────────────────────── */

static JavaVM   *_jvm;
static jobject   _activity;   /* global ref */
static jclass    _helperCls;  /* global ref to embedded Runnable class */
static jclass    _clientCls;  /* global ref to embedded WebViewClient class, or NULL */
static jclass    _chromeCls;  /* global ref to embedded WebChromeClient class, or NULL */
static int       _statusBarH; /* status bar height in pixels */

/* ── Per-instance state ────────────────────────────────────────────── */

struct WebViewInstance {
    jobject webView;     /* global ref, NULL until created */
    jobject themeCtx;    /* global ref: the themed context the view was made with */
    jobject windowMgr;   /* global ref, NULL until created */
    /* Heap-allocated and of any length (a data: URL can run to megabytes), or
       NULL.  Written on the UI thread, read from Go: urlMu guards the pointer. */
    char   *currentURL;
    pthread_mutex_t urlMu;
    /* The page that failed to load while our error page stands in for it, so
       that a reload tries it again.  UI thread only. */
    char   *failedURL;
    int     loading;
    int     createRequested;
    int     destroyed;

    uintptr_t goHandle;  /* opaque token for goWebProcessTerminated */

    /* The last frame and theme applied, so they can be put back on the
       replacement WebView after a renderer crash.  UI thread only. */
    double  fx, fy, fw, fh;
    int     haveFrame;
    int     dark;
    int     hidden;
    int     focusable;   /* the view's window may take keyboard focus */

    /* Fullscreen: the page's fullscreen element arrives as a view of its own
       (customView), shown in a window covering the screen.  UI thread only,
       but for fullscreen, which Go reads. */
    jobject chromeClient;    /* global ref, identifies the instance in callbacks */
    jobject customView;      /* global ref while fullscreen */
    jobject customCallback;  /* global ref while fullscreen */
    int     fullscreen;
};

/* Exported from Go. */
extern int goWebProcessTerminated(uintptr_t goHandle, const char *reason);

/* ── Instance registry ─────────────────────────────────────────────── */

#define MAX_INSTANCES 32
static WebViewInstance *_instances[MAX_INSTANCES];
static int              _instanceCount;
static pthread_mutex_t  _instMu = PTHREAD_MUTEX_INITIALIZER;

static void register_instance(WebViewInstance *inst) {
    pthread_mutex_lock(&_instMu);
    if (_instanceCount < MAX_INSTANCES)
        _instances[_instanceCount++] = inst;
    pthread_mutex_unlock(&_instMu);
}

static void unregister_instance(WebViewInstance *inst) {
    pthread_mutex_lock(&_instMu);
    for (int i = 0; i < _instanceCount; i++) {
        if (_instances[i] == inst) {
            _instances[i] = _instances[--_instanceCount];
            break;
        }
    }
    pthread_mutex_unlock(&_instMu);
}

/* ── Async command queue ──────────────────────────────────────────── */

enum {
    CMD_CREATE = 0,
    CMD_DESTROY,
    CMD_SET_FRAME,
    CMD_SET_DARK,
    CMD_SET_VISIBLE,   /* intVal = visible */
    CMD_NAVIGATE,
    CMD_GO_BACK,
    CMD_GO_FORWARD,
    CMD_RELOAD,
    CMD_STOP,
    CMD_REVIVE,   /* replace a WebView whose renderer died; intVal = crashed */
    CMD_REFRESH,  /* nothing to do but the state refresh that follows every run */
    CMD_EXIT_FULLSCREEN,
};

typedef struct {
    WebViewInstance *inst;
    int type;
    double x, y, w, h;
    int intVal;
    char *url;   /* CMD_NAVIGATE: heap-allocated, owned by the entry */
} QEntry;

#define Q_CAP 64
static QEntry _q[Q_CAP];
static int _qHead, _qTail;
static pthread_mutex_t _qMu = PTHREAD_MUTEX_INITIALIZER;
static int _uiPosted;

/*
 * Embedded DEX bytecode for the three helper classes below, since a pure-cgo
 * package has nowhere else to put Java.  R runs the command queue on the UI
 * thread; C is the WebViewClient, which must be a subclass to hear about the
 * renderer dying (and to stop that taking the whole app down with it) and
 * about pages that fail to load.  It doubles as the view's touch listener,
 * which is how the view's window takes and gives up keyboard focus.
 *
 *   public class R implements java.lang.Runnable {
 *       public static native void n();
 *       public R() { super(); }
 *       public void run() { R.n(); }
 *   }
 *
 *   public class C extends android.webkit.WebViewClient
 *           implements android.view.View.OnTouchListener {
 *       public static native boolean g(Object view, boolean crashed);
 *       public static native void e(Object view, String url, String description);
 *       public static native void t(Object view, boolean outside);
 *       public C() { super(); }
 *       public boolean onRenderProcessGone(android.webkit.WebView view,
 *               android.webkit.RenderProcessGoneDetail detail) {
 *           return C.g(view, detail.didCrash());
 *       }
 *       public void onReceivedError(android.webkit.WebView view,
 *               android.webkit.WebResourceRequest request,
 *               android.webkit.WebResourceError error) {
 *           if (request.isForMainFrame())
 *               C.e(view, request.getUrl().toString(), error.getDescription().toString());
 *       }
 *       public boolean onTouch(android.view.View view, android.view.MotionEvent event) {
 *           int action = event.getActionMasked();
 *           if (action == android.view.MotionEvent.ACTION_DOWN)
 *               C.t(view, false);
 *           else if (action == android.view.MotionEvent.ACTION_OUTSIDE)
 *               C.t(view, true);
 *           return false;
 *       }
 *   }
 *
 * W is the WebChromeClient.  A page is only told that fullscreen is available
 * when onShowCustomView is overridden; it hands over the view to show.
 *
 *   public class W extends android.webkit.WebChromeClient {
 *       public static native void s(Object client, Object view, Object callback);
 *       public static native void h(Object client);
 *       public W() { super(); }
 *       public void onShowCustomView(android.view.View view,
 *               android.webkit.WebChromeClient.CustomViewCallback callback) {
 *           W.s(this, view, callback);
 *       }
 *       public void onHideCustomView() { W.h(this); }
 *   }
 *
 * To regenerate: compile all three with javac against android.jar, then
 *   d8 --release --min-api 26 --lib android.jar --output out R.class C.class W.class
 * and dump out/classes.dex here.
 */
static const unsigned char _dex[] = {
    0x64, 0x65, 0x78, 0x0a, 0x30, 0x33, 0x38, 0x00, 0x0c, 0x84, 0x2b, 0x0f,
    0x74, 0x83, 0x3d, 0xc0, 0xa6, 0x9d, 0xa8, 0x50, 0xca, 0x14, 0x3c, 0x61,
    0x76, 0xac, 0x7f, 0x64, 0x3a, 0xa0, 0xd3, 0x42, 0x7c, 0x09, 0x00, 0x00,
    0x70, 0x00, 0x00, 0x00, 0x78, 0x56, 0x34, 0x12, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xe8, 0x08, 0x00, 0x00, 0x33, 0x00, 0x00, 0x00,
    0x70, 0x00, 0x00, 0x00, 0x15, 0x00, 0x00, 0x00, 0x3c, 0x01, 0x00, 0x00,
    0x0f, 0x00, 0x00, 0x00, 0x90, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x19, 0x00, 0x00, 0x00, 0x44, 0x02, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x00, 0x0c, 0x03, 0x00, 0x00, 0x10, 0x06, 0x00, 0x00,
    0x6c, 0x03, 0x00, 0x00, 0x24, 0x05, 0x00, 0x00, 0x2c, 0x05, 0x00, 0x00,
    0x34, 0x05, 0x00, 0x00, 0x37, 0x05, 0x00, 0x00, 0x3a, 0x05, 0x00, 0x00,
    0x3f, 0x05, 0x00, 0x00, 0x44, 0x05, 0x00, 0x00, 0x49, 0x05, 0x00, 0x00,
    0x5c, 0x05, 0x00, 0x00, 0x78, 0x05, 0x00, 0x00, 0x9d, 0x05, 0x00, 0x00,
    0xb2, 0x05, 0x00, 0x00, 0xdc, 0x05, 0x00, 0x00, 0x11, 0x06, 0x00, 0x00,
    0x33, 0x06, 0x00, 0x00, 0x56, 0x06, 0x00, 0x00, 0x7b, 0x06, 0x00, 0x00,
    0x95, 0x06, 0x00, 0x00, 0xb5, 0x06, 0x00, 0x00, 0xcf, 0x06, 0x00, 0x00,
    0xe3, 0x06, 0x00, 0x00, 0xf9, 0x06, 0x00, 0x00, 0x0d, 0x07, 0x00, 0x00,
    0x15, 0x07, 0x00, 0x00, 0x18, 0x07, 0x00, 0x00, 0x1c, 0x07, 0x00, 0x00,
    0x21, 0x07, 0x00, 0x00, 0x27, 0x07, 0x00, 0x00, 0x2c, 0x07, 0x00, 0x00,
    0x34, 0x07, 0x00, 0x00, 0x37, 0x07, 0x00, 0x00, 0x3c, 0x07, 0x00, 0x00,
    0x41, 0x07, 0x00, 0x00, 0x4b, 0x07, 0x00, 0x00, 0x4e, 0x07, 0x00, 0x00,
    0x51, 0x07, 0x00, 0x00, 0x62, 0x07, 0x00, 0x00, 0x72, 0x07, 0x00, 0x00,
    0x7a, 0x07, 0x00, 0x00, 0x7d, 0x07, 0x00, 0x00, 0x8d, 0x07, 0x00, 0x00,
    0x90, 0x07, 0x00, 0x00, 0xa2, 0x07, 0x00, 0x00, 0xb3, 0x07, 0x00, 0x00,
    0xc8, 0x07, 0x00, 0x00, 0xda, 0x07, 0x00, 0x00, 0xe3, 0x07, 0x00, 0x00,
    0xe8, 0x07, 0x00, 0x00, 0xeb, 0x07, 0x00, 0x00, 0xee, 0x07, 0x00, 0x00,
    0xf8, 0x07, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
    0x05, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00,
    0x08, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00,
    0x0b, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00,
    0x0e, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,
    0x11, 0x00, 0x00, 0x00, 0x12, 0x00, 0x00, 0x00, 0x13, 0x00, 0x00, 0x00,
    0x14, 0x00, 0x00, 0x00, 0x15, 0x00, 0x00, 0x00, 0x17, 0x00, 0x00, 0x00,
    0x1d, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x12, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x17, 0x00, 0x00, 0x00, 0x13, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x19, 0x00, 0x00, 0x00, 0x13, 0x00, 0x00, 0x00,
    0xd8, 0x04, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0x13, 0x00, 0x00, 0x00,
    0xe0, 0x04, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x13, 0x00, 0x00, 0x00,
    0xec, 0x04, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0x13, 0x00, 0x00, 0x00,
    0xf4, 0x04, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0x13, 0x00, 0x00, 0x00,
    0x00, 0x05, 0x00, 0x00, 0x1b, 0x00, 0x00, 0x00, 0x13, 0x00, 0x00, 0x00,
    0x0c, 0x05, 0x00, 0x00, 0x1d, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
    0x14, 0x05, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
    0x1c, 0x05, 0x00, 0x00, 0x1f, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00,
    0x0c, 0x05, 0x00, 0x00, 0x01, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x09, 0x00, 0x21, 0x00, 0x00, 0x00, 0x01, 0x00, 0x0e, 0x00,
    0x22, 0x00, 0x00, 0x00, 0x01, 0x00, 0x06, 0x00, 0x2a, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x0d, 0x00, 0x2b, 0x00, 0x00, 0x00, 0x01, 0x00, 0x0c, 0x00,
    0x2d, 0x00, 0x00, 0x00, 0x01, 0x00, 0x0a, 0x00, 0x30, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x04, 0x00,
    0x28, 0x00, 0x00, 0x00, 0x02, 0x00, 0x04, 0x00, 0x2e, 0x00, 0x00, 0x00,
    0x03, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x07, 0x00,
    0x26, 0x00, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x29, 0x00, 0x00, 0x00,
    0x03, 0x00, 0x05, 0x00, 0x2c, 0x00, 0x00, 0x00, 0x03, 0x00, 0x08, 0x00,
    0x2f, 0x00, 0x00, 0x00, 0x04, 0x00, 0x03, 0x00, 0x31, 0x00, 0x00, 0x00,
    0x05, 0x00, 0x00, 0x00, 0x23, 0x00, 0x00, 0x00, 0x08, 0x00, 0x0b, 0x00,
    0x20, 0x00, 0x00, 0x00, 0x0a, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x0b, 0x00, 0x02, 0x00, 0x24, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x01, 0x00,
    0x25, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x0b, 0x00, 0x27, 0x00, 0x00, 0x00,
    0x0e, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x03, 0x00,
    0x31, 0x00, 0x00, 0x00, 0x10, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00,
    0xc8, 0x04, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x9a, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0xd0, 0x04, 0x00, 0x00,
    0x16, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xbc, 0x08, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1c, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xce, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x03, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x00, 0x9c, 0x04, 0x00, 0x00,
    0x09, 0x00, 0x00, 0x00, 0x6e, 0x10, 0x11, 0x00, 0x02, 0x00, 0x0a, 0x02,
    0x71, 0x20, 0x02, 0x00, 0x21, 0x00, 0x0a, 0x01, 0x0f, 0x01, 0x00, 0x00,
    0x05, 0x00, 0x03, 0x00, 0x02, 0x00, 0x00, 0x00, 0xa2, 0x04, 0x00, 0x00,
    0x13, 0x00, 0x00, 0x00, 0x6e, 0x10, 0x10, 0x00, 0x04, 0x00, 0x0a, 0x04,
    0x12, 0x00, 0x39, 0x04, 0x06, 0x00, 0x71, 0x20, 0x06, 0x00, 0x03, 0x00,
    0x28, 0x08, 0x12, 0x41, 0x33, 0x14, 0x06, 0x00, 0x12, 0x14, 0x71, 0x20,
    0x06, 0x00, 0x43, 0x00, 0x0f, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00,
    0x01, 0x00, 0x00, 0x00, 0xaa, 0x04, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
    0x70, 0x10, 0x16, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x05, 0x00, 0x04, 0x00,
    0x03, 0x00, 0x00, 0x00, 0xae, 0x04, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00,
    0x72, 0x10, 0x15, 0x00, 0x03, 0x00, 0x0a, 0x00, 0x38, 0x00, 0x15, 0x00,
    0x72, 0x10, 0x14, 0x00, 0x03, 0x00, 0x0c, 0x03, 0x6e, 0x10, 0x0f, 0x00,
    0x03, 0x00, 0x0c, 0x03, 0x6e, 0x10, 0x13, 0x00, 0x04, 0x00, 0x0c, 0x04,
    0x72, 0x10, 0x17, 0x00, 0x04, 0x00, 0x0c, 0x04, 0x71, 0x30, 0x01, 0x00,
    0x32, 0x04, 0x0e, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,
    0xb6, 0x04, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x70, 0x10, 0x18, 0x00,
    0x00, 0x00, 0x0e, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xba, 0x04, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x71, 0x00, 0x08, 0x00,
    0x00, 0x00, 0x0e, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,
    0xba, 0x04, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x70, 0x10, 0x12, 0x00,
    0x00, 0x00, 0x0e, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,
    0xbe, 0x04, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x71, 0x10, 0x0b, 0x00,
    0x00, 0x00, 0x0e, 0x00, 0x03, 0x00, 0x03, 0x00, 0x03, 0x00, 0x00, 0x00,
    0xc2, 0x04, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x71, 0x30, 0x0e, 0x00,
    0x10, 0x02, 0x0e, 0x00, 0x09, 0x02, 0x00, 0x00, 0x0e, 0x00, 0x12, 0x02,
    0x00, 0x00, 0x0e, 0x79, 0x88, 0x00, 0x06, 0x00, 0x0e, 0x00, 0x0e, 0x03,
    0x00, 0x00, 0x00, 0x0e, 0x69, 0x00, 0x03, 0x00, 0x0e, 0x00, 0x04, 0x00,
    0x0e, 0x00, 0x09, 0x00, 0x0e, 0x00, 0x07, 0x02, 0x00, 0x00, 0x0e, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x11, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x07, 0x00, 0x09, 0x00,
    0x03, 0x00, 0x00, 0x00, 0x0d, 0x00, 0x0c, 0x00, 0x0b, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
    0x10, 0x00, 0x10, 0x00, 0x10, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
    0x10, 0x00, 0x12, 0x00, 0x12, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00,
    0x10, 0x00, 0x14, 0x00, 0x02, 0x00, 0x00, 0x00, 0x07, 0x00, 0x05, 0x00,
    0x02, 0x00, 0x00, 0x00, 0x0d, 0x00, 0x08, 0x00, 0x06, 0x3c, 0x69, 0x6e,
    0x69, 0x74, 0x3e, 0x00, 0x06, 0x43, 0x2e, 0x6a, 0x61, 0x76, 0x61, 0x00,
    0x01, 0x49, 0x00, 0x01, 0x4c, 0x00, 0x03, 0x4c, 0x43, 0x3b, 0x00, 0x03,
    0x4c, 0x52, 0x3b, 0x00, 0x03, 0x4c, 0x57, 0x3b, 0x00, 0x11, 0x4c, 0x61,
    0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x2f, 0x6e, 0x65, 0x74, 0x2f, 0x55,
    0x72, 0x69, 0x3b, 0x00, 0x1a, 0x4c, 0x61, 0x6e, 0x64, 0x72, 0x6f, 0x69,
    0x64, 0x2f, 0x76, 0x69, 0x65, 0x77, 0x2f, 0x4d, 0x6f, 0x74, 0x69, 0x6f,
    0x6e, 0x45, 0x76, 0x65, 0x6e, 0x74, 0x3b, 0x00, 0x23, 0x4c, 0x61, 0x6e,
    0x64, 0x72, 0x6f, 0x69, 0x64, 0x2f, 0x76, 0x69, 0x65, 0x77, 0x2f, 0x56,
    0x69, 0x65, 0x77, 0x24, 0x4f, 0x6e, 0x54, 0x6f, 0x75, 0x63, 0x68, 0x4c,
    0x69, 0x73, 0x74, 0x65, 0x6e, 0x65, 0x72, 0x3b, 0x00, 0x13, 0x4c, 0x61,
    0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x2f, 0x76, 0x69, 0x65, 0x77, 0x2f,
    0x56, 0x69, 0x65, 0x77, 0x3b, 0x00, 0x28, 0x4c, 0x61, 0x6e, 0x64, 0x72,
    0x6f, 0x69, 0x64, 0x2f, 0x77, 0x65, 0x62, 0x6b, 0x69, 0x74, 0x2f, 0x52,
    0x65, 0x6e, 0x64, 0x65, 0x72, 0x50, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73,
    0x47, 0x6f, 0x6e, 0x65, 0x44, 0x65, 0x74, 0x61, 0x69, 0x6c, 0x3b, 0x00,
    0x33, 0x4c, 0x61, 0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x2f, 0x77, 0x65,
    0x62, 0x6b, 0x69, 0x74, 0x2f, 0x57, 0x65, 0x62, 0x43, 0x68, 0x72, 0x6f,
    0x6d, 0x65, 0x43, 0x6c, 0x69, 0x65, 0x6e, 0x74, 0x24, 0x43, 0x75, 0x73,
    0x74, 0x6f, 0x6d, 0x56, 0x69, 0x65, 0x77, 0x43, 0x61, 0x6c, 0x6c, 0x62,
    0x61, 0x63, 0x6b, 0x3b, 0x00, 0x20, 0x4c, 0x61, 0x6e, 0x64, 0x72, 0x6f,
    0x69, 0x64, 0x2f, 0x77, 0x65, 0x62, 0x6b, 0x69, 0x74, 0x2f, 0x57, 0x65,
    0x62, 0x43, 0x68, 0x72, 0x6f, 0x6d, 0x65, 0x43, 0x6c, 0x69, 0x65, 0x6e,
    0x74, 0x3b, 0x00, 0x21, 0x4c, 0x61, 0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64,
    0x2f, 0x77, 0x65, 0x62, 0x6b, 0x69, 0x74, 0x2f, 0x57, 0x65, 0x62, 0x52,
    0x65, 0x73, 0x6f, 0x75, 0x72, 0x63, 0x65, 0x45, 0x72, 0x72, 0x6f, 0x72,
    0x3b, 0x00, 0x23, 0x4c, 0x61, 0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64, 0x2f,
    0x77, 0x65, 0x62, 0x6b, 0x69, 0x74, 0x2f, 0x57, 0x65, 0x62, 0x52, 0x65,
    0x73, 0x6f, 0x75, 0x72, 0x63, 0x65, 0x52, 0x65, 0x71, 0x75, 0x65, 0x73,
    0x74, 0x3b, 0x00, 0x18, 0x4c, 0x61, 0x6e, 0x64, 0x72, 0x6f, 0x69, 0x64,
    0x2f, 0x77, 0x65, 0x62, 0x6b, 0x69, 0x74, 0x2f, 0x57, 0x65, 0x62, 0x56,
    0x69, 0x65, 0x77, 0x3b, 0x00, 0x1e, 0x4c, 0x61, 0x6e, 0x64, 0x72, 0x6f,
    0x69, 0x64, 0x2f, 0x77, 0x65, 0x62, 0x6b, 0x69, 0x74, 0x2f, 0x57, 0x65,
    0x62, 0x56, 0x69, 0x65, 0x77, 0x43, 0x6c, 0x69, 0x65, 0x6e, 0x74, 0x3b,
    0x00, 0x18, 0x4c, 0x6a, 0x61, 0x76, 0x61, 0x2f, 0x6c, 0x61, 0x6e, 0x67,
    0x2f, 0x43, 0x68, 0x61, 0x72, 0x53, 0x65, 0x71, 0x75, 0x65, 0x6e, 0x63,
    0x65, 0x3b, 0x00, 0x12, 0x4c, 0x6a, 0x61, 0x76, 0x61, 0x2f, 0x6c, 0x61,
    0x6e, 0x67, 0x2f, 0x4f, 0x62, 0x6a, 0x65, 0x63, 0x74, 0x3b, 0x00, 0x14,
    0x4c, 0x6a, 0x61, 0x76, 0x61, 0x2f, 0x6c, 0x61, 0x6e, 0x67, 0x2f, 0x52,
    0x75, 0x6e, 0x6e, 0x61, 0x62, 0x6c, 0x65, 0x3b, 0x00, 0x12, 0x4c, 0x6a,
    0x61, 0x76, 0x61, 0x2f, 0x6c, 0x61, 0x6e, 0x67, 0x2f, 0x53, 0x74, 0x72,
    0x69, 0x6e, 0x67, 0x3b, 0x00, 0x06, 0x52, 0x2e, 0x6a, 0x61, 0x76, 0x61,
    0x00, 0x01, 0x56, 0x00, 0x02, 0x56, 0x4c, 0x00, 0x03, 0x56, 0x4c, 0x4c,
    0x00, 0x04, 0x56, 0x4c, 0x4c, 0x4c, 0x00, 0x03, 0x56, 0x4c, 0x5a, 0x00,
    0x06, 0x57, 0x2e, 0x6a, 0x61, 0x76, 0x61, 0x00, 0x01, 0x5a, 0x00, 0x03,
    0x5a, 0x4c, 0x4c, 0x00, 0x03, 0x5a, 0x4c, 0x5a, 0x00, 0x08, 0x64, 0x69,
    0x64, 0x43, 0x72, 0x61, 0x73, 0x68, 0x00, 0x01, 0x65, 0x00, 0x01, 0x67,
    0x00, 0x0f, 0x67, 0x65, 0x74, 0x41, 0x63, 0x74, 0x69, 0x6f, 0x6e, 0x4d,
    0x61, 0x73, 0x6b, 0x65, 0x64, 0x00, 0x0e, 0x67, 0x65, 0x74, 0x44, 0x65,
    0x73, 0x63, 0x72, 0x69, 0x70, 0x74, 0x69, 0x6f, 0x6e, 0x00, 0x06, 0x67,
    0x65, 0x74, 0x55, 0x72, 0x6c, 0x00, 0x01, 0x68, 0x00, 0x0e, 0x69, 0x73,
    0x46, 0x6f, 0x72, 0x4d, 0x61, 0x69, 0x6e, 0x46, 0x72, 0x61, 0x6d, 0x65,
    0x00, 0x01, 0x6e, 0x00, 0x10, 0x6f, 0x6e, 0x48, 0x69, 0x64, 0x65, 0x43,
    0x75, 0x73, 0x74, 0x6f, 0x6d, 0x56, 0x69, 0x65, 0x77, 0x00, 0x0f, 0x6f,
    0x6e, 0x52, 0x65, 0x63, 0x65, 0x69, 0x76, 0x65, 0x64, 0x45, 0x72, 0x72,
    0x6f, 0x72, 0x00, 0x13, 0x6f, 0x6e, 0x52, 0x65, 0x6e, 0x64, 0x65, 0x72,
    0x50, 0x72, 0x6f, 0x63, 0x65, 0x73, 0x73, 0x47, 0x6f, 0x6e, 0x65, 0x00,
    0x10, 0x6f, 0x6e, 0x53, 0x68, 0x6f, 0x77, 0x43, 0x75, 0x73, 0x74, 0x6f,
    0x6d, 0x56, 0x69, 0x65, 0x77, 0x00, 0x07, 0x6f, 0x6e, 0x54, 0x6f, 0x75,
    0x63, 0x68, 0x00, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x73, 0x00, 0x01,
    0x74, 0x00, 0x08, 0x74, 0x6f, 0x53, 0x74, 0x72, 0x69, 0x6e, 0x67, 0x00,
    0x9f, 0x01, 0x7e, 0x7e, 0x44, 0x38, 0x7b, 0x22, 0x62, 0x61, 0x63, 0x6b,
    0x65, 0x6e, 0x64, 0x22, 0x3a, 0x22, 0x64, 0x65, 0x78, 0x22, 0x2c, 0x22,
    0x63, 0x6f, 0x6d, 0x70, 0x69, 0x6c, 0x61, 0x74, 0x69, 0x6f, 0x6e, 0x2d,
    0x6d, 0x6f, 0x64, 0x65, 0x22, 0x3a, 0x22, 0x72, 0x65, 0x6c, 0x65, 0x61,
    0x73, 0x65, 0x22, 0x2c, 0x22, 0x68, 0x61, 0x73, 0x2d, 0x63, 0x68, 0x65,
    0x63, 0x6b, 0x73, 0x75, 0x6d, 0x73, 0x22, 0x3a, 0x66, 0x61, 0x6c, 0x73,
    0x65, 0x2c, 0x22, 0x6d, 0x69, 0x6e, 0x2d, 0x61, 0x70, 0x69, 0x22, 0x3a,
    0x32, 0x36, 0x2c, 0x22, 0x73, 0x68, 0x61, 0x2d, 0x31, 0x22, 0x3a, 0x22,
    0x61, 0x37, 0x61, 0x64, 0x31, 0x38, 0x61, 0x37, 0x30, 0x34, 0x36, 0x30,
    0x62, 0x37, 0x39, 0x39, 0x64, 0x30, 0x34, 0x38, 0x32, 0x65, 0x34, 0x39,
    0x37, 0x63, 0x31, 0x30, 0x39, 0x61, 0x37, 0x35, 0x62, 0x66, 0x37, 0x66,
    0x39, 0x31, 0x64, 0x65, 0x22, 0x2c, 0x22, 0x76, 0x65, 0x72, 0x73, 0x69,
    0x6f, 0x6e, 0x22, 0x3a, 0x22, 0x38, 0x2e, 0x31, 0x30, 0x2e, 0x39, 0x2d,
    0x64, 0x65, 0x76, 0x22, 0x7d, 0x00, 0x00, 0x00, 0x04, 0x03, 0x00, 0x81,
    0x80, 0x04, 0xc8, 0x07, 0x01, 0x89, 0x02, 0x00, 0x01, 0x89, 0x02, 0x00,
    0x04, 0x89, 0x02, 0x00, 0x03, 0x01, 0xe0, 0x07, 0x01, 0x01, 0xec, 0x06,
    0x01, 0x01, 0x90, 0x07, 0x00, 0x00, 0x02, 0x01, 0x07, 0x81, 0x80, 0x04,
    0xa4, 0x08, 0x01, 0x89, 0x02, 0x00, 0x09, 0x01, 0xbc, 0x08, 0x00, 0x00,
    0x03, 0x02, 0x0a, 0x81, 0x80, 0x04, 0xd4, 0x08, 0x01, 0x89, 0x02, 0x00,
    0x03, 0x89, 0x02, 0x00, 0x0c, 0x01, 0xec, 0x08, 0x01, 0x01, 0x84, 0x09,
    0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x33, 0x00, 0x00, 0x00,
    0x70, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x15, 0x00, 0x00, 0x00,
    0x3c, 0x01, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00, 0x00,
    0x90, 0x01, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00, 0x19, 0x00, 0x00, 0x00,
    0x44, 0x02, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
    0x0c, 0x03, 0x00, 0x00, 0x01, 0x20, 0x00, 0x00, 0x09, 0x00, 0x00, 0x00,
    0x6c, 0x03, 0x00, 0x00, 0x03, 0x20, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
    0x9c, 0x04, 0x00, 0x00, 0x01, 0x10, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00,
    0xc8, 0x04, 0x00, 0x00, 0x02, 0x20, 0x00, 0x00, 0x33, 0x00, 0x00, 0x00,
    0x24, 0x05, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
    0x9a, 0x08, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0xe8, 0x08, 0x00, 0x00
};
#define DEX_SIZE 2428

/* ── JNI helpers ──────────────────────────────────────────────────── */

static JNIEnv *getEnv(void) {
    if (!_jvm) return NULL;
    JNIEnv *env = NULL;
    if ((*_jvm)->GetEnv(_jvm, (void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED)
        (*_jvm)->AttachCurrentThread(_jvm, &env, NULL);
    return env;
}

static int checkException(JNIEnv *env) {
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        return 1;
    }
    return 0;
}

static void postToUI(JNIEnv *env) {
    jmethodID init = (*env)->GetMethodID(env, _helperCls, "<init>", "()V");
    jobject r = (*env)->NewObject(env, _helperCls, init);
    if (checkException(env) || !r) return;

    jclass cls = (*env)->GetObjectClass(env, _activity);
    jmethodID run = (*env)->GetMethodID(env, cls, "runOnUiThread",
                                         "(Ljava/lang/Runnable;)V");
    (*env)->CallVoidMethod(env, _activity, run, r);
    checkException(env);
    (*env)->DeleteLocalRef(env, r);
    (*env)->DeleteLocalRef(env, cls);
}

static void enqueue(QEntry *e) {
    JNIEnv *env = getEnv();
    if (!env) { free(e->url); return; }

    pthread_mutex_lock(&_qMu);
    int next = (_qTail + 1) % Q_CAP;
    if (next == _qHead) {
        free(_q[_qHead].url);
        _qHead = (_qHead + 1) % Q_CAP; /* drop oldest */
    }
    _q[_qTail] = *e;
    _qTail = next;
    if (!_uiPosted) {
        postToUI(env);
        _uiPosted = 1;
    }
    pthread_mutex_unlock(&_qMu);
}

/* ── UI thread command handlers ───────────────────────────────────── */

/* android.R.style.Theme_DeviceDefault and Theme_DeviceDefault_Light */
static jint themeFor(int dark) {
    return dark ? (jint)16974120 : (jint)16974123;
}

static void uiCreateWebView(JNIEnv *env, WebViewInstance *inst) {
    if (inst->webView) return;

    jclass actCls = (*env)->GetObjectClass(env, _activity);

    /* Get window token for TYPE_APPLICATION_PANEL */
    jmethodID getWindow = (*env)->GetMethodID(env, actCls, "getWindow",
                                              "()Landroid/view/Window;");
    jobject window = (*env)->CallObjectMethod(env, _activity, getWindow);
    if (checkException(env) || !window) { (*env)->DeleteLocalRef(env, actCls); return; }

    jclass winCls = (*env)->GetObjectClass(env, window);
    jmethodID getDecor = (*env)->GetMethodID(env, winCls, "getDecorView",
                                             "()Landroid/view/View;");
    jobject decor = (*env)->CallObjectMethod(env, window, getDecor);
    (*env)->DeleteLocalRef(env, winCls);
    (*env)->DeleteLocalRef(env, window);
    if (checkException(env) || !decor) { (*env)->DeleteLocalRef(env, actCls); return; }

    jclass viewCls = (*env)->GetObjectClass(env, decor);
    jmethodID getToken = (*env)->GetMethodID(env, viewCls, "getWindowToken",
                                              "()Landroid/os/IBinder;");
    jobject token = (*env)->CallObjectMethod(env, decor, getToken);
    (*env)->DeleteLocalRef(env, viewCls);
    (*env)->DeleteLocalRef(env, decor);
    if (checkException(env) || !token) { (*env)->DeleteLocalRef(env, actCls); return; }

    /* WindowManager */
    jclass ctxCls = (*env)->FindClass(env, "android/content/Context");
    jfieldID wsSvcField = (*env)->GetStaticFieldID(env, ctxCls, "WINDOW_SERVICE",
                                                    "Ljava/lang/String;");
    jstring wsSvc = (jstring)(*env)->GetStaticObjectField(env, ctxCls, wsSvcField);
    jmethodID getSvc = (*env)->GetMethodID(env, actCls, "getSystemService",
                                            "(Ljava/lang/String;)Ljava/lang/Object;");
    jobject wm = (*env)->CallObjectMethod(env, _activity, getSvc, wsSvc);
    (*env)->DeleteLocalRef(env, wsSvc);
    (*env)->DeleteLocalRef(env, ctxCls);
    if (checkException(env) || !wm) {
        (*env)->DeleteLocalRef(env, token);
        (*env)->DeleteLocalRef(env, actCls);
        return;
    }
    inst->windowMgr = (*env)->NewGlobalRef(env, wm);
    (*env)->DeleteLocalRef(env, wm);

    /* Status bar height for coordinate adjustment (process-wide). */
    jmethodID getRes = (*env)->GetMethodID(env, actCls, "getResources",
                                            "()Landroid/content/res/Resources;");
    jobject res = (*env)->CallObjectMethod(env, _activity, getRes);
    if (!checkException(env) && res) {
        jclass resCls = (*env)->GetObjectClass(env, res);
        jmethodID getIdent = (*env)->GetMethodID(env, resCls, "getIdentifier",
                                                  "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)I");
        jstring sbName = (*env)->NewStringUTF(env, "status_bar_height");
        jstring sbType = (*env)->NewStringUTF(env, "dimen");
        jstring sbPkg  = (*env)->NewStringUTF(env, "android");
        jint resId = (*env)->CallIntMethod(env, res, getIdent, sbName, sbType, sbPkg);
        if (resId > 0) {
            jmethodID getDim = (*env)->GetMethodID(env, resCls, "getDimensionPixelSize", "(I)I");
            _statusBarH = (*env)->CallIntMethod(env, res, getDim, resId);
        }
        (*env)->DeleteLocalRef(env, sbPkg);
        (*env)->DeleteLocalRef(env, sbType);
        (*env)->DeleteLocalRef(env, sbName);
        (*env)->DeleteLocalRef(env, resCls);
        (*env)->DeleteLocalRef(env, res);
    }

    /* Create WebView */
    jclass wvCls = (*env)->FindClass(env, "android/webkit/WebView");
    if (checkException(env) || !wvCls) {
        (*env)->DeleteGlobalRef(env, inst->windowMgr); inst->windowMgr = NULL;
        (*env)->DeleteLocalRef(env, token);
        (*env)->DeleteLocalRef(env, actCls);
        return;
    }

    jmethodID wvInit = (*env)->GetMethodID(env, wvCls, "<init>",
                                           "(Landroid/content/Context;)V");
    /* The WebView takes prefers-color-scheme (which its own error pages follow
       too) from the theme of its context, not from the system, and the
       activity's theme says nothing either way.  So give it a context whose
       theme matches the application's. */
    if (inst->themeCtx) {   /* left by an earlier attempt that failed */
        (*env)->DeleteGlobalRef(env, inst->themeCtx);
        inst->themeCtx = NULL;
    }
    jobject ctx = NULL;
    jclass ctwCls = (*env)->FindClass(env, "android/view/ContextThemeWrapper");
    if (!checkException(env) && ctwCls) {
        jmethodID ctwInit = (*env)->GetMethodID(env, ctwCls, "<init>",
                                                "(Landroid/content/Context;I)V");
        ctx = (*env)->NewObject(env, ctwCls, ctwInit, _activity, themeFor(inst->dark));
        if (checkException(env)) ctx = NULL;
        (*env)->DeleteLocalRef(env, ctwCls);
    }
    if (ctx) {
        inst->themeCtx = (*env)->NewGlobalRef(env, ctx);
        (*env)->DeleteLocalRef(env, ctx);
    }

    jobject wv = (*env)->NewObject(env, wvCls, wvInit,
                                   inst->themeCtx ? inst->themeCtx : _activity);
    if (checkException(env) || !wv) {
        (*env)->DeleteGlobalRef(env, inst->windowMgr); inst->windowMgr = NULL;
        (*env)->DeleteLocalRef(env, wvCls);
        (*env)->DeleteLocalRef(env, token);
        (*env)->DeleteLocalRef(env, actCls);
        return;
    }
    inst->webView = (*env)->NewGlobalRef(env, wv);
    (*env)->DeleteLocalRef(env, wv);

    /* WebViewClient keeps navigation inside the WebView */
    /* Prefer our subclass, which also reports the renderer dying. */
    jclass wvcCls = _clientCls
        ? (jclass)(*env)->NewLocalRef(env, _clientCls)
        : (*env)->FindClass(env, "android/webkit/WebViewClient");
    if (!checkException(env) && wvcCls) {
        jmethodID wvcInit = (*env)->GetMethodID(env, wvcCls, "<init>", "()V");
        jobject wvc = (*env)->NewObject(env, wvcCls, wvcInit);
        if (!checkException(env) && wvc) {
            jmethodID setClient = (*env)->GetMethodID(env, wvCls, "setWebViewClient",
                                                       "(Landroid/webkit/WebViewClient;)V");
            (*env)->CallVoidMethod(env, inst->webView, setClient, wvc);
            checkException(env);
            if (_clientCls) {
                jmethodID setTouch = (*env)->GetMethodID(env, wvCls, "setOnTouchListener",
                                                          "(Landroid/view/View$OnTouchListener;)V");
                (*env)->CallVoidMethod(env, inst->webView, setTouch, wvc);
                checkException(env);
            }
            (*env)->DeleteLocalRef(env, wvc);
        }
        (*env)->DeleteLocalRef(env, wvcCls);
    }

    /* The WebChromeClient that makes fullscreen available to pages. */
    if (_chromeCls) {
        jmethodID wccInit = (*env)->GetMethodID(env, _chromeCls, "<init>", "()V");
        jobject wcc = (*env)->NewObject(env, _chromeCls, wccInit);
        if (!checkException(env) && wcc) {
            jmethodID setChrome = (*env)->GetMethodID(env, wvCls, "setWebChromeClient",
                                                       "(Landroid/webkit/WebChromeClient;)V");
            (*env)->CallVoidMethod(env, inst->webView, setChrome, wcc);
            if (!checkException(env))
                inst->chromeClient = (*env)->NewGlobalRef(env, wcc);
            (*env)->DeleteLocalRef(env, wcc);
        }
    }

    /* Enable JavaScript and DOM storage */
    jmethodID getSettings = (*env)->GetMethodID(env, wvCls, "getSettings",
                                                "()Landroid/webkit/WebSettings;");
    if (!checkException(env) && getSettings) {
        jobject settings = (*env)->CallObjectMethod(env, inst->webView, getSettings);
        if (!checkException(env) && settings) {
            jclass sCls = (*env)->GetObjectClass(env, settings);
            jmethodID setJS = (*env)->GetMethodID(env, sCls, "setJavaScriptEnabled", "(Z)V");
            if (setJS) (*env)->CallVoidMethod(env, settings, setJS, JNI_TRUE);
            jmethodID setDom = (*env)->GetMethodID(env, sCls, "setDomStorageEnabled", "(Z)V");
            if (setDom) (*env)->CallVoidMethod(env, settings, setDom, JNI_TRUE);
            checkException(env);
            (*env)->DeleteLocalRef(env, sCls);
            (*env)->DeleteLocalRef(env, settings);
        }
    }

    /* Add via WindowManager as a separate window layer above the GL surface.
     * TYPE_APPLICATION_PANEL = 1000, sub-window attached to the activity.
     * FLAGS: NOT_FOCUSABLE(0x8) | NOT_TOUCH_MODAL(0x20) | WATCH_OUTSIDE_TOUCH(0x40000)
     *        | HW_ACCELERATED(0x01000000)
     * The window starts unable to take focus, so the application's own
     * widgets keep the keyboard; see uiSetFocusable.
     * PixelFormat.TRANSLUCENT = -3 */
    jclass lpCls = (*env)->FindClass(env, "android/view/WindowManager$LayoutParams");
    jmethodID lpInit = (*env)->GetMethodID(env, lpCls, "<init>", "(IIIII)V");
    jobject lp = (*env)->NewObject(env, lpCls, lpInit,
                                   0, 0,
                                   (jint)1000,
                                   (jint)(0x8 | 0x20 | 0x40000 | 0x01000000),
                                   (jint)-3);
    if (checkException(env) || !lp) {
        (*env)->DeleteGlobalRef(env, inst->webView); inst->webView = NULL;
        (*env)->DeleteGlobalRef(env, inst->windowMgr); inst->windowMgr = NULL;
        (*env)->DeleteLocalRef(env, lpCls);
        (*env)->DeleteLocalRef(env, wvCls);
        (*env)->DeleteLocalRef(env, token);
        (*env)->DeleteLocalRef(env, actCls);
        return;
    }

    jfieldID tokenField = (*env)->GetFieldID(env, lpCls, "token", "Landroid/os/IBinder;");
    (*env)->SetObjectField(env, lp, tokenField, token);

    jfieldID gravField = (*env)->GetFieldID(env, lpCls, "gravity", "I");
    (*env)->SetIntField(env, lp, gravField, 0x33); /* TOP | LEFT */

    jclass wmCls = (*env)->FindClass(env, "android/view/ViewManager");
    jmethodID addView = (*env)->GetMethodID(env, wmCls, "addView",
                                            "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V");
    (*env)->CallVoidMethod(env, inst->windowMgr, addView, inst->webView, lp);
    if (checkException(env)) {
        (*env)->DeleteGlobalRef(env, inst->webView); inst->webView = NULL;
        (*env)->DeleteGlobalRef(env, inst->windowMgr); inst->windowMgr = NULL;
    }
    inst->focusable = 0;

    (*env)->DeleteLocalRef(env, wmCls);
    (*env)->DeleteLocalRef(env, lp);
    (*env)->DeleteLocalRef(env, lpCls);
    (*env)->DeleteLocalRef(env, wvCls);
    (*env)->DeleteLocalRef(env, token);
    (*env)->DeleteLocalRef(env, actCls);
}

/* Takes the fullscreen view, if there is one, back off the screen. */
static void uiRemoveCustomView(JNIEnv *env, WebViewInstance *inst) {
    if (inst->customView) {
        if (inst->windowMgr) {
            jclass wmCls = (*env)->FindClass(env, "android/view/ViewManager");
            jmethodID removeView = (*env)->GetMethodID(env, wmCls, "removeView",
                                                       "(Landroid/view/View;)V");
            (*env)->CallVoidMethod(env, inst->windowMgr, removeView, inst->customView);
            checkException(env);
            (*env)->DeleteLocalRef(env, wmCls);
        }
        (*env)->DeleteGlobalRef(env, inst->customView);
        inst->customView = NULL;
    }
    if (inst->customCallback) {
        (*env)->DeleteGlobalRef(env, inst->customCallback);
        inst->customCallback = NULL;
    }
    inst->fullscreen = 0;
}

/* Asks the page to leave fullscreen; it answers through onHideCustomView. */
static void uiExitFullscreen(JNIEnv *env, WebViewInstance *inst) {
    if (!inst->customCallback) return;
    /* Hold our own reference: the answer releases the instance's. */
    jobject cb = (*env)->NewLocalRef(env, inst->customCallback);
    jclass cbCls = (*env)->FindClass(env, "android/webkit/WebChromeClient$CustomViewCallback");
    jmethodID hidden = (*env)->GetMethodID(env, cbCls, "onCustomViewHidden", "()V");
    (*env)->CallVoidMethod(env, cb, hidden);
    checkException(env);
    (*env)->DeleteLocalRef(env, cbCls);
    (*env)->DeleteLocalRef(env, cb);
}

static void uiDestroyWebView(JNIEnv *env, WebViewInstance *inst) {
    uiRemoveCustomView(env, inst);
    if (inst->chromeClient) {
        (*env)->DeleteGlobalRef(env, inst->chromeClient);
        inst->chromeClient = NULL;
    }
    if (inst->webView) {
        /* Remove from the window manager, then destroy the WebView so its
         * web engine resources are released. */
        if (inst->windowMgr) {
            jclass wmCls = (*env)->FindClass(env, "android/view/ViewManager");
            jmethodID removeView = (*env)->GetMethodID(env, wmCls, "removeView",
                                                       "(Landroid/view/View;)V");
            (*env)->CallVoidMethod(env, inst->windowMgr, removeView, inst->webView);
            checkException(env);
            (*env)->DeleteLocalRef(env, wmCls);
        }

        jclass wvCls = (*env)->GetObjectClass(env, inst->webView);
        jmethodID destroy = (*env)->GetMethodID(env, wvCls, "destroy", "()V");
        if (destroy) (*env)->CallVoidMethod(env, inst->webView, destroy);
        checkException(env);
        (*env)->DeleteLocalRef(env, wvCls);

        (*env)->DeleteGlobalRef(env, inst->webView);
        inst->webView = NULL;
    }
    if (inst->windowMgr) {
        (*env)->DeleteGlobalRef(env, inst->windowMgr);
        inst->windowMgr = NULL;
    }
    if (inst->themeCtx) {
        (*env)->DeleteGlobalRef(env, inst->themeCtx);
        inst->themeCtx = NULL;
    }

    /* Remove from the refresh registry but intentionally do NOT free(inst):
       teardown is asynchronous (this runs on the UI thread, later than the
       caller's WebView_Destroy), and late no-op calls from other goroutines
       may still dereference inst. It stays marked destroyed and inert; the
       struct is tiny and bounded by the number of widgets created. */
    unregister_instance(inst);
}

static void uiSetFrame(JNIEnv *env, WebViewInstance *inst, double x, double y, double w, double h) {
    inst->fx = x; inst->fy = y; inst->fw = w; inst->fh = h;
    inst->haveFrame = 1;
    if (!inst->webView || !inst->windowMgr) return;

    jclass viewCls = (*env)->GetObjectClass(env, inst->webView);
    jmethodID getLP = (*env)->GetMethodID(env, viewCls, "getLayoutParams",
                                          "()Landroid/view/ViewGroup$LayoutParams;");
    jobject lp = (*env)->CallObjectMethod(env, inst->webView, getLP);
    if (checkException(env) || !lp) { (*env)->DeleteLocalRef(env, viewCls); return; }

    jclass lpCls = (*env)->FindClass(env, "android/view/WindowManager$LayoutParams");
    (*env)->SetIntField(env, lp, (*env)->GetFieldID(env, lpCls, "width", "I"), (jint)w);
    (*env)->SetIntField(env, lp, (*env)->GetFieldID(env, lpCls, "height", "I"), (jint)h);
    (*env)->SetIntField(env, lp, (*env)->GetFieldID(env, lpCls, "x", "I"), (jint)x);
    (*env)->SetIntField(env, lp, (*env)->GetFieldID(env, lpCls, "y", "I"), (jint)(y + _statusBarH));

    jclass wmCls = (*env)->FindClass(env, "android/view/ViewManager");
    jmethodID updateLP = (*env)->GetMethodID(env, wmCls, "updateViewLayout",
                                              "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V");
    (*env)->CallVoidMethod(env, inst->windowMgr, updateLP, inst->webView, lp);
    checkException(env);

    (*env)->DeleteLocalRef(env, wmCls);
    (*env)->DeleteLocalRef(env, lp);
    (*env)->DeleteLocalRef(env, lpCls);
    (*env)->DeleteLocalRef(env, viewCls);
}

/* The page can only have the on-screen keyboard while its window is able to
   take focus, and while it is the application's own window cannot have it.
   So the view's window takes focus when the page is touched and gives it up
   when anything outside it is, or when it is hidden. */
static void uiSetFocusable(JNIEnv *env, WebViewInstance *inst, int focusable) {
    if (!inst->webView || !inst->windowMgr || inst->focusable == focusable) return;

    jclass viewCls = (*env)->GetObjectClass(env, inst->webView);
    jmethodID getLP = (*env)->GetMethodID(env, viewCls, "getLayoutParams",
                                          "()Landroid/view/ViewGroup$LayoutParams;");
    jobject lp = (*env)->CallObjectMethod(env, inst->webView, getLP);
    if (checkException(env) || !lp) { (*env)->DeleteLocalRef(env, viewCls); return; }

    jclass lpCls = (*env)->FindClass(env, "android/view/WindowManager$LayoutParams");
    jfieldID flagsField = (*env)->GetFieldID(env, lpCls, "flags", "I");
    jint flags = (*env)->GetIntField(env, lp, flagsField);
    flags = focusable ? (flags & ~0x8) : (flags | 0x8);   /* FLAG_NOT_FOCUSABLE */
    (*env)->SetIntField(env, lp, flagsField, flags);

    jclass wmCls = (*env)->FindClass(env, "android/view/ViewManager");
    jmethodID updateLP = (*env)->GetMethodID(env, wmCls, "updateViewLayout",
                                              "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V");
    (*env)->CallVoidMethod(env, inst->windowMgr, updateLP, inst->webView, lp);
    if (!checkException(env)) inst->focusable = focusable;

    if (focusable) {
        jmethodID reqFocus = (*env)->GetMethodID(env, viewCls, "requestFocus", "()Z");
        (*env)->CallBooleanMethod(env, inst->webView, reqFocus);
        checkException(env);
    } else {
        jmethodID clearFocus = (*env)->GetMethodID(env, viewCls, "clearFocus", "()V");
        (*env)->CallVoidMethod(env, inst->webView, clearFocus);
        checkException(env);
    }

    (*env)->DeleteLocalRef(env, wmCls);
    (*env)->DeleteLocalRef(env, lpCls);
    (*env)->DeleteLocalRef(env, lp);
    (*env)->DeleteLocalRef(env, viewCls);
}

static void uiSetDarkMode(JNIEnv *env, WebViewInstance *inst, int dark) {
    int changed = inst->dark != dark;
    inst->dark = dark;
    if (!inst->webView) return;
    jclass cls = (*env)->GetObjectClass(env, inst->webView);
    jmethodID setBg = (*env)->GetMethodID(env, cls, "setBackgroundColor", "(I)V");
    (*env)->CallVoidMethod(env, inst->webView, setBg, dark ? (jint)0xFF121212 : (jint)0xFFFFFFFF);
    checkException(env);

    /* Re-theme the view's context, then have the view look at it again: it
       only re-reads the theme when its configuration changes. */
    if (changed && inst->themeCtx) {
        jclass ctxCls = (*env)->GetObjectClass(env, inst->themeCtx);
        jmethodID setTheme = (*env)->GetMethodID(env, ctxCls, "setTheme", "(I)V");
        (*env)->CallVoidMethod(env, inst->themeCtx, setTheme, themeFor(dark));
        checkException(env);

        jmethodID getRes = (*env)->GetMethodID(env, ctxCls, "getResources",
                                               "()Landroid/content/res/Resources;");
        jobject res = (*env)->CallObjectMethod(env, inst->themeCtx, getRes);
        if (!checkException(env) && res) {
            jclass resCls = (*env)->GetObjectClass(env, res);
            jmethodID getCfg = (*env)->GetMethodID(env, resCls, "getConfiguration",
                                                   "()Landroid/content/res/Configuration;");
            jobject cfg = (*env)->CallObjectMethod(env, res, getCfg);
            if (!checkException(env) && cfg) {
                jmethodID dispatch = (*env)->GetMethodID(env, cls, "dispatchConfigurationChanged",
                                                         "(Landroid/content/res/Configuration;)V");
                (*env)->CallVoidMethod(env, inst->webView, dispatch, cfg);
                checkException(env);
                (*env)->DeleteLocalRef(env, cfg);
            }
            (*env)->DeleteLocalRef(env, resCls);
            (*env)->DeleteLocalRef(env, res);
        }
        (*env)->DeleteLocalRef(env, ctxCls);
    }
    (*env)->DeleteLocalRef(env, cls);
}

/* The WebView is the root of its own panel window, so hiding the view takes
   the whole window off screen (and out of the way of touches), and tells the
   page it is no longer visible. */
static void uiSetVisible(JNIEnv *env, WebViewInstance *inst, int visible) {
    inst->hidden = !visible;
    if (!inst->webView) return;
    if (!visible) uiSetFocusable(env, inst, 0);
    jclass cls = (*env)->GetObjectClass(env, inst->webView);
    jmethodID setVis = (*env)->GetMethodID(env, cls, "setVisibility", "(I)V");
    /* View.VISIBLE = 0, View.GONE = 8 */
    (*env)->CallVoidMethod(env, inst->webView, setVis, visible ? (jint)0 : (jint)8);
    checkException(env);
    (*env)->DeleteLocalRef(env, cls);
}

static void uiNavigate(JNIEnv *env, WebViewInstance *inst, const char *url) {
    if (!inst->webView) return;
    if (inst->failedURL && inst->failedURL != url) {
        free(inst->failedURL);
        inst->failedURL = NULL;
    }
    jstring jurl = (*env)->NewStringUTF(env, url);
    jclass cls = (*env)->GetObjectClass(env, inst->webView);
    jmethodID loadUrl = (*env)->GetMethodID(env, cls, "loadUrl", "(Ljava/lang/String;)V");
    (*env)->CallVoidMethod(env, inst->webView, loadUrl, jurl);
    checkException(env);
    (*env)->DeleteLocalRef(env, jurl);
    (*env)->DeleteLocalRef(env, cls);
}

static void uiSimpleCall(JNIEnv *env, WebViewInstance *inst, const char *method) {
    if (!inst->webView) return;
    jclass cls = (*env)->GetObjectClass(env, inst->webView);
    jmethodID mid = (*env)->GetMethodID(env, cls, method, "()V");
    (*env)->CallVoidMethod(env, inst->webView, mid);
    checkException(env);
    (*env)->DeleteLocalRef(env, cls);
}

static void uiRefreshState(JNIEnv *env, WebViewInstance *inst) {
    if (!inst->webView) return;

    jclass cls = (*env)->GetObjectClass(env, inst->webView);

    jmethodID getProgress = (*env)->GetMethodID(env, cls, "getProgress", "()I");
    jint progress = (*env)->CallIntMethod(env, inst->webView, getProgress);
    if (!checkException(env)) inst->loading = progress < 100;

    jmethodID getUrl = (*env)->GetMethodID(env, cls, "getUrl", "()Ljava/lang/String;");
    jstring jurl = (jstring)(*env)->CallObjectMethod(env, inst->webView, getUrl);
    if (!checkException(env) && jurl) {
        const char *utf = (*env)->GetStringUTFChars(env, jurl, NULL);
        if (utf) {
            /* Our error page reports a bare data: URL of its own; the page it
               stands in for is the one to show.  Any other URL means the
               view has moved on from the page that failed. */
            const char *shown = utf;
            if (inst->failedURL) {
                if (strncmp(utf, "data:text/html", 14) == 0) {
                    shown = inst->failedURL;
                } else if (strcmp(inst->failedURL, utf) != 0) {
                    free(inst->failedURL);
                    inst->failedURL = NULL;
                }
            }
            if (!inst->currentURL || strcmp(inst->currentURL, shown) != 0) {
                char *copy = strdup(shown);
                if (copy) {
                    pthread_mutex_lock(&inst->urlMu);
                    char *old = inst->currentURL;
                    inst->currentURL = copy;
                    pthread_mutex_unlock(&inst->urlMu);
                    free(old);
                }
            }
            (*env)->ReleaseStringUTFChars(env, jurl, utf);
        }
        (*env)->DeleteLocalRef(env, jurl);
    }

    (*env)->DeleteLocalRef(env, cls);
}

/* ── Renderer crash handling ──────────────────────────────────────── */

/* A WebView whose renderer has gone can never be used again, so the instance
   gets a fresh one in the same place.  Then Go is told: an application with a
   crash handler loads what it likes into the new view, and otherwise the page
   that died is loaded again. */
static void uiReviveWebView(JNIEnv *env, WebViewInstance *inst, int crashed) {
    if (inst->destroyed) return;

    uiCreateWebView(env, inst);
    if (!inst->webView) return;
    if (inst->haveFrame)
        uiSetFrame(env, inst, inst->fx, inst->fy, inst->fw, inst->fh);
    uiSetDarkMode(env, inst, inst->dark);
    if (inst->hidden)
        uiSetVisible(env, inst, 0);
    inst->loading = 0;

    const char *reason = crashed ? "crashed" : "was stopped to free memory";
    if (!goWebProcessTerminated(inst->goHandle, reason) &&
        inst->currentURL && inst->currentURL[0])
        uiNavigate(env, inst, inst->currentURL);
}

/* C.g() — called on the UI thread from onRenderProcessGone.  Returning true
   tells Android we have dealt with it; false lets it kill the app, which is
   all that can be done for a view we do not know. */
static jboolean JNICALL renderGoneImpl(JNIEnv *env, jclass cls,
                                       jobject view, jboolean crashed) {
    (void)cls;
    WebViewInstance *inst = NULL;
    pthread_mutex_lock(&_instMu);
    for (int i = 0; i < _instanceCount; i++) {
        if (_instances[i]->webView &&
            (*env)->IsSameObject(env, _instances[i]->webView, view)) {
            inst = _instances[i];
            break;
        }
    }
    pthread_mutex_unlock(&_instMu);
    if (!inst) return JNI_FALSE;

    /* The dead view has to leave the hierarchy and be destroyed here and now.
       Its replacement is made from the command queue, once this callback has
       returned. */
    uiDestroyWebView(env, inst);
    if (!inst->destroyed) {
        register_instance(inst);   /* uiDestroyWebView took it off the list */
        QEntry e = { .inst = inst, .type = CMD_REVIVE, .intVal = crashed ? 1 : 0 };
        enqueue(&e);
    }
    return JNI_TRUE;
}

/* C.t() — called on the UI thread when the view is touched, or (outside)
   when something else on screen is. */
static void JNICALL touchImpl(JNIEnv *env, jclass cls, jobject view, jboolean outside) {
    (void)cls;
    WebViewInstance *inst = NULL;
    pthread_mutex_lock(&_instMu);
    for (int i = 0; i < _instanceCount; i++) {
        if (_instances[i]->webView &&
            (*env)->IsSameObject(env, _instances[i]->webView, view)) {
            inst = _instances[i];
            break;
        }
    }
    pthread_mutex_unlock(&_instMu);
    if (inst) uiSetFocusable(env, inst, outside ? 0 : 1);
}

/* ── Fullscreen ───────────────────────────────────────────────────── */

static WebViewInstance *instanceForChromeClient(JNIEnv *env, jobject client) {
    WebViewInstance *inst = NULL;
    pthread_mutex_lock(&_instMu);
    for (int i = 0; i < _instanceCount; i++) {
        if (_instances[i]->chromeClient &&
            (*env)->IsSameObject(env, _instances[i]->chromeClient, client)) {
            inst = _instances[i];
            break;
        }
    }
    pthread_mutex_unlock(&_instMu);
    return inst;
}

/* W.s() — called on the UI thread from onShowCustomView with the view that
   holds the page's fullscreen element.  It goes in a window of its own over
   the whole screen, with the system bars hidden; unlike the web view's
   window it can take focus, so that the back button reaches it and (as the
   view sees to itself) leaves fullscreen. */
static void JNICALL showCustomImpl(JNIEnv *env, jclass cls, jobject client,
                                   jobject view, jobject callback) {
    (void)cls;
    WebViewInstance *inst = instanceForChromeClient(env, client);
    jclass cbCls = (*env)->FindClass(env, "android/webkit/WebChromeClient$CustomViewCallback");
    jmethodID hidden = (*env)->GetMethodID(env, cbCls, "onCustomViewHidden", "()V");

    int shown = 0;
    if (inst && inst->webView && inst->windowMgr && !inst->customView && view) {
        /* The activity's window token, as the web view's own window has it. */
        jclass wvCls = (*env)->GetObjectClass(env, inst->webView);
        jmethodID getLP = (*env)->GetMethodID(env, wvCls, "getLayoutParams",
                                              "()Landroid/view/ViewGroup$LayoutParams;");
        jobject wvLP = (*env)->CallObjectMethod(env, inst->webView, getLP);
        (*env)->DeleteLocalRef(env, wvCls);

        jclass lpCls = (*env)->FindClass(env, "android/view/WindowManager$LayoutParams");
        jfieldID tokenField = (*env)->GetFieldID(env, lpCls, "token", "Landroid/os/IBinder;");
        jmethodID lpInit = (*env)->GetMethodID(env, lpCls, "<init>", "(IIIII)V");
        /* MATCH_PARENT both ways; TYPE_APPLICATION_PANEL;
           LAYOUT_IN_SCREEN(0x100) | FULLSCREEN(0x400) | LAYOUT_NO_LIMITS(0x200)
           | HW_ACCELERATED(0x01000000); PixelFormat.OPAQUE = -1 */
        jobject lp = (*env)->NewObject(env, lpCls, lpInit, (jint)-1, (jint)-1, (jint)1000,
                                       (jint)(0x100 | 0x200 | 0x400 | 0x01000000), (jint)-1);
        if (!checkException(env) && lp && wvLP) {
            jobject token = (*env)->GetObjectField(env, wvLP, tokenField);
            (*env)->SetObjectField(env, lp, tokenField, token);
            if (token) (*env)->DeleteLocalRef(env, token);
            /* Use the area beside a display cutout too (SHORT_EDGES = 1). */
            jfieldID cutout = (*env)->GetFieldID(env, lpCls, "layoutInDisplayCutoutMode", "I");
            if (checkException(env)) cutout = NULL;
            if (cutout) (*env)->SetIntField(env, lp, cutout, 1);

            jclass vCls = (*env)->GetObjectClass(env, view);
            jmethodID setBg = (*env)->GetMethodID(env, vCls, "setBackgroundColor", "(I)V");
            (*env)->CallVoidMethod(env, view, setBg, (jint)0xFF000000);
            checkException(env);

            jclass wmCls = (*env)->FindClass(env, "android/view/ViewManager");
            jmethodID addView = (*env)->GetMethodID(env, wmCls, "addView",
                "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V");
            (*env)->CallVoidMethod(env, inst->windowMgr, addView, view, lp);
            if (!checkException(env)) {
                shown = 1;
                inst->customView = (*env)->NewGlobalRef(env, view);
                if (callback) inst->customCallback = (*env)->NewGlobalRef(env, callback);
                inst->fullscreen = 1;

                /* Hide the status and navigation bars until swiped in:
                   FULLSCREEN | HIDE_NAVIGATION | IMMERSIVE_STICKY and the
                   three LAYOUT_ flags that stop the view resizing for them. */
                jmethodID setUi = (*env)->GetMethodID(env, vCls, "setSystemUiVisibility", "(I)V");
                (*env)->CallVoidMethod(env, view, setUi, (jint)(0x4 | 0x2 | 0x1000 | 0x100 | 0x200 | 0x400));
                checkException(env);
                jmethodID setFocusable = (*env)->GetMethodID(env, vCls, "setFocusableInTouchMode", "(Z)V");
                (*env)->CallVoidMethod(env, view, setFocusable, JNI_TRUE);
                checkException(env);
                jmethodID reqFocus = (*env)->GetMethodID(env, vCls, "requestFocus", "()Z");
                (*env)->CallBooleanMethod(env, view, reqFocus);
                checkException(env);
            }
            (*env)->DeleteLocalRef(env, wmCls);
            (*env)->DeleteLocalRef(env, vCls);
        }
        if (lp) (*env)->DeleteLocalRef(env, lp);
        if (wvLP) (*env)->DeleteLocalRef(env, wvLP);
        (*env)->DeleteLocalRef(env, lpCls);
    }

    /* A view we cannot show must be refused, or the page stays "fullscreen". */
    if (!shown && callback) {
        (*env)->CallVoidMethod(env, callback, hidden);
        checkException(env);
    }
    (*env)->DeleteLocalRef(env, cbCls);
}

/* W.h() — called on the UI thread from onHideCustomView. */
static void JNICALL hideCustomImpl(JNIEnv *env, jclass cls, jobject client) {
    (void)cls;
    WebViewInstance *inst = instanceForChromeClient(env, client);
    if (inst) uiRemoveCustomView(env, inst);
}

/* ── Load failures ────────────────────────────────────────────────── */

/* Appends src to dst (of capacity cap) escaped for HTML text and attributes. */
static void appendEscaped(char *dst, size_t cap, const char *src) {
    size_t n = strlen(dst);
    for (; *src; src++) {
        const char *r = NULL;
        switch (*src) {
        case '&': r = "&amp;"; break;
        case '<': r = "&lt;"; break;
        case '>': r = "&gt;"; break;
        case '"': r = "&quot;"; break;
        case '\'': r = "&#39;"; break;
        }
        size_t len = r ? strlen(r) : 1;
        if (n + len + 1 > cap) break;
        if (r) memcpy(dst + n, r, len); else dst[n] = *src;
        n += len;
    }
    dst[n] = '\0';
}

static const char _errorPage[] =
    "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
    "<meta name=\"color-scheme\" content=\"light dark\">"
    "<title>Page not available</title><style>"
    "html,body{height:100%%;margin:0}"
    "body{display:flex;flex-direction:column;align-items:center;justify-content:center;"
    "font-family:system-ui,sans-serif;text-align:center;color:#444;background:#fafafa}"
    "a,a:visited{color:#1a6fd0}"
    "@media (prefers-color-scheme: dark){body{color:#bbb;background:#1e1e1e}"
    "a,a:visited{color:#6ab0ff}}"
    "h1{font-size:1.6rem;font-weight:600;margin:0 1rem .5rem}"
    "p{margin:0 1rem .4rem;opacity:.7}code{word-break:break-all}"
    "</style></head><body><h1>Page not available</h1>"
    "<p><code>%s</code></p><p>%s</p><p><a href=\"%s\">Try again</a></p>"
    "</body></html>";

/* C.e() — called on the UI thread from onReceivedError, for the main frame
   only.  The WebView's own error page is black on transparent whatever the
   theme, which cannot be read over a dark background, so show one that
   follows the theme instead.  It is loaded with the failed URL as its base
   and history URL, so that is still what the view reports. */
static void JNICALL loadErrorImpl(JNIEnv *env, jclass cls, jobject view,
                                  jstring jurl, jstring jdesc) {
    (void)cls;
    if (!view || !jurl) return;

    WebViewInstance *inst = NULL;
    pthread_mutex_lock(&_instMu);
    for (int i = 0; i < _instanceCount; i++) {
        if (_instances[i]->webView &&
            (*env)->IsSameObject(env, _instances[i]->webView, view)) {
            inst = _instances[i];
            break;
        }
    }
    pthread_mutex_unlock(&_instMu);
    if (!inst) return;

    const char *url = (*env)->GetStringUTFChars(env, jurl, NULL);
    const char *desc = jdesc ? (*env)->GetStringUTFChars(env, jdesc, NULL) : NULL;
    if (!url) return;

    size_t ulen = strlen(url), dlen = desc ? strlen(desc) : 0;
    size_t ecap = ulen * 6 + 1, dcap = dlen * 6 + 1;
    size_t cap = sizeof(_errorPage) + 2 * ecap + dcap;
    char *eurl = calloc(1, ecap), *edesc = calloc(1, dcap), *page = malloc(cap);
    if (eurl && edesc && page) {
        appendEscaped(eurl, ecap, url);
        if (desc) appendEscaped(edesc, dcap, desc);
        snprintf(page, cap, _errorPage, eurl, edesc, eurl);

        free(inst->failedURL);
        inst->failedURL = strdup(url);

        jstring jpage = (*env)->NewStringUTF(env, page);
        jstring jmime = (*env)->NewStringUTF(env, "text/html");
        jstring jenc  = (*env)->NewStringUTF(env, "UTF-8");
        jclass vcls = (*env)->GetObjectClass(env, view);
        jmethodID load = (*env)->GetMethodID(env, vcls, "loadDataWithBaseURL",
            "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
        if (!checkException(env) && load && jpage) {
            (*env)->CallVoidMethod(env, view, load, jurl, jpage, jmime, jenc, jurl);
            checkException(env);
        }
        (*env)->DeleteLocalRef(env, vcls);
        (*env)->DeleteLocalRef(env, jenc);
        (*env)->DeleteLocalRef(env, jmime);
        if (jpage) (*env)->DeleteLocalRef(env, jpage);
    }
    free(page); free(edesc); free(eurl);
    if (desc) (*env)->ReleaseStringUTFChars(env, jdesc, desc);
    (*env)->ReleaseStringUTFChars(env, jurl, url);
}

/* ── nativeRunImpl — called on UI thread by R.run() ──────────────── */

static void JNICALL nativeRunImpl(JNIEnv *env, jclass cls) {
    (void)cls;
    for (;;) {
        pthread_mutex_lock(&_qMu);
        if (_qHead == _qTail) {
            _uiPosted = 0;
            pthread_mutex_unlock(&_qMu);
            break;
        }
        QEntry e = _q[_qHead];
        _qHead = (_qHead + 1) % Q_CAP;
        pthread_mutex_unlock(&_qMu);

        switch (e.type) {
        case CMD_CREATE:
            uiCreateWebView(env, e.inst);
            /* It can fail early in startup, before the activity's window is
               attached: let WebView_TryCreate ask again. */
            if (!e.inst->webView) e.inst->createRequested = 0;
            break;
        case CMD_DESTROY:
            uiDestroyWebView(env, e.inst);
            pthread_mutex_lock(&e.inst->urlMu);
            free(e.inst->currentURL);
            e.inst->currentURL = NULL;
            pthread_mutex_unlock(&e.inst->urlMu);
            break;
        case CMD_SET_FRAME:  uiSetFrame(env, e.inst, e.x, e.y, e.w, e.h); break;
        case CMD_SET_DARK:   uiSetDarkMode(env, e.inst, e.intVal); break;
        case CMD_SET_VISIBLE: uiSetVisible(env, e.inst, e.intVal); break;
        case CMD_NAVIGATE:   uiNavigate(env, e.inst, e.url); free(e.url); break;
        case CMD_GO_BACK:
            free(e.inst->failedURL); e.inst->failedURL = NULL;
            uiSimpleCall(env, e.inst, "goBack");
            break;
        case CMD_GO_FORWARD:
            free(e.inst->failedURL); e.inst->failedURL = NULL;
            uiSimpleCall(env, e.inst, "goForward");
            break;
        case CMD_RELOAD:
            /* Reloading our error page would only show it again. */
            if (e.inst->failedURL) {
                char *u = e.inst->failedURL;
                e.inst->failedURL = NULL;
                uiNavigate(env, e.inst, u);
                free(u);
            } else {
                uiSimpleCall(env, e.inst, "reload");
            }
            break;
        case CMD_STOP:       uiSimpleCall(env, e.inst, "stopLoading"); break;
        case CMD_REVIVE:     uiReviveWebView(env, e.inst, e.intVal); break;
        case CMD_REFRESH:    break;
        case CMD_EXIT_FULLSCREEN: uiExitFullscreen(env, e.inst); break;
        }
    }

    /* Refresh state for every live instance.  Snapshot under the registry
       lock; destroyed instances have already been unregistered above (this
       runs on the same UI thread), so the snapshot holds no dangling
       pointers. */
    pthread_mutex_lock(&_instMu);
    WebViewInstance *snapshot[MAX_INSTANCES];
    int n = _instanceCount;
    for (int i = 0; i < n; i++) snapshot[i] = _instances[i];
    pthread_mutex_unlock(&_instMu);
    for (int i = 0; i < n; i++) uiRefreshState(env, snapshot[i]);
}

/* ── Load embedded DEX and register native method ─────────────────── */

static int loadHelperClass(JNIEnv *env) {
    jclass bbCls = (*env)->FindClass(env, "java/nio/ByteBuffer");
    if (checkException(env) || !bbCls) return 0;

    jmethodID wrap = (*env)->GetStaticMethodID(env, bbCls, "wrap", "([B)Ljava/nio/ByteBuffer;");
    if (checkException(env) || !wrap) { (*env)->DeleteLocalRef(env, bbCls); return 0; }

    jbyteArray dexBytes = (*env)->NewByteArray(env, DEX_SIZE);
    (*env)->SetByteArrayRegion(env, dexBytes, 0, DEX_SIZE, (const jbyte *)_dex);

    jobject bb = (*env)->CallStaticObjectMethod(env, bbCls, wrap, dexBytes);
    if (checkException(env) || !bb) {
        (*env)->DeleteLocalRef(env, dexBytes);
        (*env)->DeleteLocalRef(env, bbCls);
        return 0;
    }

    jclass actCls = (*env)->GetObjectClass(env, _activity);
    jmethodID getCL = (*env)->GetMethodID(env, actCls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    jobject parentLoader = (*env)->CallObjectMethod(env, _activity, getCL);
    (*env)->DeleteLocalRef(env, actCls);
    if (checkException(env) || !parentLoader) {
        (*env)->DeleteLocalRef(env, bb);
        (*env)->DeleteLocalRef(env, dexBytes);
        (*env)->DeleteLocalRef(env, bbCls);
        return 0;
    }

    jclass dexCls = (*env)->FindClass(env, "dalvik/system/InMemoryDexClassLoader");
    if (checkException(env) || !dexCls) {
        (*env)->DeleteLocalRef(env, parentLoader);
        (*env)->DeleteLocalRef(env, bb);
        (*env)->DeleteLocalRef(env, dexBytes);
        (*env)->DeleteLocalRef(env, bbCls);
        return 0;
    }

    jmethodID dexInit = (*env)->GetMethodID(env, dexCls, "<init>",
                                             "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V");
    jobject dexLoader = (*env)->NewObject(env, dexCls, dexInit, bb, parentLoader);
    if (checkException(env) || !dexLoader) {
        (*env)->DeleteLocalRef(env, dexCls);
        (*env)->DeleteLocalRef(env, parentLoader);
        (*env)->DeleteLocalRef(env, bb);
        (*env)->DeleteLocalRef(env, dexBytes);
        (*env)->DeleteLocalRef(env, bbCls);
        return 0;
    }

    jmethodID loadClass = (*env)->GetMethodID(env, dexCls, "loadClass",
                                               "(Ljava/lang/String;)Ljava/lang/Class;");
    jstring className = (*env)->NewStringUTF(env, "R");
    jclass helperLocal = (jclass)(*env)->CallObjectMethod(env, dexLoader, loadClass, className);
    if (checkException(env) || !helperLocal) {
        LOGE("loadHelperClass: failed to load class R");
        (*env)->DeleteLocalRef(env, className);
        (*env)->DeleteLocalRef(env, dexLoader);
        (*env)->DeleteLocalRef(env, dexCls);
        (*env)->DeleteLocalRef(env, parentLoader);
        (*env)->DeleteLocalRef(env, bb);
        (*env)->DeleteLocalRef(env, dexBytes);
        (*env)->DeleteLocalRef(env, bbCls);
        return 0;
    }

    _helperCls = (jclass)(*env)->NewGlobalRef(env, helperLocal);

    JNINativeMethod methods[] = { { "n", "()V", (void *)nativeRunImpl } };
    if ((*env)->RegisterNatives(env, _helperCls, methods, 1) != 0) {
        LOGE("loadHelperClass: RegisterNatives failed");
        checkException(env);
        (*env)->DeleteGlobalRef(env, _helperCls); _helperCls = NULL;
    }

    /* The crash-reporting WebViewClient is optional: without it the view
       falls back to a plain WebViewClient, as before. */
    jstring clientName = (*env)->NewStringUTF(env, "C");
    jclass clientLocal = (jclass)(*env)->CallObjectMethod(env, dexLoader, loadClass, clientName);
    if (checkException(env) || !clientLocal) {
        LOGE("loadHelperClass: failed to load class C");
    } else {
        _clientCls = (jclass)(*env)->NewGlobalRef(env, clientLocal);
        JNINativeMethod cm[] = {
            { "g", "(Ljava/lang/Object;Z)Z", (void *)renderGoneImpl },
            { "e", "(Ljava/lang/Object;Ljava/lang/String;Ljava/lang/String;)V",
              (void *)loadErrorImpl },
            { "t", "(Ljava/lang/Object;Z)V", (void *)touchImpl } };
        if ((*env)->RegisterNatives(env, _clientCls, cm, 3) != 0) {
            LOGE("loadHelperClass: RegisterNatives failed for C");
            checkException(env);
            (*env)->DeleteGlobalRef(env, _clientCls); _clientCls = NULL;
        }
        (*env)->DeleteLocalRef(env, clientLocal);
    }
    (*env)->DeleteLocalRef(env, clientName);

    /* So is the WebChromeClient: without it pages cannot go fullscreen. */
    jstring chromeName = (*env)->NewStringUTF(env, "W");
    jclass chromeLocal = (jclass)(*env)->CallObjectMethod(env, dexLoader, loadClass, chromeName);
    if (checkException(env) || !chromeLocal) {
        LOGE("loadHelperClass: failed to load class W");
    } else {
        _chromeCls = (jclass)(*env)->NewGlobalRef(env, chromeLocal);
        JNINativeMethod wm[] = {
            { "s", "(Ljava/lang/Object;Ljava/lang/Object;Ljava/lang/Object;)V",
              (void *)showCustomImpl },
            { "h", "(Ljava/lang/Object;)V", (void *)hideCustomImpl } };
        if ((*env)->RegisterNatives(env, _chromeCls, wm, 2) != 0) {
            LOGE("loadHelperClass: RegisterNatives failed for W");
            checkException(env);
            (*env)->DeleteGlobalRef(env, _chromeCls); _chromeCls = NULL;
        }
        (*env)->DeleteLocalRef(env, chromeLocal);
    }
    (*env)->DeleteLocalRef(env, chromeName);

    (*env)->DeleteLocalRef(env, helperLocal);
    (*env)->DeleteLocalRef(env, className);
    (*env)->DeleteLocalRef(env, dexLoader);
    (*env)->DeleteLocalRef(env, dexCls);
    (*env)->DeleteLocalRef(env, parentLoader);
    (*env)->DeleteLocalRef(env, bb);
    (*env)->DeleteLocalRef(env, dexBytes);
    (*env)->DeleteLocalRef(env, bbCls);
    return _helperCls ? 1 : 0;
}

/* ── Public API ────────────────────────────────────────────────────── */

void WebView_Init(JavaVM *vm, JNIEnv *env, jobject ctx) {
    if (_jvm) return;
    if (!vm || !env || !ctx) return;

    _jvm = vm;
    _activity = (*env)->NewGlobalRef(env, ctx);

    if (!loadHelperClass(env))
        LOGE("WebView_Init: failed to load helper class");
}

WebViewInstance *WebView_New(uintptr_t goHandle) {
    WebViewInstance *inst = calloc(1, sizeof *inst);
    if (!inst) return NULL;
    inst->goHandle = goHandle;
    pthread_mutex_init(&inst->urlMu, NULL);
    register_instance(inst);
    return inst;
}

int WebView_TryCreate(WebViewInstance *inst) {
    if (!inst || inst->destroyed) return 0;
    if (inst->webView) return 1;
    if (!_jvm || !_activity || !_helperCls) return 0;

    if (!inst->createRequested) {
        QEntry e = { .inst = inst, .type = CMD_CREATE };
        enqueue(&e);
        inst->createRequested = 1;
    }
    return 0;
}

void WebView_Destroy(WebViewInstance *inst) {
    if (!inst || inst->destroyed) return;
    /* Mark destroyed first so any concurrent command issuers below bail out
       before enqueueing work that would reference a freed instance. */
    inst->destroyed = 1;
    QEntry e = { .inst = inst, .type = CMD_DESTROY };
    enqueue(&e);
}

void WebView_SetFrame(WebViewInstance *inst, double x, double y, double width, double height) {
    if (!inst || inst->destroyed || !inst->webView) return;
    QEntry e = { .inst = inst, .type = CMD_SET_FRAME, .x = x, .y = y, .w = width, .h = height };
    enqueue(&e);
}

void WebView_SetDarkMode(WebViewInstance *inst, int dark) {
    if (!inst || inst->destroyed) return;
    if (!inst->webView) {
        inst->dark = dark;   /* not created yet: it will be made with this theme */
        return;
    }
    QEntry e = { .inst = inst, .type = CMD_SET_DARK, .intVal = dark };
    enqueue(&e);
}

void WebView_SetVisible(WebViewInstance *inst, int visible) {
    if (!inst || inst->destroyed || !inst->webView) return;
    QEntry e = { .inst = inst, .type = CMD_SET_VISIBLE, .intVal = visible };
    enqueue(&e);
}

void WebView_Navigate(WebViewInstance *inst, const char *url) {
    if (!inst || inst->destroyed || !inst->webView) return;
    QEntry e = { .inst = inst, .type = CMD_NAVIGATE, .url = strdup(url) };
    if (!e.url) return;
    enqueue(&e);
}

void WebView_GoBack(WebViewInstance *inst) {
    if (!inst || inst->destroyed || !inst->webView) return;
    QEntry e = { .inst = inst, .type = CMD_GO_BACK };
    enqueue(&e);
}

void WebView_GoForward(WebViewInstance *inst) {
    if (!inst || inst->destroyed || !inst->webView) return;
    QEntry e = { .inst = inst, .type = CMD_GO_FORWARD };
    enqueue(&e);
}

void WebView_Reload(WebViewInstance *inst) {
    if (!inst || inst->destroyed || !inst->webView) return;
    QEntry e = { .inst = inst, .type = CMD_RELOAD };
    enqueue(&e);
}

void WebView_Stop(WebViewInstance *inst) {
    if (!inst || inst->destroyed || !inst->webView) return;
    QEntry e = { .inst = inst, .type = CMD_STOP };
    enqueue(&e);
}

int WebView_IsFullscreen(WebViewInstance *inst) {
    return (inst && !inst->destroyed) ? inst->fullscreen : 0;
}

void WebView_ExitFullscreen(WebViewInstance *inst) {
    if (!inst || inst->destroyed || !inst->webView) return;
    QEntry e = { .inst = inst, .type = CMD_EXIT_FULLSCREEN };
    enqueue(&e);
}

int WebView_IsLoading(WebViewInstance *inst) {
    if (!inst || inst->destroyed) return 0;
    /* The loading state and URL are only read on the UI thread, after it has
       run the command queue.  Callers poll this, so use that to keep the
       state fresh while no commands are being sent. */
    if (inst->webView && !_uiPosted) {
        QEntry e = { .inst = inst, .type = CMD_REFRESH };
        enqueue(&e);
    }
    return inst->loading;
}

char *WebView_CopyURL(WebViewInstance *inst) {
    if (!inst || inst->destroyed) return NULL;
    pthread_mutex_lock(&inst->urlMu);
    char *copy = inst->currentURL ? strdup(inst->currentURL) : NULL;
    pthread_mutex_unlock(&inst->urlMu);
    return copy;
}
