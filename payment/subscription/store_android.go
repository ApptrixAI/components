//go:build android && cgo

package subscription

/*
#cgo LDFLAGS: -landroid -llog

#include "store_android.h"
#include <stdlib.h>
*/
import "C"

import (
	_ "embed"
	"encoding/json"
	"errors"
	"fmt"
	"net/url"
	"runtime/cgo"
	"sync"
	"time"
	"unsafe"

	"fyne.io/fyne/v2"
	"fyne.io/fyne/v2/driver"
)

// helperDex is the compiled org.apptrix.billing.Helper class; see
// android/Helper.java and android/build.sh.
//
//go:embed billing_helper.dex
var helperDex []byte

// Play Billing response codes used here.
const (
	billingOK               = 0
	billingUserCancelled    = 1
	billingItemAlreadyOwned = 7

	purchaseStatePurchased = 1
	purchaseStatePending   = 2

	recurrenceInfinite = 1
)

// store is the Google Play Billing backend.
type store struct {
	known
	app    fyne.App
	inst   *C.BillingInstance
	handle cgo.Handle

	mu        sync.Mutex
	onChanged func()
	products  map[string]Subscription
	// offers maps a product ID to the offer token used when purchasing it.
	offers map[string]string

	// setupDone is closed when the client has reported whether it connected,
	// with the failure, if it was one, in setupErr.
	setupDone   chan struct{}
	setupOnce   sync.Once
	setupErr    error
	productsCh  chan event
	purchasesCh chan event
	updatedCh   chan event
	ackCh       chan event
	// purchasing is set while Purchase waits, so unsolicited updates can be
	// told apart from the reply to the purchase flow.
	purchasing bool

	listMu, purchasesMu, purchaseMu, ackMu sync.Mutex
}

type event struct {
	code int
	msg  string
	json string
}

func (e event) err() error {
	if e.code == billingOK {
		return nil
	}
	if e.msg == "" {
		return fmt.Errorf("subscription: Play Billing error %d", e.code)
	}
	return fmt.Errorf("subscription: %s (Play Billing error %d)", e.msg, e.code)
}

// playProduct and friends mirror the JSON written by store_android.c.
type playProduct struct {
	ID          string      `json:"id"`
	Title       string      `json:"title"`
	Description string      `json:"description"`
	Offers      []playOffer `json:"offers"`
}

type playOffer struct {
	BasePlan string      `json:"basePlan"`
	OfferID  string      `json:"offerId"`
	Token    string      `json:"token"`
	Phases   []playPhase `json:"phases"`
}

type playPhase struct {
	Price      string `json:"price"`
	Micros     int64  `json:"micros"`
	Currency   string `json:"currency"`
	Period     string `json:"period"`
	Recurrence int    `json:"recurrence"`
	Cycles     int    `json:"cycles"`
}

type playPurchase struct {
	Products     []string `json:"products"`
	Token        string   `json:"token"`
	State        int      `json:"state"`
	AutoRenewing bool     `json:"autoRenewing"`
	Acknowledged bool     `json:"acknowledged"`
	OrderID      string   `json:"orderId"`
	Time         int64    `json:"time"`
}

func newStore(app fyne.App, ids []string) (Store, error) {
	err := driver.RunNative(func(ctx any) error {
		ac, ok := ctx.(*driver.AndroidContext)
		if !ok || ac.VM == 0 || ac.Env == 0 || ac.Ctx == 0 {
			return errors.New("subscription: no Android context available")
		}
		C.Billing_Init(
			(*C.JavaVM)(unsafe.Pointer(ac.VM)),
			(*C.JNIEnv)(unsafe.Pointer(ac.Env)),
			C.jobject(unsafe.Pointer(ac.Ctx)),
			unsafe.Pointer(&helperDex[0]), C.int(len(helperDex)),
		)
		return nil
	})
	if err != nil {
		return nil, err
	}
	if C.Billing_Available() == 0 {
		return nil, errors.New("subscription: the Play Billing Library is not bundled in this app")
	}

	s := &store{
		app:         app,
		known:       known{ids: ids},
		products:    map[string]Subscription{},
		offers:      map[string]string{},
		setupDone:   make(chan struct{}),
		productsCh:  make(chan event, 1),
		purchasesCh: make(chan event, 1),
		updatedCh:   make(chan event, 1),
		ackCh:       make(chan event, 1),
	}
	s.handle = cgo.NewHandle(s)
	s.inst = C.Billing_Create(C.uintptr_t(s.handle))
	if s.inst == nil {
		s.handle.Delete()
		return nil, errors.New("subscription: could not create the billing client")
	}
	// The client connects on the UI thread and reports back later; the first
	// call waits for that in ready. Waiting here would hold up whoever calls
	// New, and at start-up that is the goroutine the UI thread is waiting
	// on, which would stop the connection ever being made.
	return s, nil
}

// ready waits for the billing client to have connected, once, and returns
// the outcome of that connection.
func (s *store) ready() error {
	select {
	case <-s.setupDone:
	case <-time.After(timeout):
		return ErrTimeout
	}
	return s.setupErr
}

func (s *store) Close() {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.inst == nil {
		return
	}
	C.Billing_Destroy(s.inst)
	s.inst = nil
	s.handle.Delete()
}

func (s *store) SetOnChanged(fn func()) {
	s.mu.Lock()
	s.onChanged = fn
	s.mu.Unlock()
}

func (s *store) changed() {
	s.mu.Lock()
	fn := s.onChanged
	s.mu.Unlock()
	if fn != nil {
		fyne.Do(fn)
	}
}

func (s *store) ManageURL() *url.URL {
	u, _ := url.Parse("https://play.google.com/store/account/subscriptions")
	if s.app != nil && s.app.UniqueID() != "" {
		q := u.Query()
		q.Set("package", s.app.UniqueID())
		u.RawQuery = q.Encode()
	}
	return u
}

// await drains any stale reply then runs send and waits for the next event.
func await(ch chan event, send func()) (event, error) {
	select {
	case <-ch:
	default:
	}
	send()
	select {
	case ev := <-ch:
		return ev, nil
	case <-time.After(timeout):
		return event{}, ErrTimeout
	}
}

func (s *store) List() ([]Subscription, error) {
	s.listMu.Lock()
	defer s.listMu.Unlock()

	if err := s.ready(); err != nil {
		return nil, err
	}
	ids, err := json.Marshal(s.ids)
	if err != nil {
		return nil, err
	}
	ev, err := await(s.productsCh, func() {
		cids := C.CString(string(ids))
		defer C.free(unsafe.Pointer(cids))
		C.Billing_QueryProducts(s.inst, cids)
	})
	if err != nil {
		return nil, err
	}
	if err := ev.err(); err != nil {
		return nil, err
	}
	var raw []playProduct
	if err := json.Unmarshal([]byte(ev.json), &raw); err != nil {
		return nil, err
	}

	byID := map[string]playProduct{}
	for _, p := range raw {
		byID[p.ID] = p
	}
	var products []Subscription
	s.mu.Lock()
	for _, id := range s.ids {
		p, ok := byID[id]
		if !ok {
			continue
		}
		sub, token := fromPlay(p)
		s.products[id] = sub
		s.offers[id] = token
		products = append(products, sub)
	}
	s.mu.Unlock()

	active, err := s.Active()
	if err != nil {
		return nil, err
	}
	return merge(products, active), nil
}

// fromPlay converts a Play product to a Subscription and picks the offer to
// buy: the first base plan, preferring one of its offers with a free trial.
func fromPlay(p playProduct) (Subscription, string) {
	sub := Subscription{ID: p.ID, Title: p.Title, Description: p.Description}
	if len(p.Offers) == 0 {
		return sub, ""
	}
	base := p.Offers[0]
	for _, o := range p.Offers {
		if o.OfferID == "" {
			base = o
			break
		}
	}
	sub.Group = base.BasePlan
	chosen := base
	for _, o := range p.Offers {
		if o.BasePlan != base.BasePlan || o.OfferID == "" {
			continue
		}
		if trial := freePhase(o); !trial.IsZero() {
			chosen = o
			break
		}
	}

	// The recurring phase carries the ongoing price; fall back to the last.
	for _, ph := range chosen.Phases {
		if ph.Recurrence == recurrenceInfinite || ph == chosen.Phases[len(chosen.Phases)-1] {
			sub.Price = ph.Price
			sub.Currency = ph.Currency
			sub.Amount = float64(ph.Micros) / 1e6
			sub.Period = parseISOPeriod(ph.Period)
			break
		}
	}
	sub.Trial = freePhase(chosen)
	return sub, chosen.Token
}

// freePhase returns the length of a free introductory phase in the offer.
func freePhase(o playOffer) Period {
	for _, ph := range o.Phases {
		if ph.Micros == 0 && ph.Recurrence != recurrenceInfinite {
			p := parseISOPeriod(ph.Period)
			if ph.Cycles > 1 {
				p.Count *= ph.Cycles
			}
			return p
		}
	}
	return Period{}
}

func (s *store) Active() ([]Subscription, error) {
	purchases, err := s.queryPurchases()
	if err != nil {
		return nil, err
	}
	s.acknowledge(purchases)

	s.mu.Lock()
	defer s.mu.Unlock()
	seen := map[string]bool{}
	var out []Subscription
	for _, p := range purchases {
		if p.State != purchaseStatePurchased {
			continue
		}
		for _, id := range p.Products {
			if seen[id] {
				continue
			}
			seen[id] = true
			sub, ok := s.products[id]
			if !ok {
				sub = Subscription{ID: id, Title: id}
			}
			sub.Active = true
			out = append(out, sub)
		}
	}
	return out, nil
}

func (s *store) queryPurchases() ([]playPurchase, error) {
	s.purchasesMu.Lock()
	defer s.purchasesMu.Unlock()

	if err := s.ready(); err != nil {
		return nil, err
	}
	ev, err := await(s.purchasesCh, func() { C.Billing_QueryPurchases(s.inst) })
	if err != nil {
		return nil, err
	}
	if err := ev.err(); err != nil {
		return nil, err
	}
	var purchases []playPurchase
	if err := json.Unmarshal([]byte(ev.json), &purchases); err != nil {
		return nil, err
	}
	return purchases, nil
}

// acknowledge confirms new purchases with Google Play; unacknowledged
// purchases are refunded after three days.
func (s *store) acknowledge(purchases []playPurchase) {
	s.ackMu.Lock()
	defer s.ackMu.Unlock()
	for _, p := range purchases {
		if p.State != purchaseStatePurchased || p.Acknowledged || p.Token == "" {
			continue
		}
		ev, err := await(s.ackCh, func() {
			ctoken := C.CString(p.Token)
			defer C.free(unsafe.Pointer(ctoken))
			C.Billing_Acknowledge(s.inst, ctoken)
		})
		if err == nil {
			err = ev.err()
		}
		if err != nil {
			fyne.LogError("subscription: acknowledging purchase", err)
		}
	}
}

func (s *store) Purchase(id string) error {
	if s.index(id) < 0 {
		return fmt.Errorf("subscription: unknown product %q", id)
	}
	if err := s.ready(); err != nil {
		return err
	}
	s.mu.Lock()
	token, loaded := s.offers[id]
	s.mu.Unlock()
	if !loaded {
		if _, err := s.List(); err != nil {
			return err
		}
		s.mu.Lock()
		token = s.offers[id]
		s.mu.Unlock()
	}

	s.purchaseMu.Lock()
	defer s.purchaseMu.Unlock()
	select {
	case <-s.updatedCh:
	default:
	}
	s.mu.Lock()
	s.purchasing = true
	s.mu.Unlock()
	defer func() {
		s.mu.Lock()
		s.purchasing = false
		s.mu.Unlock()
	}()

	cid := C.CString(id)
	defer C.free(unsafe.Pointer(cid))
	ctoken := C.CString(token)
	defer C.free(unsafe.Pointer(ctoken))
	if C.Billing_Purchase(s.inst, cid, ctoken) == 0 {
		return fmt.Errorf("subscription: product %q is not available from the store", id)
	}

	// The purchase sheet can stay open indefinitely; Play reports every
	// outcome including cancellation, so there is no timeout here.
	ev := <-s.updatedCh
	switch ev.code {
	case billingUserCancelled:
		return ErrCancelled
	case billingItemAlreadyOwned:
		s.changed()
		return nil
	case billingOK:
	default:
		return ev.err()
	}

	var purchases []playPurchase
	if err := json.Unmarshal([]byte(ev.json), &purchases); err != nil {
		return err
	}
	s.acknowledge(purchases)
	for _, p := range purchases {
		for _, pid := range p.Products {
			if pid != id {
				continue
			}
			if p.State == purchaseStatePending {
				s.changed()
				return ErrPending
			}
			s.changed()
			return nil
		}
	}
	return errors.New("subscription: purchase was not confirmed")
}

// Restore re-reads purchases from Google Play, which keeps them with the
// account, and acknowledges any that need it.
func (s *store) Restore() error {
	purchases, err := s.queryPurchases()
	if err != nil {
		return err
	}
	s.acknowledge(purchases)
	s.changed()
	return nil
}

//export goBillingEvent
func goBillingEvent(h C.uintptr_t, kind C.int, code C.int, cmsg *C.char, cjson *C.char) {
	s, _ := cgo.Handle(h).Value().(*store)
	if s == nil {
		return
	}
	ev := event{code: int(code), msg: C.GoString(cmsg), json: C.GoString(cjson)}

	var ch chan event
	switch kind {
	case C.BILLING_EV_SETUP:
		s.setupOnce.Do(func() {
			s.setupErr = ev.err()
			close(s.setupDone)
		})
		return
	case C.BILLING_EV_PRODUCTS:
		ch = s.productsCh
	case C.BILLING_EV_PURCHASES:
		ch = s.purchasesCh
	case C.BILLING_EV_ACK:
		ch = s.ackCh
	case C.BILLING_EV_UPDATED:
		s.mu.Lock()
		waiting := s.purchasing
		s.mu.Unlock()
		if !waiting {
			// a renewal, or a purchase finishing outside Purchase
			if ev.code == billingOK {
				s.changed()
			}
			return
		}
		ch = s.updatedCh
	default:
		return
	}
	select {
	case ch <- ev:
	default:
	}
}
