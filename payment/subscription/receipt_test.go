package subscription

import (
	"encoding/asn1"
	"testing"
	"time"
)

// der builds a DER element from a tag byte and content.
func der(tag byte, content ...[]byte) []byte {
	var body []byte
	for _, c := range content {
		body = append(body, c...)
	}
	n := len(body)
	out := []byte{tag}
	switch {
	case n < 0x80:
		out = append(out, byte(n))
	case n < 0x100:
		out = append(out, 0x81, byte(n))
	default:
		out = append(out, 0x82, byte(n>>8), byte(n))
	}
	return append(out, body...)
}

func derInt(v int) []byte {
	b, _ := asn1.Marshal(v)
	return b
}

func derUTF8(s string) []byte { return der(0x0c, []byte(s)) }
func derIA5(s string) []byte  { return der(0x16, []byte(s)) }

// attr encodes one receipt attribute: SEQUENCE { type, version, OCTET STRING value }.
func attr(typ int, value []byte) []byte {
	return der(0x30, derInt(typ), derInt(1), der(0x04, value))
}

type testPurchase struct {
	id                 string
	tx                 string
	expires, cancelled string
}

func inApp(p testPurchase) []byte {
	fields := [][]byte{
		attr(inAppProductID, derUTF8(p.id)),
		attr(inAppTransactionID, derUTF8(p.tx)),
		attr(inAppOriginalTransactionID, derUTF8(p.tx)),
		attr(inAppPurchaseDate, derIA5("2026-01-01T00:00:00Z")),
	}
	if p.expires != "" {
		fields = append(fields, attr(inAppExpiresDate, derIA5(p.expires)))
	}
	if p.cancelled != "" {
		fields = append(fields, attr(inAppCancellationDate, derIA5(p.cancelled)))
	}
	return attr(receiptAttrInApp, der(0x31, fields...))
}

// receipt wraps attributes in a PKCS#7 SignedData envelope, as the App Store does.
func receipt(attrs ...[]byte) []byte {
	payload := der(0x31, attrs...)
	oidData, _ := asn1.Marshal(asn1.ObjectIdentifier{1, 2, 840, 113549, 1, 7, 1})
	oidSigned, _ := asn1.Marshal(asn1.ObjectIdentifier{1, 2, 840, 113549, 1, 7, 2})
	encap := der(0x30, oidData, der(0xa0, der(0x04, payload)))
	signed := der(0x30, derInt(1), der(0x31), encap, der(0xa0, []byte{0x30, 0x00}), der(0x31))
	return der(0x30, oidSigned, der(0xa0, signed))
}

func TestParseReceipt(t *testing.T) {
	data := receipt(
		attr(2, derUTF8("org.example.app")),
		inApp(testPurchase{id: "monthly", tx: "1", expires: "2027-02-01T00:00:00Z"}),
		inApp(testPurchase{id: "lifetime", tx: "2"}),
	)
	got, err := parseReceipt(data)
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 2 {
		t.Fatalf("got %d purchases, want 2", len(got))
	}
	if got[0].ProductID != "monthly" || got[0].TransactionID != "1" {
		t.Errorf("unexpected first purchase %+v", got[0])
	}
	if got[0].Expires != time.Date(2027, 2, 1, 0, 0, 0, 0, time.UTC) {
		t.Errorf("expires = %v", got[0].Expires)
	}
	if got[1].ProductID != "lifetime" || !got[1].Expires.IsZero() {
		t.Errorf("unexpected second purchase %+v", got[1])
	}
}

func TestParseReceiptLongLength(t *testing.T) {
	long := make([]byte, 300)
	for i := range long {
		long[i] = 'x'
	}
	data := receipt(
		attr(4, der(0x04, long)), // opaque data forces long-form lengths
		inApp(testPurchase{id: "yearly", tx: "9", expires: "2027-01-01T00:00:00Z"}),
	)
	got, err := parseReceipt(data)
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 1 || got[0].ProductID != "yearly" {
		t.Fatalf("got %+v", got)
	}
}

func TestParseReceiptMalformed(t *testing.T) {
	for _, in := range [][]byte{nil, {0x30}, {0x30, 0x05, 0x01}, []byte("not a receipt at all")} {
		if _, err := parseReceipt(in); err == nil {
			t.Errorf("parseReceipt(%x) = nil error, want failure", in)
		}
	}
}

func TestActiveFromReceipt(t *testing.T) {
	now := time.Date(2026, 6, 1, 0, 0, 0, 0, time.UTC)
	purchases := []receiptPurchase{
		// renewed monthly: old period expired, latest still running
		{ProductID: "monthly", Expires: time.Date(2026, 5, 1, 0, 0, 0, 0, time.UTC)},
		{ProductID: "monthly", Expires: time.Date(2026, 7, 1, 0, 0, 0, 0, time.UTC)},
		// lapsed
		{ProductID: "yearly", Expires: time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)},
		// refunded
		{ProductID: "weekly", Expires: time.Date(2026, 6, 8, 0, 0, 0, 0, time.UTC), Cancelled: now},
		// not a subscription
		{ProductID: "lifetime"},
	}
	active := activeFromReceipt(purchases, now)
	if len(active) != 1 {
		t.Fatalf("active = %v, want only monthly", active)
	}
	if exp := active["monthly"]; exp != time.Date(2026, 7, 1, 0, 0, 0, 0, time.UTC) {
		t.Errorf("monthly expires = %v", exp)
	}
}

func TestParseISOPeriod(t *testing.T) {
	cases := map[string]Period{
		"P1M":  {1, Month},
		"P1Y":  {1, Year},
		"P2W":  {2, Week},
		"P7D":  {7, Day},
		"P12M": {12, Month},
		"":     {},
		"1M":   {},
		"PxM":  {},
		"P1Q":  {},
	}
	for in, want := range cases {
		if got := parseISOPeriod(in); got != want {
			t.Errorf("parseISOPeriod(%q) = %v, want %v", in, got, want)
		}
	}
}

func TestPeriodString(t *testing.T) {
	if s := (Period{1, Month}).String(); s != "1 month" {
		t.Error(s)
	}
	if s := (Period{7, Day}).String(); s != "7 days" {
		t.Error(s)
	}
	if s := (Period{}).String(); s != "" {
		t.Error(s)
	}
}

func TestMerge(t *testing.T) {
	exp := time.Date(2027, 1, 1, 0, 0, 0, 0, time.UTC)
	products := []Subscription{{ID: "a", Title: "A"}, {ID: "b", Title: "B"}}
	active := []Subscription{{ID: "b", Active: true, Expires: exp}, {ID: "old", Active: true}}
	got := merge(products, active)
	if len(got) != 3 {
		t.Fatalf("got %d, want 3", len(got))
	}
	if got[0].Active || got[0].Title != "A" {
		t.Errorf("a = %+v", got[0])
	}
	if !got[1].Active || got[1].Expires != exp || got[1].Title != "B" {
		t.Errorf("b = %+v", got[1])
	}
	if got[2].ID != "old" || !got[2].Active {
		t.Errorf("old = %+v", got[2])
	}
}
