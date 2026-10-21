//go:build darwin && cgo

package subscription

/*
#cgo CFLAGS: -x objective-c -fobjc-arc -Wno-deprecated-declarations
#cgo LDFLAGS: -framework Foundation -framework StoreKit

#include "store_darwin.h"
#include <stdlib.h>
*/
import "C"

import (
	"encoding/json"
	"errors"
	"fmt"
	"net/url"
	"os"
	"runtime/cgo"
	"sync"
	"time"
	"unsafe"

	"fyne.io/fyne/v2"
)

// store is the StoreKit backend used on macOS and iOS.
type store struct {
	known
	inst   *C.StoreInstance
	handle cgo.Handle

	mu        sync.Mutex
	onChanged func()
	// products caches the catalogue from the last successful List, keyed by
	// ID, so Active can fill in titles and prices.
	products map[string]Subscription
	// purchases holds the reply channel for each purchase in progress.
	purchases map[string]chan error

	// listMu serialises List calls since StoreKit replies are not tagged.
	listMu     sync.Mutex
	productsCh chan productsReply
	restoreMu  sync.Mutex
	restoreCh  chan error
	receiptCh  chan error
}

type productsReply struct {
	products []Subscription
	err      error
}

// appleProduct mirrors the JSON written by Store_RequestProducts.
type appleProduct struct {
	ID          string  `json:"id"`
	Title       string  `json:"title"`
	Description string  `json:"description"`
	Price       float64 `json:"price"`
	Currency    string  `json:"currency"`
	Formatted   string  `json:"formatted"`
	PeriodUnit  int     `json:"periodUnit"`
	PeriodCount int     `json:"periodCount"`
	TrialUnit   int     `json:"trialUnit"`
	TrialCount  int     `json:"trialCount"`
	Group       string  `json:"group"`
}

func newStore(_ fyne.App, ids []string) (Store, error) {
	s := &store{
		known:      known{ids: ids},
		products:   map[string]Subscription{},
		purchases:  map[string]chan error{},
		productsCh: make(chan productsReply, 1),
		restoreCh:  make(chan error, 1),
		receiptCh:  make(chan error, 1),
	}
	s.handle = cgo.NewHandle(s)
	s.inst = C.Store_Create(C.uintptr_t(s.handle))
	if s.inst == nil {
		s.handle.Delete()
		return nil, errors.New("subscription: StoreKit is not available")
	}
	return s, nil
}

func (s *store) Close() {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.inst == nil {
		return
	}
	C.Store_Destroy(s.inst)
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
	u, _ := url.Parse("https://apps.apple.com/account/subscriptions")
	return u
}

func (s *store) List() ([]Subscription, error) {
	if C.Store_CanMakePayments() == 0 {
		return nil, errors.New("subscription: purchases are not allowed on this device")
	}
	s.listMu.Lock()
	defer s.listMu.Unlock()

	ids, err := json.Marshal(s.ids)
	if err != nil {
		return nil, err
	}
	cids := C.CString(string(ids))
	defer C.free(unsafe.Pointer(cids))
	// drain a stale reply from a timed-out request
	select {
	case <-s.productsCh:
	default:
	}
	C.Store_RequestProducts(s.inst, cids)

	var reply productsReply
	select {
	case reply = <-s.productsCh:
	case <-time.After(timeout):
		return nil, ErrTimeout
	}
	if reply.err != nil {
		return nil, reply.err
	}

	s.mu.Lock()
	for _, p := range reply.products {
		s.products[p.ID] = p
	}
	s.mu.Unlock()

	active, err := s.Active()
	if err != nil {
		return nil, err
	}
	return merge(reply.products, active), nil
}

// Active reads subscription status from the app's receipt. A missing receipt
// means no purchases are known, which is normal before the first purchase and
// in development builds.
func (s *store) Active() ([]Subscription, error) {
	data, err := s.readReceipt()
	if err != nil {
		return nil, err
	}
	if data == nil {
		return nil, nil
	}
	purchases, err := parseReceipt(data)
	if err != nil {
		return nil, err
	}
	active := activeFromReceipt(purchases, time.Now())

	s.mu.Lock()
	defer s.mu.Unlock()
	var out []Subscription
	for _, id := range s.ids {
		exp, ok := active[id]
		if !ok {
			continue
		}
		sub := s.products[id]
		sub.ID = id
		sub.Active = true
		sub.Expires = exp
		out = append(out, sub)
		delete(active, id)
	}
	for id, exp := range active {
		out = append(out, Subscription{ID: id, Title: id, Active: true, Expires: exp})
	}
	return out, nil
}

// readReceipt returns the receipt bytes, or nil if there is no receipt yet.
func (s *store) readReceipt() ([]byte, error) {
	cpath := C.Store_CopyReceiptPath()
	if cpath == nil {
		return nil, nil
	}
	path := C.GoString(cpath)
	C.free(unsafe.Pointer(cpath))

	data, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	return data, err
}

func (s *store) Purchase(id string) error {
	if s.index(id) < 0 {
		return fmt.Errorf("subscription: unknown product %q", id)
	}
	s.mu.Lock()
	_, loaded := s.products[id]
	s.mu.Unlock()
	if !loaded {
		if _, err := s.List(); err != nil {
			return err
		}
	}

	ch := make(chan error, 1)
	s.mu.Lock()
	if _, busy := s.purchases[id]; busy {
		s.mu.Unlock()
		return errors.New("subscription: purchase already in progress")
	}
	s.purchases[id] = ch
	s.mu.Unlock()
	defer func() {
		s.mu.Lock()
		delete(s.purchases, id)
		s.mu.Unlock()
	}()

	cid := C.CString(id)
	defer C.free(unsafe.Pointer(cid))
	if C.Store_Purchase(s.inst, cid) == 0 {
		return fmt.Errorf("subscription: product %q is not available from the store", id)
	}

	// Purchase sheets can stay open indefinitely, so there is no timeout here;
	// every outcome, including cancellation, is reported by StoreKit.
	err := <-ch
	if err == nil || errors.Is(err, ErrPending) {
		s.changed()
	}
	return err
}

// Restore replays the account's transactions and makes sure the receipt is
// present, then signals a change.
func (s *store) Restore() error {
	s.restoreMu.Lock()
	defer s.restoreMu.Unlock()

	select {
	case <-s.restoreCh:
	default:
	}
	C.Store_Restore(s.inst)
	select {
	case err := <-s.restoreCh:
		if err != nil {
			return err
		}
	case <-time.After(timeout):
		return ErrTimeout
	}

	data, err := s.readReceipt()
	if err != nil {
		return err
	}
	if data == nil {
		select {
		case <-s.receiptCh:
		default:
		}
		C.Store_RefreshReceipt(s.inst)
		select {
		case err := <-s.receiptCh:
			if err != nil {
				return err
			}
		case <-time.After(timeout):
			return ErrTimeout
		}
	}
	s.changed()
	return nil
}

func storeFromHandle(h C.uintptr_t) *store {
	s, _ := cgo.Handle(h).Value().(*store)
	return s
}

func cError(cerr *C.char) error {
	if cerr == nil {
		return nil
	}
	msg := C.GoString(cerr)
	if msg == "" {
		return nil
	}
	return errors.New("subscription: " + msg)
}

//export goStoreProducts
func goStoreProducts(h C.uintptr_t, cjson *C.char, cerr *C.char) {
	s := storeFromHandle(h)
	if s == nil {
		return
	}
	reply := productsReply{err: cError(cerr)}
	if reply.err == nil {
		var raw []appleProduct
		if err := json.Unmarshal([]byte(C.GoString(cjson)), &raw); err != nil {
			reply.err = err
		}
		// keep the configured order
		byID := map[string]appleProduct{}
		for _, p := range raw {
			byID[p.ID] = p
		}
		for _, id := range s.ids {
			if p, ok := byID[id]; ok {
				reply.products = append(reply.products, fromApple(p))
			}
		}
	}
	select {
	case s.productsCh <- reply:
	default:
	}
}

func fromApple(p appleProduct) Subscription {
	sub := Subscription{
		ID:          p.ID,
		Title:       p.Title,
		Description: p.Description,
		Price:       p.Formatted,
		Currency:    p.Currency,
		Amount:      p.Price,
		Group:       p.Group,
	}
	if p.PeriodUnit >= 0 {
		sub.Period = Period{Count: p.PeriodCount, Unit: PeriodUnit(p.PeriodUnit)}
	}
	if p.TrialUnit >= 0 {
		sub.Trial = Period{Count: p.TrialCount, Unit: PeriodUnit(p.TrialUnit)}
	}
	return sub
}

//export goStoreTransaction
func goStoreTransaction(h C.uintptr_t, cid *C.char, state C.int, cerr *C.char) {
	s := storeFromHandle(h)
	if s == nil {
		return
	}
	id := C.GoString(cid)

	var result error
	switch state {
	case C.STORE_TX_PURCHASED, C.STORE_TX_RESTORED:
		result = nil
	case C.STORE_TX_CANCELLED:
		result = ErrCancelled
	case C.STORE_TX_DEFERRED:
		result = ErrPending
	default:
		result = cError(cerr)
		if result == nil {
			result = errors.New("subscription: purchase failed")
		}
	}

	s.mu.Lock()
	ch, waiting := s.purchases[id]
	s.mu.Unlock()
	if waiting {
		select {
		case ch <- result:
		default:
		}
		return
	}
	// A renewal, a restored transaction or a purchase finishing after a
	// restart: nobody is waiting, but the entitlements may have changed.
	if result == nil {
		s.changed()
	}
}

//export goStoreRestoreFinished
func goStoreRestoreFinished(h C.uintptr_t, cerr *C.char) {
	s := storeFromHandle(h)
	if s == nil {
		return
	}
	select {
	case s.restoreCh <- cError(cerr):
	default:
	}
}

//export goStoreReceiptRefreshed
func goStoreReceiptRefreshed(h C.uintptr_t, cerr *C.char) {
	s := storeFromHandle(h)
	if s == nil {
		return
	}
	select {
	case s.receiptCh <- cError(cerr):
	default:
	}
}
