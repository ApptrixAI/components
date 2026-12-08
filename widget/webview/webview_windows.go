package webview

/*
#cgo LDFLAGS: -lole32 -ladvapi32 -lcrypt32

#include "webview_windows.h"
#include <stdlib.h>
#include <stdint.h>
*/
import "C"

import (
	"bytes"
	"image"
	"image/png"
	"net/url"
	"runtime/cgo"
	"sync"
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
	handle  cgo.Handle
	freezeState

	// cbMu guards the change-notification callbacks.
	cbMu             sync.Mutex
	onTitleChanged   func(string)
	onFaviconChanged func(image.Image)
	onCrashed        func(string)
}

// goWebProcessTerminated reports whether the application has taken charge of
// the crash; when it has not, the native side falls back to its own handling.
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

//export goSnapshotReady
func goSnapshotReady(id C.uintptr_t, data *C.uint8_t, size C.int) {
	w := claimSnapshot(uintptr(id))
	if w == nil {
		return
	}
	if data == nil || size <= 0 {
		w.showSnapshot(uintptr(id), nil)
		return
	}

	// The buffer is freed when this call returns, so copy it now; decoding is
	// slow enough to be kept off the UI thread this is called on.
	encoded := C.GoBytes(unsafe.Pointer(data), size)
	go func() {
		img, err := png.Decode(bytes.NewReader(encoded))
		if err != nil {
			img = nil
		}
		w.showSnapshot(uintptr(id), img)
	}()
}

func (w *webView) requestSnapshot(id uintptr) {
	C.WebView_Snapshot(w.inst, C.uintptr_t(id))
}

//export goTitleChanged
func goTitleChanged(h C.uintptr_t) {
	v, ok := cgo.Handle(h).Value().(*webView)
	if !ok {
		return
	}
	v.cbMu.Lock()
	cb := v.onTitleChanged
	v.cbMu.Unlock()
	if cb != nil {
		title := v.Title()
		fyne.Do(func() { cb(title) })
	}
}

//export goFaviconChanged
func goFaviconChanged(h C.uintptr_t) {
	v, ok := cgo.Handle(h).Value().(*webView)
	if !ok {
		return
	}
	v.cbMu.Lock()
	cb := v.onFaviconChanged
	v.cbMu.Unlock()
	if cb != nil {
		icon := v.Favicon()
		fyne.Do(func() { cb(icon) })
	}
}

func newWebView(win fyne.Window) *webView {
	w := &webView{}

	w.untilCreated(func() {
		win.(driver.NativeWindow).RunNative(func(ctx any) {
			if w.inst != nil {
				w.created = true
				return
			}
			handle := ctx.(driver.WindowsWindowContext).HWND
			if handle == 0 {
				return
			}

			if w.handle == 0 {
				w.handle = cgo.NewHandle(w)
			}
			inst := C.WebView_Create(C.uintptr_t(handle), C.uintptr_t(w.handle))
			if inst == nil {
				return
			}
			w.inst = inst
			w.created = true
			w.updateFrame()
			// A view created for a background tab must not steal the front.
			w.setVisible(w.Visible())
		})
	})

	w.initFreeze()
	w.ExtendBaseWidget(w)
	w.syncTheme()

	fyne.CurrentApp().Settings().AddListener(func(fyne.Settings) {
		fyne.Do(w.syncTheme)
	})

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

// Hide detaches the native view from display.
func (w *webView) Hide() {
	w.BaseWidget.Hide()
	w.setVisible(false)
}

func (w *webView) setVisible(visible bool) {
	if !w.created {
		return
	}
	v := C.int(0)
	// While the still picture stands in, the native view stays hidden.
	if visible && !w.covered {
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

func (w *webView) Tapped(*fyne.PointEvent) {
	c := fyne.CurrentApp().Driver().CanvasForObject(w)
	if c != nil {
		c.Focus(w)
	}
}

func (w *webView) FocusGained() {
	C.WebView_Focus(w.inst)
}

func (w *webView) FocusLost() {
	C.WebView_Unfocus(w.inst)
}

func (w *webView) TypedRune(rune)          {}
func (w *webView) TypedKey(*fyne.KeyEvent) {}

func (w *webView) Load(url *url.URL) {
	w.afterCreated(func() {
		cs := C.CString(url.String())
		defer C.free(unsafe.Pointer(cs))
		C.WebView_Navigate(w.inst, cs)
	})
}

func (w *webView) Back() {
	C.WebView_GoBack(w.inst)
}

func (w *webView) Forward() {
	C.WebView_GoForward(w.inst)
}

func (w *webView) Reload() {
	C.WebView_Reload(w.inst)
}

func (w *webView) Stop() {
	C.WebView_Stop(w.inst)
}

func (w *webView) Loading() bool {
	return C.WebView_IsLoading(w.inst) != 0
}

// Close tears down the underlying web engine and releases its resources.
// After Close the widget becomes inert; it is safe to call more than once.
func (w *webView) Close() {
	if !w.created {
		return
	}
	w.created = false
	w.freezes = 0
	w.dropSnapshot()
	C.WebView_Destroy(w.inst)
	w.inst = nil
	if w.handle != 0 {
		w.handle.Delete()
		w.handle = 0
	}
}

func (w *webView) CurrentURL() *url.URL {
	u, _ := url.Parse(C.GoString(C.WebView_GetURL(w.inst)))
	return u
}

// Title returns the current page title, or "" if none/unavailable.
func (w *webView) Title() string {
	if !w.created {
		return ""
	}
	cs := C.WebView_CopyTitle(w.inst)
	if cs == nil {
		return ""
	}
	defer C.free(unsafe.Pointer(cs))
	return C.GoString(cs)
}

// Favicon returns the current page favicon as an image, or nil if none is
// available yet.
func (w *webView) Favicon() image.Image {
	if !w.created {
		return nil
	}
	var cw, ch C.int
	ptr := C.WebView_LockFavicon(w.inst, &cw, &ch)
	if ptr == nil {
		return nil
	}
	defer C.WebView_UnlockFavicon(w.inst)

	width, height := int(cw), int(ch)
	img := image.NewRGBA(image.Rect(0, 0, width, height))
	src := unsafe.Slice((*uint8)(unsafe.Pointer(ptr)), width*height*4)
	copy(img.Pix, src)
	return img
}

// SetOnTitleChanged registers a callback invoked (on the Fyne goroutine)
// whenever the page title changes. Pass nil to clear it.
func (w *webView) SetOnTitleChanged(fn func(title string)) {
	w.cbMu.Lock()
	w.onTitleChanged = fn
	w.cbMu.Unlock()
}

// SetOnFaviconChanged registers a callback invoked (on the Fyne goroutine)
// whenever the page favicon changes. The image may be nil. Pass nil to clear it.
func (w *webView) SetOnFaviconChanged(fn func(icon image.Image)) {
	w.cbMu.Lock()
	w.onFaviconChanged = fn
	w.cbMu.Unlock()
}

// TODO: fullscreen notifications are not yet wired on this platform.

// Fullscreen reports whether the page has an element in fullscreen; it is
// always false on this platform.
func (w *webView) Fullscreen() bool { return false }

// ExitFullscreen is a no-op on this platform.
func (w *webView) ExitFullscreen() {}

// SetOnFullscreenChanged is a no-op on this platform; the callback never fires.
func (w *webView) SetOnFullscreenChanged(func(fullscreen bool)) {}

// SetOnCrashed registers a callback invoked (on the Fyne goroutine) when the
// page's web process dies. While one is set the page is not reloaded
// automatically. Pass nil to clear it.
func (w *webView) SetOnCrashed(fn func(reason string)) {
	w.cbMu.Lock()
	w.onCrashed = fn
	w.cbMu.Unlock()
}
