#ifndef WEBVIEW_DARWIN_H
#define WEBVIEW_DARWIN_H

#include <stddef.h>
#include <stdint.h>

/* An opaque per-widget web view.  Several instances may coexist in one
   process — each owns its own WKWebView added as a subview of the window's
   content view. */
typedef struct WebViewInstance WebViewInstance;

/* Create a new web view instance as a subview of nsWindow's content view.
   nsWindow is an NSWindow* passed as a uintptr.  goHandle is an opaque token
   passed to the goTitleChanged/goFaviconChanged callbacks.  Returns NULL on
   failure.  Must be called on the main thread. */
WebViewInstance *WebView_Create(uintptr_t nsWindow, uintptr_t goHandle);

/* Tear down an instance: remove it from its superview and release it. */
void WebView_Destroy(WebViewInstance *inst);

void WebView_SetFrame(WebViewInstance *inst, double x, double y, double width, double height);
/* Show or hide the native view.  Showing also raises it above its siblings. */
void WebView_SetVisible(WebViewInstance *inst, int visible);
void WebView_SetDarkMode(WebViewInstance *inst, int dark);
void WebView_Navigate(WebViewInstance *inst, const char *url);
void WebView_GoBack(WebViewInstance *inst);
void WebView_GoForward(WebViewInstance *inst);
void WebView_Reload(WebViewInstance *inst);
void WebView_Stop(WebViewInstance *inst);
int WebView_IsLoading(WebViewInstance *inst);
const char* WebView_GetURL(WebViewInstance *inst);

/* Whether the page has an element in fullscreen (always 0 before macOS 13),
   and a request for it to leave.  WebKit shows the element in a fullscreen
   window of its own. */
int  WebView_IsFullscreen(WebViewInstance *inst);
void WebView_ExitFullscreen(WebViewInstance *inst);

/* Take a picture of the page as currently displayed.  The result is delivered
   asynchronously, on the main thread, to goSnapshotReady(snapshotID, ...) as
   premultiplied RGBA8888 at device pixel size, or with NULL pixels on
   failure.  The callback may not be made at all if inst is not usable. */
void WebView_Snapshot(WebViewInstance *inst, uintptr_t snapshotID);

/* Current page title, newly-allocated (NULL if none); the caller frees it.
   Updated whenever the goTitleChanged callback fires. */
char *WebView_CopyTitle(WebViewInstance *inst);

/* Favicon pixels.  WebView_LockFavicon() returns RGBA8888 data and fills out
   its width/height, or NULL if none; the caller must call WebView_UnlockFavicon()
   when done.  Updated whenever goFaviconChanged fires. */
const uint8_t *WebView_LockFavicon(WebViewInstance *inst, int *out_w, int *out_h);
void           WebView_UnlockFavicon(WebViewInstance *inst);

#endif
