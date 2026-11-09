package subscription

import (
	"errors"
	"net/url"
	"sync"
	"testing"
	"time"

	"fyne.io/fyne/v2"
	"fyne.io/fyne/v2/test"
	"fyne.io/fyne/v2/widget"
)

// fakeStore is an in-memory Store for exercising the UI.
type fakeStore struct {
	mu        sync.Mutex
	products  []Subscription
	active    map[string]bool
	purchased []string
	restored  int
	purchase  error // returned by Purchase when set
	listErr   error
	onChanged func()
}

func newFakeStore() *fakeStore {
	return &fakeStore{
		products: []Subscription{
			{ID: "monthly", Title: "Monthly", Description: "Billed every month",
				Price: "£4.99", Period: Period{1, Month}, Trial: Period{7, Day}},
			{ID: "yearly", Title: "Yearly", Price: "£39.99", Period: Period{1, Year}},
		},
		active: map[string]bool{},
	}
}

func (f *fakeStore) List() ([]Subscription, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.listErr != nil {
		return nil, f.listErr
	}
	out := make([]Subscription, len(f.products))
	copy(out, f.products)
	for i := range out {
		out[i].Active = f.active[out[i].ID]
	}
	return out, nil
}

func (f *fakeStore) Active() ([]Subscription, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	var out []Subscription
	for _, p := range f.products {
		if f.active[p.ID] {
			p.Active = true
			p.Expires = time.Date(2027, 3, 4, 0, 0, 0, 0, time.UTC)
			out = append(out, p)
		}
	}
	return out, nil
}

func (f *fakeStore) Purchase(id string) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.purchased = append(f.purchased, id)
	if f.purchase != nil {
		return f.purchase
	}
	f.active[id] = true
	return nil
}

func (f *fakeStore) Restore() error {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.restored++
	return nil
}

func (f *fakeStore) ManageURL() *url.URL {
	u, _ := url.Parse("https://example.com/manage")
	return u
}

func (f *fakeStore) SetOnChanged(fn func()) {
	f.mu.Lock()
	f.onChanged = fn
	f.mu.Unlock()
}

func (f *fakeStore) Close() {}

// settle waits for the goroutines the manager starts to finish and apply
// their results; the test driver runs fyne.Do callbacks inline.
func settle() {
	time.Sleep(50 * time.Millisecond)
}

func findButtons(t *testing.T, o fyne.CanvasObject) []*widget.Button {
	var out []*widget.Button
	var walk func(fyne.CanvasObject)
	walk = func(o fyne.CanvasObject) {
		switch v := o.(type) {
		case *widget.Button:
			out = append(out, v)
		case *fyne.Container:
			for _, c := range v.Objects {
				walk(c)
			}
		case fyne.Widget:
			for _, c := range test.TempWidgetRenderer(t, v).Objects() {
				walk(c)
			}
		}
	}
	walk(o)
	return out
}

func TestManagerListsProducts(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()
	m := newManager(store, nil, nil)
	w := test.NewTempWindow(t, m)
	w.Resize(fyne.NewSize(400, 400))
	m.load()
	settle()

	if len(m.rows) != 2 {
		t.Fatalf("got %d rows, want 2", len(m.rows))
	}
	if m.rows[0].sub.ID != "monthly" || m.rows[1].sub.ID != "yearly" {
		t.Errorf("rows in wrong order: %s, %s", m.rows[0].sub.ID, m.rows[1].sub.ID)
	}
	if m.rows[0].price.Text != "£4.99 / month\n7 day free trial" {
		t.Errorf("price text = %q", m.rows[0].price.Text)
	}
	if m.rows[1].price.Text != "£39.99 / year" {
		t.Errorf("price text = %q", m.rows[1].price.Text)
	}
	if !m.rows[0].button.Visible() || m.rows[0].status.Visible() {
		t.Error("inactive row should show the subscribe button")
	}
	if m.status.Visible() {
		t.Errorf("unexpected status %q", m.status.Text)
	}
	if m.busy.Visible() {
		t.Error("progress bar should hide once loaded")
	}
}

func TestManagerPurchase(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()
	m := newManager(store, nil, nil)
	test.NewTempWindow(t, m)
	m.load()
	settle()

	test.Tap(m.rows[1].button)
	settle()

	if len(store.purchased) != 1 || store.purchased[0] != "yearly" {
		t.Fatalf("purchased = %v", store.purchased)
	}
	r := m.rows[1]
	if r.button.Visible() || !r.status.Visible() {
		t.Error("purchased row should show its status instead of the button")
	}
	if r.status.Text != "Active until "+time.Date(2027, 3, 4, 0, 0, 0, 0, time.UTC).Local().Format("2 Jan 2006") {
		t.Errorf("status = %q", r.status.Text)
	}
	if m.rows[0].button.Visible() == false {
		t.Error("other row should still offer subscribing")
	}
}

func TestManagerPurchaseCancelled(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()
	store.purchase = ErrCancelled
	m := newManager(store, nil, nil)
	test.NewTempWindow(t, m)
	m.load()
	settle()

	test.Tap(m.rows[0].button)
	settle()

	if m.status.Visible() {
		t.Errorf("cancelling should not report an error, got %q", m.status.Text)
	}
	if !m.rows[0].button.Visible() || m.rows[0].button.Disabled() {
		t.Error("subscribe button should be back and enabled")
	}
}

func TestManagerPurchaseFailed(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()
	store.purchase = errors.New("card declined")
	m := newManager(store, nil, nil)
	test.NewTempWindow(t, m)
	m.load()
	settle()

	test.Tap(m.rows[0].button)
	settle()

	if !m.status.Visible() || m.status.Text != "card declined" {
		t.Errorf("status = %q visible=%v", m.status.Text, m.status.Visible())
	}
	if m.status.Importance != widget.DangerImportance {
		t.Error("errors should be shown with danger importance")
	}
}

func TestManagerPending(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()
	store.purchase = ErrPending
	m := newManager(store, nil, nil)
	test.NewTempWindow(t, m)
	m.load()
	settle()

	test.Tap(m.rows[0].button)
	settle()

	if !m.status.Visible() || m.status.Importance == widget.DangerImportance {
		t.Errorf("pending should be reported as information, got %q", m.status.Text)
	}
}

func TestManagerRestore(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()
	m := newManager(store, nil, nil)
	test.NewTempWindow(t, m)
	m.load()
	settle()

	store.mu.Lock()
	store.active["monthly"] = true
	store.mu.Unlock()
	test.Tap(m.restore)
	settle()

	if store.restored != 1 {
		t.Fatalf("restored %d times", store.restored)
	}
	if !m.rows[0].status.Visible() {
		t.Error("restored subscription should show as active")
	}
	if m.status.Text != "Purchases restored." {
		t.Errorf("status = %q", m.status.Text)
	}
}

func TestManagerOnChanged(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()
	m := newManager(store, nil, nil)
	test.NewTempWindow(t, m)
	m.load()
	settle()

	// a renewal or purchase outside the UI
	store.mu.Lock()
	store.active["yearly"] = true
	fn := store.onChanged
	store.mu.Unlock()
	if fn == nil {
		t.Fatal("manager should register for change notifications")
	}
	fn()
	settle()
	if !m.rows[1].status.Visible() {
		t.Error("row should update after the store reports a change")
	}

	m.stop()
	store.mu.Lock()
	cleared := store.onChanged == nil
	store.mu.Unlock()
	if !cleared {
		t.Error("stop should clear the change callback")
	}
}

func TestManagerListError(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()
	store.listErr = errors.New("offline")
	m := newManager(store, nil, nil)
	test.NewTempWindow(t, m)
	m.load()
	settle()

	if !m.status.Visible() || m.status.Text != "offline" {
		t.Errorf("status = %q", m.status.Text)
	}
	if len(m.rows) != 0 {
		t.Error("no rows expected after a failed load")
	}
}

func TestManagerEmpty(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()
	store.products = nil
	m := newManager(store, nil, nil)
	test.NewTempWindow(t, m)
	m.load()
	settle()

	if len(m.list.Objects) != 1 {
		t.Fatalf("expected a single placeholder, got %d objects", len(m.list.Objects))
	}
	if l, ok := m.list.Objects[0].(*widget.Label); !ok || l.Text != "No subscriptions are available." {
		t.Errorf("placeholder = %#v", m.list.Objects[0])
	}
}

func TestNewDialog(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()
	w := test.NewTempWindow(t, widget.NewLabel("app"))
	d := NewDialog(store, nil, nil, w)
	d.Show()
	settle()

	if len(findButtons(t, w.Canvas().Overlays().Top())) < 3 {
		t.Error("dialog should show subscribe, restore and close buttons")
	}
	d.Hide()
	store.mu.Lock()
	cleared := store.onChanged == nil
	store.mu.Unlock()
	if !cleared {
		t.Error("closing the dialog should detach from the store")
	}
}

func TestPriceText(t *testing.T) {
	cases := []struct {
		sub  Subscription
		want string
	}{
		{Subscription{Price: "$1", Period: Period{1, Month}}, "$1 / month"},
		{Subscription{Price: "$1", Period: Period{3, Month}}, "$1 / 3 months"},
		{Subscription{Price: "$1"}, "$1"},
		{Subscription{}, ""},
		{Subscription{Price: "$1", Period: Period{1, Year}, Trial: Period{1, Month}}, "$1 / year\n1 month free trial"},
	}
	for _, c := range cases {
		if got := priceText(c.sub); got != c.want {
			t.Errorf("priceText(%+v) = %q, want %q", c.sub, got, c.want)
		}
	}
}

func TestManagerLegalLinks(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()

	plain := newManager(store, nil, nil)
	if n := len(plain.links.Objects); n != 1 {
		t.Fatalf("without links the foot should hold only the manage link, got %d", n)
	}

	terms, _ := url.Parse("https://example.com/terms")
	privacy, _ := url.Parse("https://example.com/privacy")
	m := newManager(store, terms, privacy)
	test.NewTempWindow(t, m)
	if n := len(m.links.Objects); n != 3 {
		t.Fatalf("expected manage, terms and privacy links, got %d", n)
	}
	if m.terms.URL.String() != terms.String() || m.privacy.URL.String() != privacy.String() {
		t.Errorf("links = %v, %v", m.terms.URL, m.privacy.URL)
	}
	// The row has to fit a dialog on a phone held upright.
	if w := m.links.MinSize().Width; w > 340 {
		t.Errorf("link row is %v wide, too wide for a phone", w)
	}
}

func TestManagerNoLinks(t *testing.T) {
	test.NewTempApp(t)
	store := newFakeStore()
	m := newManager(&noManageStore{store}, nil, nil)
	if m.links.Visible() {
		t.Error("the link row should hide when there is nothing to link")
	}
}

// noManageStore is a store with no management page.
type noManageStore struct{ *fakeStore }

func (noManageStore) ManageURL() *url.URL { return nil }
