//go:build darwin || windows

package webview

import (
	"image"
	"sync"
	"sync/atomic"
	"time"

	"fyne.io/fyne/v2"
	"fyne.io/fyne/v2/canvas"
)

// freezeState is the Freeze/Thaw state of a webView on the platforms that draw
// the page in a native view. It is only touched on the Fyne goroutine. While
// frozen the native view is swapped for snap, a still picture of the page that
// the canvas can draw other things over.
type freezeState struct {
	snap       *canvas.Image
	freezes    int     // outstanding Freeze calls
	snapshotID uintptr // key in pendingSnapshots of the request in flight, or 0
	covered    bool    // snap is standing in for the hidden native view
}

// pendingSnapshots maps the ID of each snapshot request in flight to the
// *webView awaiting it. An ID rather than the cgo handle is given to the web
// engine because the view can be thawed or closed before the picture arrives,
// and a stale ID is simply not found.
var (
	pendingSnapshots sync.Map
	lastSnapshotID   atomic.Uintptr
)

// snapshotSettle is how long the still picture is given to reach the screen
// before the native view above it is hidden. Fyne paints on its next frame
// and offers no hook for when that has happened; hiding sooner would flash
// whatever the canvas last drew underneath.
const snapshotSettle = 50 * time.Millisecond

func (w *webView) initFreeze() {
	w.snap = canvas.NewImageFromImage(nil)
	w.snap.Hide()
}

// Freeze swaps the native view, which nothing in the canvas can draw over, for
// a still picture of the page until Thaw is called. The picture is taken
// asynchronously, so the swap happens a moment after the call; if it cannot be
// taken the live view stays. Each Freeze must be matched by a Thaw.
func (w *webView) Freeze() {
	w.freezes++
	if w.freezes > 1 || !w.created {
		return
	}

	id := lastSnapshotID.Add(1)
	w.snapshotID = id
	pendingSnapshots.Store(id, w)
	w.requestSnapshot(id)
}

// Thaw undoes one Freeze, returning to the live page once every Freeze has
// been undone.
func (w *webView) Thaw() {
	if w.freezes == 0 {
		return
	}
	w.freezes--
	if w.freezes > 0 {
		return
	}
	w.dropSnapshot()
	w.setVisible(w.Visible())
}

// dropSnapshot abandons any snapshot request in flight and removes the still
// picture, without touching the native view.
func (w *webView) dropSnapshot() {
	if w.snapshotID != 0 {
		pendingSnapshots.Delete(w.snapshotID)
		w.snapshotID = 0
	}
	if w.covered {
		w.covered = false
		w.snap.Hide()
		w.snap.Image = nil
		w.snap.Refresh()
	}
}

// claimSnapshot returns the view awaiting snapshot request id, or nil if the
// request has since been abandoned. It is safe to call from any thread.
func claimSnapshot(id uintptr) *webView {
	v, ok := pendingSnapshots.LoadAndDelete(id)
	if !ok {
		return nil
	}
	return v.(*webView)
}

// showSnapshot puts the picture answering request id in place of the native
// view. A nil img means the picture could not be taken, and leaves the live
// view where it is. It is safe to call from any thread.
func (w *webView) showSnapshot(id uintptr, img image.Image) {
	fyne.Do(func() {
		if w.snapshotID != id {
			return // thawed, closed or superseded in the meantime
		}
		w.snapshotID = 0
		if img == nil {
			return
		}

		w.snap.Image = img
		w.snap.Show()
		w.snap.Refresh()
		w.covered = true

		time.AfterFunc(snapshotSettle, func() {
			fyne.Do(func() {
				if w.covered && w.snap.Image == img {
					w.setVisible(false)
				}
			})
		})
	})
}

type webViewRenderer struct {
	view *webView
}

func (r *webViewRenderer) Destroy()           {}
func (r *webViewRenderer) Layout(s fyne.Size) { r.view.snap.Resize(s) }
func (r *webViewRenderer) MinSize() fyne.Size { return fyne.NewSize(100, 100) }
func (r *webViewRenderer) Refresh()           { r.view.snap.Refresh() }
func (r *webViewRenderer) Objects() []fyne.CanvasObject {
	return []fyne.CanvasObject{r.view.snap}
}
