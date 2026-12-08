package webview // import apptrix.org/components/widget/webview

import (
	"errors"
	"image"
	"net/url"

	"fyne.io/fyne/v2"
	"fyne.io/fyne/v2/driver"
)

type WebView interface {
	fyne.Widget

	Back()
	Forward()
	Stop()
	Reload()
	Load(*url.URL)
	Loading() bool
	CurrentURL() *url.URL

	// Close tears down the underlying web engine and releases its resources.
	// After Close the widget becomes inert; it is safe to call more than once.
	Close()

	// Title returns the current page title, or "" if none is available.
	Title() string
	// Favicon returns the current page favicon, or nil if none is available.
	Favicon() image.Image
	// SetOnTitleChanged registers a callback fired when the title changes.
	// Pass nil to clear it.
	SetOnTitleChanged(func(title string))
	// SetOnFaviconChanged registers a callback fired when the favicon changes.
	// The image may be nil. Pass nil to clear it.
	SetOnFaviconChanged(func(icon image.Image))

	// Fullscreen reports whether the page currently has an element (such as a
	// video) in fullscreen.
	Fullscreen() bool
	// ExitFullscreen asks the page to leave fullscreen, if it is in it.
	ExitFullscreen()
	// SetOnFullscreenChanged registers a callback fired when the page enters
	// or leaves fullscreen. The web view only fills its own widget, so the
	// application should respond by giving that widget the whole window and
	// making the window fullscreen, and undo that when the page leaves.
	// Pass nil to clear it. Currently only fired on Linux: on macOS and
	// mobile the platform shows the fullscreen element over the whole
	// screen itself, so there is nothing for the application to do.
	SetOnFullscreenChanged(func(fullscreen bool))

	// Freeze prepares the web view to be covered by other content, such as a
	// dialog. On platforms that draw the page in a native view, which nothing
	// in the canvas can draw over, the page is replaced with a still picture
	// of itself until Thaw is called. Each Freeze must be matched by a Thaw.
	Freeze()
	// Thaw undoes one Freeze, returning to the live page once every Freeze
	// has been undone.
	Thaw()

	// SetOnCrashed registers a callback fired when the process rendering the
	// page dies. If the crash handler is nil the process will just try a reload.
	SetOnCrashed(func(reason string))
}

// New returns a new WebView that uses a system library to provide an embedded web widget.
// The window parameter is required for some platforms to draw the native component.
// Do not move this widget to a different window once it has been created.
func New(w fyne.Window) (web WebView, err error) {
	_, ok := w.(driver.NativeWindow)
	if !ok {
		return nil, errors.New("webview requires a NativeWindow")
	}

	web = newWebView(w)
	//lint:ignore SA4023 on different platforms the view may be nil
	if web == nil {
		return web, errors.New("WebView is not supported on current platform")
	}

	return web, err
}
