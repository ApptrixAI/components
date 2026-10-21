//go:build (!darwin && !android) || !cgo

package subscription

import "fyne.io/fyne/v2"

func newStore(fyne.App, []string) (Store, error) {
	return nil, ErrUnsupported
}
