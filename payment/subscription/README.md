# Subscriptions

Auto-renewing subscriptions for Fyne apps, backed by the App Store on iOS and
macOS and by Google Play on Android. The package gives you a `Store` to query
and purchase with, and a ready-made dialog that lists the app's subscriptions,
lets the user subscribe and restores earlier purchases.

![](../../img/subscription.png)

## Usage

Create a store with the product identifiers you configured in App Store
Connect or the Play Console. Neither store can enumerate an app's products, so
the IDs have to come from the app.

```go
store, err := subscription.New(app, "org.example.app.monthly", "org.example.app.yearly")
if err != nil {
	// subscription.ErrUnsupported on desktop Linux/Windows, or the store
	// could not be reached
}
defer store.Close()
```

Show the management dialog:

```go
subscription.ShowDialog(store, termsURL, privacyURL, win)
```

The two links are the terms of use (EULA) the subscriptions are sold under and
your privacy policy. Apple requires working links to both wherever an app
offers a subscription (App Review guideline 3.1.2) and rejects a build without
them, so they are shown at the foot of the dialog beside the store's management
link. Pass nil for either to leave it out. The same links also have to be in
the App Store listing: the privacy policy in its URL field, and the standard
EULA's link pasted into the description.

Or query the store yourself, from a goroutine since the calls block while the
store answers:

```go
active, err := store.Active()      // what the user currently holds
all, err := store.List()           // every configured product, with status
err = store.Purchase("org.example.app.monthly")
err = store.Restore()
store.SetOnChanged(func() { /* entitlements changed: renewal, purchase, refund */ })
```

`NewDialog` returns the dialog unshown for apps that want to resize it or hook
`SetOnClosed`, and `NewManager` returns the same UI as a widget to embed in
your own layout.

## Example

```
cd cmd/subscription_example
go run .
```

On a desktop the example uses a demo store so the UI can be tried without a
store account. Package it for iOS, macOS or Android with `fyne package` to run
against the real store (see the platform notes).

## Platform notes

### iOS and macOS

Uses the original StoreKit API (`SKProductsRequest`, `SKPaymentQueue`), which
is the Objective-C surface available to cgo; StoreKit 2 is Swift-only. Apple
marks it deprecated from iOS 18 / macOS 15 but it continues to work.

Subscription status comes from the app receipt, parsed locally without
signature verification. That is fine for deciding what to show in the UI; if
entitlements matter, verify receipts or App Store Server Notifications on your
own server. `Expires` is filled in from the receipt.

The receipt only exists once the app has been bought or run through the App
Store or TestFlight, or after a purchase or restore in the sandbox. `Active`
returns nothing until then. Test with a sandbox Apple ID; on macOS the app must
be signed and provisioned for the App Store for StoreKit to respond.

If the dialog reports "An unknown error occurred (SKErrorDomain 0)" the
request reached Apple and was refused, which is App Store Connect rather than
the app. Check, in this order:

- the **Paid Apps agreement** is accepted under Agreements, Tax and Banking,
  which blocks every product request until it is;
- the app record exists in App Store Connect with the same bundle ID, and the
  subscription has been created under it with complete metadata (a status of
  "Ready to Submit" or better) and given time to propagate, which can be hours;
- a Development or App Store provisioning profile signs the build. A Mac build
  outside the App Store, or an ad hoc signed one, is refused;
- on the simulator, a StoreKit configuration file is selected in the scheme, as
  there is no sandbox there.

The underlying error appended to the message, from the store daemon, usually
names which of these it is.

### Android

Uses the Play Billing Library, which must be present in the APK. `fyne package`
does not bundle Java libraries, so until it can, add the library and its
dependencies to the APK yourself. One way that works: resolve
`com.android.billingclient:billing` and its runtime dependencies with Gradle
(no Android plugin is needed, just a configuration asking for the
`java-runtime` usage), dex every AAR's `classes.jar` with d8, and add the
result to the packaged APK as a further `classesN.dex` before re-signing it.
The library's manifest entries then go in your `AndroidManifest.xml` by hand:
the `ProxyBillingActivity` and `ProxyBillingActivityV2` activities, the
`com.google.android.play.billingclient.version` meta-data (the Play Console
checks for these), the `com.android.vending.BILLING` permission and the
`<queries>` intents for the Play Store's billing service. The library's
minimum SDK (23 for version 8) applies to the app. `New` reports an error when
the library is missing; a device without Google Play, such as an emulator
without the Play Store, reports "Billing unavailable" from `List` and `Active`
instead.

The package calls the library over JNI, so no Java code of yours is needed. It
works with library versions 6 to 8: it handles both the older `List` and the
newer `QueryProductDetailsResult` product response.

Google Play keeps purchases with the account, so `Restore` simply re-queries
them. Purchases are acknowledged automatically; Play refunds purchases that
are not acknowledged within three days. The library does not report expiry
dates to apps, so `Expires` is zero on Android. A product with several base
plans is shown once, using its first base plan, preferring an offer with a
free trial.

### Other platforms

`New` returns `ErrUnsupported`. The UI can still be exercised with your own
`Store` implementation, as the example does.
