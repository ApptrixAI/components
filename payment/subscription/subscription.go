// Package subscription integrates auto-renewing subscriptions from the
// App Store (iOS and macOS) and Google Play (Android) into Fyne apps.
//
// Create a Store with New, giving the product identifiers configured in
// App Store Connect or the Play Console, then either query it directly
// (List, Active, Purchase, Restore) or hand it to ShowDialog for a ready-made
// management screen.
package subscription // import "apptrix.org/components/payment/subscription"

import (
	"errors"
	"fmt"
	"net/url"
	"time"

	"fyne.io/fyne/v2"
)

// ErrUnsupported is returned by New when the current platform has no
// subscription store, for example on Linux or Windows.
var ErrUnsupported = errors.New("subscription: no store available on this platform")

// ErrCancelled is returned by Purchase when the user dismissed the store's
// purchase flow without paying.
var ErrCancelled = errors.New("subscription: purchase cancelled")

// ErrPending is returned by Purchase when the store accepted the order but
// payment has not yet completed, for example cash payment at a shop or a
// purchase awaiting parental approval. The subscription becomes active later
// and OnChanged fires when it does.
var ErrPending = errors.New("subscription: purchase is pending")

// ErrTimeout is returned when the store did not answer in a reasonable time.
var ErrTimeout = errors.New("subscription: store did not respond")

// PeriodUnit is the unit of a subscription billing Period.
type PeriodUnit int

const (
	Day PeriodUnit = iota
	Week
	Month
	Year
)

// Period is a length of time used for billing cycles and free trials.
type Period struct {
	Count int
	Unit  PeriodUnit
}

// IsZero reports whether the period has no length, meaning "none".
func (p Period) IsZero() bool {
	return p.Count <= 0
}

// String returns the singular unit name, such as "month".
func (u PeriodUnit) String() string {
	switch u {
	case Day:
		return "day"
	case Week:
		return "week"
	case Month:
		return "month"
	case Year:
		return "year"
	}
	return "period"
}

// String returns a human-readable period such as "1 month" or "7 days".
func (p Period) String() string {
	if p.IsZero() {
		return ""
	}
	if p.Count == 1 {
		return "1 " + p.Unit.String()
	}
	return fmt.Sprintf("%d %ss", p.Count, p.Unit)
}

// Subscription describes one auto-renewing subscription product, as reported
// by the store, together with its status for the current user.
type Subscription struct {
	// ID is the product identifier configured with the store.
	ID string
	// Title and Description are the localised product texts from the store.
	Title       string
	Description string

	// Price is the localised, formatted price such as "£4.99".
	Price string
	// Currency is the ISO 4217 currency code of Amount.
	Currency string
	// Amount is the numeric price in Currency units.
	Amount float64
	// Period is the billing cycle; it may be zero if the store did not say.
	Period Period
	// Trial is the length of the introductory free trial, zero if none.
	Trial Period
	// Group identifies the subscription group (Apple) or base plan (Google)
	// the product belongs to. It is informational only.
	Group string

	// Active reports whether the current store user holds this subscription.
	Active bool
	// Expires is when the current period ends; zero if unknown or inactive.
	// Google Play does not report expiry to the app, so it is zero there.
	Expires time.Time
}

// Store is a connection to the platform's subscription store.
//
// Blocking calls may take a while since they talk to the store over the
// network; call them from a goroutine rather than the Fyne event loop.
type Store interface {
	// List returns the subscription products this store was created with,
	// filled in with details from the app store. Products the store does not
	// recognise are omitted. Status fields are filled in from Active.
	List() ([]Subscription, error)

	// Active returns the subscriptions the current store user currently holds.
	// A product that is active but not in the configured list is returned
	// with only its ID filled in.
	Active() ([]Subscription, error)

	// Purchase runs the store's purchase flow for the given product and
	// returns when it ends. It returns nil if the subscription is now active,
	// ErrCancelled if the user backed out, ErrPending if payment is still in
	// progress, or another error describing the failure.
	Purchase(productID string) error

	// Restore asks the store for purchases made with the current store
	// account, such as on another device or before a reinstall, and makes
	// them available to Active.
	Restore() error

	// ManageURL is the web page where the user can change or cancel their
	// subscriptions with the store.
	ManageURL() *url.URL

	// SetOnChanged registers a callback, run on the Fyne goroutine, invoked
	// whenever the set of active subscriptions may have changed, for example
	// after a purchase, restore, renewal or cancellation. Pass nil to clear it.
	SetOnChanged(func())

	// Close disconnects from the store. The Store must not be used afterwards.
	Close()
}

// New connects to the platform's subscription store for the given product
// identifiers, on behalf of the given app. The app's unique ID identifies it
// to the store where that is needed, as in the Google Play management link.
//
// It returns at once: the store connects in the background and the first
// call that needs it waits for that, so New is safe to call while the app is
// starting. It returns ErrUnsupported on platforms without a store, or an
// error if the store could not be set up at all (for example the Play Billing
// Library is not bundled in the APK). A store that cannot be reached, such as
// a device without Google Play or a Mac app not signed for the App Store,
// reports that from List, Active and Purchase instead.
func New(app fyne.App, productIDs ...string) (Store, error) {
	if len(productIDs) == 0 {
		return nil, errors.New("subscription: at least one product ID is required")
	}
	return newStore(app, productIDs)
}

// timeout is how long blocking calls wait for the store to reply.
const timeout = 30 * time.Second

// known holds the configured product identifiers in order, shared by all
// backends.
type known struct {
	ids []string
}

func (k known) index(id string) int {
	for i, v := range k.ids {
		if v == id {
			return i
		}
	}
	return -1
}

// merge fills in the status fields of products from the active set, appending
// any active product that is not in the catalogue.
func merge(products []Subscription, active []Subscription) []Subscription {
	byID := make(map[string]Subscription, len(active))
	for _, a := range active {
		byID[a.ID] = a
	}
	out := make([]Subscription, 0, len(products))
	for _, p := range products {
		if a, ok := byID[p.ID]; ok {
			p.Active = a.Active
			p.Expires = a.Expires
			delete(byID, p.ID)
		}
		out = append(out, p)
	}
	for _, a := range active {
		if _, left := byID[a.ID]; left {
			out = append(out, a)
		}
	}
	return out
}

// parseISOPeriod reads an ISO 8601 duration such as "P1M", "P2W" or "P7D" as
// used by Google Play. Unknown or malformed values give a zero Period.
func parseISOPeriod(s string) Period {
	if len(s) < 3 || s[0] != 'P' {
		return Period{}
	}
	n := 0
	for _, c := range s[1 : len(s)-1] {
		if c < '0' || c > '9' {
			return Period{}
		}
		n = n*10 + int(c-'0')
	}
	var unit PeriodUnit
	switch s[len(s)-1] {
	case 'D':
		unit = Day
	case 'W':
		unit = Week
	case 'M':
		unit = Month
	case 'Y':
		unit = Year
	default:
		return Period{}
	}
	return Period{Count: n, Unit: unit}
}
