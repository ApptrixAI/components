//go:build android

package webview

/*
#cgo LDFLAGS: -landroid -llog

#include "webview_android.h"
#include <stdlib.h>
*/
import "C"

import (
	"image"
	"net/url"
	"runtime"
	"runtime/cgo"
	"sync"
	"time"
	"unsafe"

	"fyne.io/fyne/v2"
	"fyne.io/fyne/v2/driver"
	"fyne.io/fyne/v2/theme"
	"fyne.io/fyne/v2/widget"
)

type webView struct {
	widget.BaseWidget
	created bool
	inst    *C.WebViewInstance
	// done stops the creation-poll goroutine if the widget is closed before
	// the native WebView ever comes up.
	done chan struct{}

	// handle routes native callbacks back to this widget. It is never
	// deleted: the native instance outlives Close and may still call in.
	handle cgo.Handle

	// cbMu guards the change-notification callbacks.
	cbMu      sync.Mutex
	onCrashed func(string)
}

// goWebProcessTerminated reports whether the application has taken charge of
// the crash; when it has not, the native side loads the page again.
//
//export goWebProcessTerminated
func goWebProcessTerminated(h C.uintptr_t, reason *C.char) C.int {
	v, ok := cgo.Handle(h).Value().(*webView)
	if !ok {
		return 0
	}
	v.cbMu.Lock()
	cb := v.onCrashed
	v.cbMu.Unlock()
	if cb == nil {
		return 0
	}
	msg := C.GoString(reason)
	fyne.Do(func() { cb(msg) })
	return 1
}

func newWebView(win fyne.Window) *webView {
	win.(driver.NativeWindow).RunNative(func(ctx any) {
		ac := ctx.(*driver.AndroidWindowContext)
		if ac.VM == 0 || ac.Env == 0 || ac.Ctx == 0 {
			return
		}
		C.WebView_Init(
			(*C.JavaVM)(unsafe.Pointer(ac.VM)),
			(*C.JNIEnv)(unsafe.Pointer(ac.Env)),
			C.jobject(unsafe.Pointer(ac.Ctx)),
		)
	})

	w := &webView{done: make(chan struct{})}
	w.handle = cgo.NewHandle(w)
	w.inst = C.WebView_New(C.uintptr_t(w.handle))
	w.ExtendBaseWidget(w)
	w.syncTheme() // the native view is created with the theme known here

	go func() {
		runtime.LockOSThread()
		defer runtime.UnlockOSThread()

		for !w.created {
			select {
			case <-w.done:
				return
			default:
			}
			if C.WebView_TryCreate(w.inst) != 0 {
				w.created = true
				fyne.Do(func() {
					w.updateFrame()
					w.syncTheme()
					// A view created for a background tab must not cover the front.
					w.setVisible(w.Visible())
				})
			} else {
				time.Sleep(100 * time.Millisecond)
			}
		}
	}()

	ch := make(chan fyne.Settings)
	fyne.CurrentApp().Settings().AddChangeListener(ch)
	go func() {
		for range ch {
			fyne.Do(w.syncTheme)
		}
	}()

	return w
}

func (w *webView) syncTheme() {
	dark := 0
	if fyne.CurrentApp().Settings().ThemeVariant() == theme.VariantDark {
		dark = 1
	}
	C.WebView_SetDarkMode(w.inst, C.int(dark))
}

func (w *webView) CreateRenderer() fyne.WidgetRenderer {
	return &webViewRenderer{view: w}
}

func (w *webView) Resize(size fyne.Size) {
	w.BaseWidget.Resize(size)
	w.updateFrame()
}

func (w *webView) Move(pos fyne.Position) {
	w.BaseWidget.Move(pos)
	w.updateFrame()
}

// Show reveals the native view.
func (w *webView) Show() {
	w.BaseWidget.Show()
	w.setVisible(true)
	w.updateFrame()
}

// Hide takes the native view off screen.
func (w *webView) Hide() {
	w.BaseWidget.Hide()
	w.setVisible(false)
}

func (w *webView) setVisible(visible bool) {
	if !w.created {
		return
	}
	v := C.int(0)
	if visible {
		v = 1
	}
	C.WebView_SetVisible(w.inst, v)
}

func (w *webView) updateFrame() {
	if !w.created {
		return
	}

	s := float64(1)
	if c := fyne.CurrentApp().Driver().CanvasForObject(w); c != nil {
		s = float64(c.Scale())
	}
	pos := fyne.CurrentApp().Driver().AbsolutePositionForObject(w)
	size := w.Size()
	C.WebView_SetFrame(w.inst, C.double(float64(pos.X)*s), C.double(float64(pos.Y)*s),
		C.double(float64(size.Width)*s), C.double(float64(size.Height)*s))
}

func (w *webView) Load(u *url.URL) {
	go func() {
		for !w.created {
			select {
			case <-w.done:
				return
			case <-time.After(100 * time.Millisecond):
			}
		}
		fyne.Do(func() {
			cs := C.CString(u.String())
			defer C.free(unsafe.Pointer(cs))
			C.WebView_Navigate(w.inst, cs)
		})
	}()
}

func (w *webView) Back() {
	if !w.created {
		return
	}
	C.WebView_GoBack(w.inst)
}

func (w *webView) Forward() {
	if !w.created {
		return
	}
	C.WebView_GoForward(w.inst)
}

func (w *webView) Reload() {
	if !w.created {
		return
	}
	C.WebView_Reload(w.inst)
}

func (w *webView) Stop() {
	if !w.created {
		return
	}
	C.WebView_Stop(w.inst)
}

func (w *webView) Loading() bool {
	if !w.created {
		return false
	}
	return C.WebView_IsLoading(w.inst) != 0
}

// Close tears down the underlying web engine and releases its resources.
// After Close the widget becomes inert; it is safe to call more than once.
func (w *webView) Close() {
	select {
	case <-w.done:
		return // already closed
	default:
		close(w.done)
	}
	w.created = false
	C.WebView_Destroy(w.inst)
}

func (w *webView) CurrentURL() *url.URL {
	if !w.created {
		return &url.URL{}
	}
	cs := C.WebView_CopyURL(w.inst)
	if cs == nil {
		return &url.URL{}
	}
	defer C.free(unsafe.Pointer(cs))
	u, _ := url.Parse(C.GoString(cs))
	return u
}

// TODO: title/favicon are not yet wired to the Android WebView on this platform.
func (w *webView) Title() string                              { return "" }
func (w *webView) Favicon() image.Image                       { return nil }
func (w *webView) SetOnTitleChanged(func(title string))       {}
func (w *webView) SetOnFaviconChanged(func(icon image.Image)) {}

type webViewRenderer struct {
	view *webView
}

func (r *webViewRenderer) Destroy()                     {}
func (r *webViewRenderer) Layout(fyne.Size)             {}
func (r *webViewRenderer) MinSize() fyne.Size           { return fyne.NewSize(100, 100) }
func (r *webViewRenderer) Objects() []fyne.CanvasObject { return nil }
func (r *webViewRenderer) Refresh()                     {}

// Fullscreen reports whether the page has an element in fullscreen.
func (w *webView) Fullscreen() bool {
	if !w.created {
		return false
	}
	return C.WebView_IsFullscreen(w.inst) != 0
}

// ExitFullscreen asks the page to leave fullscreen, if it is in it.
func (w *webView) ExitFullscreen() {
	if !w.created {
		return
	}
	C.WebView_ExitFullscreen(w.inst)
}

// SetOnFullscreenChanged is a no-op on this platform: the fullscreen element
// is shown in a native view over the whole screen, so the application has
// nothing to rearrange and the callback never fires.
func (w *webView) SetOnFullscreenChanged(func(fullscreen bool)) {}

// SetOnCrashed registers a callback invoked (on the Fyne goroutine) when the
// page's renderer dies. The native WebView is replaced with a fresh one before
// the callback runs, so the application can load an error page into it. While
// a callback is set the page is not reloaded automatically. Pass nil to clear it.
func (w *webView) SetOnCrashed(fn func(reason string)) {
	w.cbMu.Lock()
	w.onCrashed = fn
	w.cbMu.Unlock()
}

// Freeze is a no-op on this platform.
func (w *webView) Freeze() {}

// Thaw is a no-op on this platform.
func (w *webView) Thaw() {}
