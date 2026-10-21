package subscription

import (
	"encoding/asn1"
	"errors"
	"math/big"
	"time"
)

// Apple's App Store receipt is a PKCS#7 signed blob whose payload is a DER
// SET of attributes. In-app purchases (attribute type 17) nest another such
// SET. The attribute numbers below are from Apple's "Receipt Fields" docs.
const (
	receiptAttrInApp = 17

	inAppProductID             = 1702
	inAppTransactionID         = 1703
	inAppPurchaseDate          = 1704
	inAppOriginalTransactionID = 1705
	inAppExpiresDate           = 1708
	inAppCancellationDate      = 1712
)

// receiptPurchase is one in-app purchase record from the receipt.
type receiptPurchase struct {
	ProductID             string
	TransactionID         string
	OriginalTransactionID string
	Purchased             time.Time
	Expires               time.Time // zero for non-subscription products
	Cancelled             time.Time // zero unless refunded or cancelled by Apple
}

var errReceiptFormat = errors.New("subscription: malformed App Store receipt")

// parseReceipt extracts the in-app purchase records from a PKCS#7 App Store
// receipt. It does not verify the signature; use it for local status checks
// and validate server-side where that matters.
func parseReceipt(der []byte) ([]receiptPurchase, error) {
	payload, err := receiptPayload(der)
	if err != nil {
		return nil, err
	}
	attrs, err := parseAttributes(payload)
	if err != nil {
		return nil, err
	}
	var out []receiptPurchase
	for _, a := range attrs {
		if a.typ != receiptAttrInApp {
			continue
		}
		fields, err := parseAttributes(a.value)
		if err != nil {
			return nil, err
		}
		var p receiptPurchase
		for _, f := range fields {
			switch f.typ {
			case inAppProductID:
				p.ProductID = innerString(f.value)
			case inAppTransactionID:
				p.TransactionID = innerString(f.value)
			case inAppOriginalTransactionID:
				p.OriginalTransactionID = innerString(f.value)
			case inAppPurchaseDate:
				p.Purchased = innerTime(f.value)
			case inAppExpiresDate:
				p.Expires = innerTime(f.value)
			case inAppCancellationDate:
				p.Cancelled = innerTime(f.value)
			}
		}
		out = append(out, p)
	}
	return out, nil
}

// activeFromReceipt reduces purchase records to the set of subscriptions that
// are in force at the given time, keyed by product ID with their expiry.
func activeFromReceipt(purchases []receiptPurchase, now time.Time) map[string]time.Time {
	latest := map[string]receiptPurchase{}
	for _, p := range purchases {
		if p.Expires.IsZero() {
			continue // not a subscription
		}
		if cur, ok := latest[p.ProductID]; !ok || p.Expires.After(cur.Expires) {
			latest[p.ProductID] = p
		}
	}
	active := map[string]time.Time{}
	for id, p := range latest {
		if !p.Cancelled.IsZero() || !p.Expires.After(now) {
			continue
		}
		active[id] = p.Expires
	}
	return active
}

// tlv is one DER element.
type tlv struct {
	class       int
	tag         int
	constructed bool
	content     []byte
}

// readTLV decodes the DER element at the front of b and returns it with the
// remaining bytes.
func readTLV(b []byte) (tlv, []byte, error) {
	if len(b) < 2 {
		return tlv{}, nil, errReceiptFormat
	}
	t := tlv{class: int(b[0] >> 6), constructed: b[0]&0x20 != 0, tag: int(b[0] & 0x1f)}
	i := 1
	if t.tag == 0x1f { // high tag number form
		t.tag = 0
		for {
			if i >= len(b) {
				return tlv{}, nil, errReceiptFormat
			}
			t.tag = t.tag<<7 | int(b[i]&0x7f)
			i++
			if b[i-1]&0x80 == 0 {
				break
			}
		}
	}
	if i >= len(b) {
		return tlv{}, nil, errReceiptFormat
	}
	length := int(b[i])
	i++
	if length&0x80 != 0 {
		n := length & 0x7f
		if n == 0 || n > 4 || i+n > len(b) {
			return tlv{}, nil, errReceiptFormat
		}
		length = 0
		for j := range n {
			length = length<<8 | int(b[i+j])
		}
		i += n
	}
	if length < 0 || i+length > len(b) {
		return tlv{}, nil, errReceiptFormat
	}
	t.content = b[i : i+length]
	return t, b[i+length:], nil
}

// children splits a constructed element's content into its elements.
func children(content []byte) ([]tlv, error) {
	var out []tlv
	for len(content) > 0 {
		t, rest, err := readTLV(content)
		if err != nil {
			return nil, err
		}
		out = append(out, t)
		content = rest
	}
	return out, nil
}

// receiptPayload digs the signed payload out of the PKCS#7 envelope:
//
//	ContentInfo ::= SEQUENCE { contentType OID, content [0] EXPLICIT SignedData }
//	SignedData  ::= SEQUENCE { version, digestAlgorithms, encapContentInfo, ... }
//	EncapContentInfo ::= SEQUENCE { eContentType OID, eContent [0] EXPLICIT OCTET STRING }
func receiptPayload(der []byte) ([]byte, error) {
	outer, _, err := readTLV(der)
	if err != nil || outer.tag != asn1.TagSequence {
		return nil, errReceiptFormat
	}
	parts, err := children(outer.content)
	if err != nil || len(parts) < 2 || parts[1].class != asn1.ClassContextSpecific {
		return nil, errReceiptFormat
	}
	signed, _, err := readTLV(parts[1].content)
	if err != nil || signed.tag != asn1.TagSequence {
		return nil, errReceiptFormat
	}
	sparts, err := children(signed.content)
	if err != nil || len(sparts) < 3 || sparts[2].tag != asn1.TagSequence {
		return nil, errReceiptFormat
	}
	eparts, err := children(sparts[2].content)
	if err != nil || len(eparts) < 2 || eparts[1].class != asn1.ClassContextSpecific {
		return nil, errReceiptFormat
	}
	octets, _, err := readTLV(eparts[1].content)
	if err != nil || octets.tag != asn1.TagOctetString {
		return nil, errReceiptFormat
	}
	return octets.content, nil
}

type receiptAttr struct {
	typ   int
	value []byte
}

// parseAttributes reads a SET OF SEQUENCE { type INTEGER, version INTEGER,
// value OCTET STRING }.
func parseAttributes(set []byte) ([]receiptAttr, error) {
	outer, _, err := readTLV(set)
	if err != nil || outer.tag != asn1.TagSet {
		return nil, errReceiptFormat
	}
	items, err := children(outer.content)
	if err != nil {
		return nil, err
	}
	out := make([]receiptAttr, 0, len(items))
	for _, item := range items {
		if item.tag != asn1.TagSequence {
			return nil, errReceiptFormat
		}
		fields, err := children(item.content)
		if err != nil || len(fields) < 3 || fields[0].tag != asn1.TagInteger || fields[2].tag != asn1.TagOctetString {
			return nil, errReceiptFormat
		}
		typ := new(big.Int).SetBytes(fields[0].content)
		if !typ.IsInt64() {
			return nil, errReceiptFormat
		}
		out = append(out, receiptAttr{typ: int(typ.Int64()), value: fields[2].content})
	}
	return out, nil
}

// innerString returns the text of a DER string element held in an attribute
// value, or "" if it is not one.
func innerString(value []byte) string {
	t, _, err := readTLV(value)
	if err != nil {
		return ""
	}
	switch t.tag {
	case asn1.TagUTF8String, asn1.TagIA5String, asn1.TagPrintableString:
		return string(t.content)
	}
	return ""
}

// innerTime parses an RFC 3339 date held as an IA5String attribute value.
func innerTime(value []byte) time.Time {
	s := innerString(value)
	if s == "" {
		return time.Time{}
	}
	t, err := time.Parse(time.RFC3339, s)
	if err != nil {
		return time.Time{}
	}
	return t
}
