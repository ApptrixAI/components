package subscription

import (
	"errors"
	"fmt"
	"net/url"
	"time"

	"fyne.io/fyne/v2"
	"fyne.io/fyne/v2/container"
	"fyne.io/fyne/v2/dialog"
	"fyne.io/fyne/v2/theme"
	"fyne.io/fyne/v2/widget"
)

// ShowDialog opens a dialog listing the store's subscriptions, where the user
// can subscribe to one, see which are active and restore earlier purchases.
//
// terms is the terms of use (EULA) the subscriptions are sold under and
// privacy the app's privacy policy; both are linked from the foot of the
// dialog beside the store's management link. Apple requires working links to
// both wherever an app offers a subscription, and rejects a build without
// them. Either may be nil, and is then not shown.
func ShowDialog(store Store, terms, privacy *url.URL, win fyne.Window) {
	NewDialog(store, terms, privacy, win).Show()
}

// NewDialog builds the subscription management dialog without showing it, so
// the caller can resize it or hook SetOnClosed before Show. The terms and
// privacy links are as for ShowDialog.
func NewDialog(store Store, terms, privacy *url.URL, win fyne.Window) dialog.Dialog {
	m := newManager(store, terms, privacy)
	d := dialog.NewCustom("Subscriptions", "Close", m, win)
	d.SetOnClosed(m.stop)
	d.Resize(fyne.NewSize(420, 480))
	m.load()
	return d
}

// NewManager returns the subscription management UI as a widget, for apps that
// want to embed it in their own layout rather than show it in a dialog.
// It loads from the store as soon as it is created. The terms and privacy
// links are as for ShowDialog.
func NewManager(store Store, terms, privacy *url.URL) fyne.CanvasObject {
	m := newManager(store, terms, privacy)
	m.load()
	return m
}

// manager is the subscription list with its restore and manage controls.
type manager struct {
	widget.BaseWidget

	store Store

	list    *fyne.Container
	status  *widget.Label
	busy    *widget.ProgressBarInfinite
	restore *widget.Button
	// The links along the foot: the store's management page, and the terms
	// and privacy policy when the app gives them. A link with no URL is
	// hidden, and the row with it when none is left.
	manage, terms, privacy *widget.Hyperlink
	links                  *fyne.Container

	// rows is kept so purchase buttons can be disabled while one is running.
	rows []*row

	stopped bool
}

func newManager(store Store, terms, privacy *url.URL) *manager {
	m := &manager{store: store}
	m.ExtendBaseWidget(m)

	m.list = container.NewVBox()
	m.status = widget.NewLabel("")
	m.status.Wrapping = fyne.TextWrapWord
	m.status.Hide()
	m.busy = widget.NewProgressBarInfinite()
	m.restore = widget.NewButtonWithIcon("Restore Purchases", theme.HistoryIcon(), m.restorePurchases)
	m.manage = widget.NewHyperlink("Manage subscriptions", store.ManageURL())
	// Short names, so the row still fits a phone beside the manage link.
	m.terms = widget.NewHyperlink("Terms", terms)
	m.privacy = widget.NewHyperlink("Privacy", privacy)
	m.links = container.NewHBox()
	for _, l := range []*widget.Hyperlink{m.manage, m.terms, m.privacy} {
		if l.URL != nil {
			m.links.Add(l)
		}
	}
	if len(m.links.Objects) == 0 {
		m.links.Hide()
	}

	store.SetOnChanged(func() {
		if m.stopped {
			return
		}
		m.refreshStatus()
	})
	return m
}

func (m *manager) CreateRenderer() fyne.WidgetRenderer {
	footer := container.NewVBox(m.status, m.busy, m.restore, container.NewCenter(m.links))
	content := container.NewBorder(nil, footer, nil, nil, container.NewVScroll(m.list))
	return widget.NewSimpleRenderer(content)
}

// stop detaches from the store when the dialog closes so late replies do not
// touch a hidden UI.
func (m *manager) stop() {
	m.stopped = true
	m.store.SetOnChanged(nil)
}

// load fetches the subscriptions and builds the rows.
func (m *manager) load() {
	m.setBusy(true, "")
	go func() {
		subs, err := m.store.List()
		fyne.Do(func() {
			if m.stopped {
				return
			}
			m.setBusy(false, "")
			if err != nil {
				m.showError(err)
				return
			}
			m.setSubscriptions(subs)
		})
	}()
}

func (m *manager) setSubscriptions(subs []Subscription) {
	m.list.RemoveAll()
	m.rows = m.rows[:0]
	if len(subs) == 0 {
		m.list.Add(widget.NewLabel("No subscriptions are available."))
		m.list.Refresh()
		return
	}
	for i, s := range subs {
		if i > 0 {
			m.list.Add(widget.NewSeparator())
		}
		r := newRow(s, m.purchase)
		m.rows = append(m.rows, r)
		m.list.Add(r)
	}
	m.list.Refresh()
}

// refreshStatus re-reads which subscriptions are active without rebuilding
// the product list.
func (m *manager) refreshStatus() {
	go func() {
		active, err := m.store.Active()
		fyne.Do(func() {
			if m.stopped || err != nil {
				return
			}
			byID := map[string]Subscription{}
			for _, a := range active {
				byID[a.ID] = a
			}
			for _, r := range m.rows {
				a, ok := byID[r.sub.ID]
				r.setStatus(ok && a.Active, a.Expires)
			}
		})
	}()
}

func (m *manager) purchase(id string) {
	m.setBusy(true, "")
	m.setRowsEnabled(false)
	go func() {
		err := m.store.Purchase(id)
		fyne.Do(func() {
			if m.stopped {
				return
			}
			m.setBusy(false, "")
			m.setRowsEnabled(true)
			switch {
			case errors.Is(err, ErrCancelled):
				// the user changed their mind; nothing to report
			case errors.Is(err, ErrPending):
				m.setBusy(false, "Your purchase is awaiting payment. The subscription will start once it completes.")
			case err != nil:
				m.showError(err)
			default:
				m.refreshStatus()
			}
		})
	}()
}

func (m *manager) restorePurchases() {
	m.setBusy(true, "")
	m.setRowsEnabled(false)
	go func() {
		err := m.store.Restore()
		fyne.Do(func() {
			if m.stopped {
				return
			}
			m.setRowsEnabled(true)
			if err != nil {
				m.setBusy(false, "")
				m.showError(err)
				return
			}
			m.setBusy(false, "Purchases restored.")
			m.refreshStatus()
		})
	}()
}

func (m *manager) setRowsEnabled(enabled bool) {
	for _, r := range m.rows {
		r.setEnabled(enabled)
	}
}

// setBusy shows or hides the progress bar and sets the status text, hiding
// the label when the text is empty.
func (m *manager) setBusy(busy bool, text string) {
	if busy {
		m.busy.Show()
		m.busy.Start()
		m.restore.Disable()
	} else {
		m.busy.Stop()
		m.busy.Hide()
		m.restore.Enable()
	}
	m.status.SetText(text)
	m.status.Importance = widget.MediumImportance
	if text == "" {
		m.status.Hide()
	} else {
		m.status.Show()
	}
	m.status.Refresh()
}

func (m *manager) showError(err error) {
	m.status.SetText(err.Error())
	m.status.Importance = widget.DangerImportance
	m.status.Show()
	m.status.Refresh()
}

// row shows one subscription with its price and a subscribe button or
// active status.
type row struct {
	widget.BaseWidget

	sub     Subscription
	button  *widget.Button
	status  *widget.Label
	price   *widget.Label
	enabled bool
}

func newRow(s Subscription, onPurchase func(id string)) *row {
	r := &row{sub: s, enabled: true}
	r.ExtendBaseWidget(r)

	r.price = widget.NewLabel(priceText(s))
	r.button = widget.NewButtonWithIcon("Subscribe", theme.ConfirmIcon(), func() {
		onPurchase(s.ID)
	})
	r.button.Importance = widget.HighImportance
	r.status = widget.NewLabel("")
	r.status.Importance = widget.SuccessImportance
	r.setStatus(s.Active, s.Expires)
	return r
}

func (r *row) CreateRenderer() fyne.WidgetRenderer {
	title := widget.NewLabel(r.sub.Title)
	title.TextStyle.Bold = true
	title.Wrapping = fyne.TextWrapWord
	desc := widget.NewLabel(r.sub.Description)
	desc.Wrapping = fyne.TextWrapWord
	if r.sub.Description == "" {
		desc.Hide()
	}

	actions := container.NewStack(r.button, r.status)
	bottom := container.NewBorder(nil, nil, r.price, actions)
	return widget.NewSimpleRenderer(container.NewVBox(title, desc, bottom))
}

// setStatus switches the row between the subscribe button and the active
// status label.
func (r *row) setStatus(active bool, expires time.Time) {
	r.sub.Active = active
	r.sub.Expires = expires
	if !active {
		r.status.Hide()
		r.button.Show()
		return
	}
	text := "Active"
	if !expires.IsZero() {
		text = "Active until " + expires.Local().Format("2 Jan 2006")
	}
	r.status.SetText(text)
	r.button.Hide()
	r.status.Show()
}

func (r *row) setEnabled(enabled bool) {
	r.enabled = enabled
	if enabled {
		r.button.Enable()
	} else {
		r.button.Disable()
	}
}

// priceText formats the price, period and trial for display, such as
// "£4.99 / month, 7 day free trial".
func priceText(s Subscription) string {
	text := s.Price
	if text == "" {
		return ""
	}
	if !s.Period.IsZero() {
		if s.Period.Count == 1 {
			text += " / " + s.Period.Unit.String()
		} else {
			text += " / " + s.Period.String()
		}
	}
	if !s.Trial.IsZero() {
		text += fmt.Sprintf("\n%d %s free trial", s.Trial.Count, s.Trial.Unit)
	}
	return text
}
