#ifndef SUBSCRIPTION_STORE_ANDROID_H
#define SUBSCRIPTION_STORE_ANDROID_H

#include <jni.h>
#include <stdint.h>

/* Google Play Billing backend.
 *
 * Talks to the Play Billing Library (com.android.billingclient) through JNI.
 * The library must be present in the APK; it is resolved through the
 * activity's class loader at runtime. Listener callbacks are received through
 * java.lang.reflect.Proxy instances whose InvocationHandler is the tiny
 * org.apptrix.billing.Helper class, loaded from an embedded dex.
 *
 * Every call is asynchronous: results arrive through goBillingEvent with the
 * goHandle given to Billing_Create. json is a UTF-8 string valid only for
 * the duration of the callback; code is the BillingResponseCode (0 is OK). */

typedef struct BillingInstance BillingInstance;

/* Event kinds passed to goBillingEvent. */
enum {
    BILLING_EV_SETUP        = 1, /* startConnection finished; code says if usable */
    BILLING_EV_DISCONNECTED = 2, /* service went away; library reconnects on demand */
    BILLING_EV_PRODUCTS     = 3, /* json: array of product objects */
    BILLING_EV_PURCHASES    = 4, /* json: array of purchase objects (queryPurchases) */
    BILLING_EV_UPDATED      = 5, /* json: array of purchase objects (purchase flow) */
    BILLING_EV_ACK          = 6, /* acknowledgePurchase finished */
};

/* One-time process-wide initialisation. dex holds the helper class. */
void Billing_Init(JavaVM *vm, JNIEnv *env, jobject activity, const void *dex, int dexLen);

/* Whether the Play Billing Library classes can be loaded. */
int Billing_Available(void);

/* Builds a BillingClient and starts connecting. Reports BILLING_EV_SETUP. */
BillingInstance *Billing_Create(uintptr_t goHandle);

/* Ends the connection. The instance must not be used afterwards; late
   callbacks for it are dropped. */
void Billing_Destroy(BillingInstance *inst);

/* idsJSON is a JSON array of product identifiers. Reports BILLING_EV_PRODUCTS
   with objects: id, title, description, offers: [{basePlan, offerId, token,
   phases: [{price, micros, currency, period, recurrence, cycles}]}]. */
void Billing_QueryProducts(BillingInstance *inst, const char *idsJSON);

/* Reports BILLING_EV_PURCHASES with objects: products: [id], token, state
   (1 purchased, 2 pending), autoRenewing, acknowledged, orderId, time. */
void Billing_QueryPurchases(BillingInstance *inst);

/* Starts the purchase sheet for a product returned by Billing_QueryProducts,
   using the given subscription offer token. The outcome arrives as
   BILLING_EV_UPDATED. Returns 0 if the product details are not cached. */
int Billing_Purchase(BillingInstance *inst, const char *productID, const char *offerToken);

/* Acknowledges a purchase token. Reports BILLING_EV_ACK. */
void Billing_Acknowledge(BillingInstance *inst, const char *token);

/* Exported from Go. */
extern void goBillingEvent(uintptr_t h, int kind, int code, char *msg, char *json);

#endif
