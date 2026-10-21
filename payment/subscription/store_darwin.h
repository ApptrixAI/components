#ifndef SUBSCRIPTION_STORE_DARWIN_H
#define SUBSCRIPTION_STORE_DARWIN_H

#include <stdint.h>

/* StoreKit backend shared by macOS and iOS.
 *
 * All calls are asynchronous: results arrive through the goStore* callbacks
 * exported from store_darwin.go, which carry the goHandle given to
 * Store_Create. Strings handed to the callbacks are UTF-8 and only valid for
 * the duration of the call; an empty error string means success. */

typedef struct StoreInstance StoreInstance;

/* Transaction states reported by goStoreTransaction. */
enum {
    STORE_TX_PURCHASED = 1, /* paid, or already owned */
    STORE_TX_FAILED    = 2,
    STORE_TX_CANCELLED = 3,
    STORE_TX_DEFERRED  = 4, /* awaiting approval (Ask to Buy) */
    STORE_TX_RESTORED  = 5,
};

/* Creates the payment queue observer. Returns NULL if StoreKit is missing. */
StoreInstance *Store_Create(uintptr_t goHandle);
void Store_Destroy(StoreInstance *inst);

/* Whether the device/user is allowed to make payments at all. */
int Store_CanMakePayments(void);

/* Looks up product details; ids is a JSON array of product identifier
   strings. Replies via goStoreProducts with a JSON array of objects:
   id, title, description, price (number), currency, formatted,
   periodUnit (0 day, 1 week, 2 month, 3 year, -1 none), periodCount,
   trialUnit, trialCount, group. */
void Store_RequestProducts(StoreInstance *inst, const char *idsJSON);

/* Starts the purchase sheet for a product previously returned by
   Store_RequestProducts. Returns 0 if the product is not known yet. The
   outcome arrives via goStoreTransaction. */
int Store_Purchase(StoreInstance *inst, const char *productID);

/* Replays completed transactions for the signed-in store account. Completion
   arrives via goStoreRestoreFinished. */
void Store_Restore(StoreInstance *inst);

/* Asks the store to (re)install the app receipt. Completion arrives via
   goStoreReceiptRefreshed. */
void Store_RefreshReceipt(StoreInstance *inst);

/* Path of the app receipt file, or NULL if the bundle has no receipt URL.
   The caller frees the result. The file may not exist yet. */
char *Store_CopyReceiptPath(void);

/* Exported from Go. */
extern void goStoreProducts(uintptr_t h, char *json, char *err);
extern void goStoreTransaction(uintptr_t h, char *productID, int state, char *err);
extern void goStoreRestoreFinished(uintptr_t h, char *err);
extern void goStoreReceiptRefreshed(uintptr_t h, char *err);

#endif
