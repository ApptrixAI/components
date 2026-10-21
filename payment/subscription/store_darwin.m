#include "store_darwin.h"

#import <Foundation/Foundation.h>
#import <StoreKit/StoreKit.h>
#import <dlfcn.h>

#include <stdlib.h>
#include <string.h>

/*
 * StoreKit (the original Objective-C API) backend. StoreKit 2 is Swift-only,
 * so product lookup, purchase and restore go through SKProductsRequest and
 * SKPaymentQueue here; subscription status is read from the app receipt by
 * the Go side.
 *
 * StoreKit classes are resolved at runtime (dlopen + NSClassFromString) and
 * the observer declares no protocol conformance, so this file links on iOS
 * device builds where cgo does not always pass -framework flags through.
 */

static void ensureStoreKitLoaded(void) {
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        dlopen("/System/Library/Frameworks/StoreKit.framework/StoreKit", RTLD_LAZY);
    });
}

static char *copyCString(NSString *s) {
    const char *utf8 = s ? [s UTF8String] : NULL;
    return strdup(utf8 ? utf8 : "");
}

/* StoreKit's own descriptions are terse ("An unknown error occurred"), so the
   domain and code are appended, along with the underlying error from the
   store daemon, which is what usually names the cause. */
static NSString *errorText(NSError *err) {
    if (err == nil) return @"";
    NSString *desc = err.localizedDescription;
    if (desc.length == 0) desc = @"request failed";
    NSMutableString *text = [NSMutableString stringWithFormat:@"%@ (%@ %ld)", desc, err.domain, (long)err.code];
    NSError *under = err.userInfo[NSUnderlyingErrorKey];
    for (int depth = 0; [under isKindOfClass:[NSError class]] && depth < 3; depth++) {
        [text appendFormat:@": %@ (%@ %ld)", under.localizedDescription, under.domain, (long)under.code];
        under = under.userInfo[NSUnderlyingErrorKey];
    }
    return text;
}

/* The observer receives payment queue, product request and receipt refresh
   callbacks. Conformance is implied by implementing the selectors. */
@interface ApptrixStoreObserver : NSObject
@property (nonatomic, assign) uintptr_t goHandle;
@property (nonatomic, strong) NSMutableDictionary<NSString *, SKProduct *> *products;
@property (nonatomic, strong) SKProductsRequest *productsRequest;
@property (nonatomic, strong) SKRequest *receiptRequest;
@end

struct StoreInstance {
    ApptrixStoreObserver *observer;
};

@implementation ApptrixStoreObserver

- (instancetype)init {
    self = [super init];
    if (self) {
        _products = [NSMutableDictionary dictionary];
    }
    return self;
}

/* ── Product details ─────────────────────────────────────────────── */

static int periodUnit(SKProductSubscriptionPeriod *p) {
    if (p == nil) return -1;
    return (int)p.unit; /* SKProductPeriodUnit: Day 0, Week 1, Month 2, Year 3 */
}

- (NSDictionary *)describeProduct:(SKProduct *)product {
    NSMutableDictionary *d = [NSMutableDictionary dictionary];
    d[@"id"] = product.productIdentifier ?: @"";
    d[@"title"] = product.localizedTitle ?: @"";
    d[@"description"] = product.localizedDescription ?: @"";
    d[@"price"] = product.price ?: @0;

    NSLocale *locale = product.priceLocale ?: [NSLocale currentLocale];
    NSString *currency = [locale objectForKey:NSLocaleCurrencyCode];
    d[@"currency"] = currency ?: @"";

    NSNumberFormatter *fmt = [[NSNumberFormatter alloc] init];
    fmt.numberStyle = NSNumberFormatterCurrencyStyle;
    fmt.locale = locale;
    d[@"formatted"] = [fmt stringFromNumber:product.price] ?: @"";

    int unit = -1, count = 0;
    if ([product respondsToSelector:@selector(subscriptionPeriod)]) {
        SKProductSubscriptionPeriod *period = product.subscriptionPeriod;
        unit = periodUnit(period);
        count = period ? (int)period.numberOfUnits : 0;
    }
    d[@"periodUnit"] = @(unit);
    d[@"periodCount"] = @(count);

    int trialUnit = -1, trialCount = 0;
    if ([product respondsToSelector:@selector(introductoryPrice)]) {
        SKProductDiscount *intro = product.introductoryPrice;
        if (intro != nil && intro.paymentMode == SKProductDiscountPaymentModeFreeTrial) {
            trialUnit = periodUnit(intro.subscriptionPeriod);
            trialCount = (int)(intro.subscriptionPeriod.numberOfUnits * intro.numberOfPeriods);
        }
    }
    d[@"trialUnit"] = @(trialUnit);
    d[@"trialCount"] = @(trialCount);

    NSString *group = @"";
    if ([product respondsToSelector:@selector(subscriptionGroupIdentifier)]) {
        group = product.subscriptionGroupIdentifier ?: @"";
    }
    d[@"group"] = group;
    return d;
}

- (void)productsRequest:(SKProductsRequest *)request didReceiveResponse:(SKProductsResponse *)response {
    NSMutableArray *list = [NSMutableArray array];
    for (SKProduct *product in response.products) {
        self.products[product.productIdentifier] = product;
        [list addObject:[self describeProduct:product]];
    }
    NSError *jsonErr = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:list options:0 error:&jsonErr];
    if (data == nil) {
        char *err = copyCString(errorText(jsonErr));
        goStoreProducts(self.goHandle, "", err);
        free(err);
        return;
    }
    NSString *json = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    char *cjson = copyCString(json);
    goStoreProducts(self.goHandle, cjson, "");
    free(cjson);
}

/* SKRequestDelegate: shared by the products request and the receipt refresh. */
- (void)request:(SKRequest *)request didFailWithError:(NSError *)error {
    char *err = copyCString(errorText(error));
    if (request == self.productsRequest) {
        self.productsRequest = nil;
        goStoreProducts(self.goHandle, "", err);
    } else if (request == self.receiptRequest) {
        self.receiptRequest = nil;
        goStoreReceiptRefreshed(self.goHandle, err);
    }
    free(err);
}

- (void)requestDidFinish:(SKRequest *)request {
    if (request == self.productsRequest) {
        self.productsRequest = nil; /* response already delivered */
    } else if (request == self.receiptRequest) {
        self.receiptRequest = nil;
        goStoreReceiptRefreshed(self.goHandle, "");
    }
}

/* ── Payment queue ───────────────────────────────────────────────── */

- (void)paymentQueue:(SKPaymentQueue *)queue updatedTransactions:(NSArray<SKPaymentTransaction *> *)transactions {
    for (SKPaymentTransaction *tx in transactions) {
        NSString *productID = tx.payment.productIdentifier ?: @"";
        char *cid = copyCString(productID);
        switch (tx.transactionState) {
        case SKPaymentTransactionStatePurchased:
            [queue finishTransaction:tx];
            goStoreTransaction(self.goHandle, cid, STORE_TX_PURCHASED, "");
            break;
        case SKPaymentTransactionStateRestored:
            [queue finishTransaction:tx];
            goStoreTransaction(self.goHandle, cid, STORE_TX_RESTORED, "");
            break;
        case SKPaymentTransactionStateFailed: {
            [queue finishTransaction:tx];
            NSError *err = tx.error;
            int state = STORE_TX_FAILED;
            if (err != nil && [err.domain isEqualToString:SKErrorDomain] && err.code == SKErrorPaymentCancelled) {
                state = STORE_TX_CANCELLED;
            }
            char *cerr = copyCString(errorText(err));
            goStoreTransaction(self.goHandle, cid, state, cerr);
            free(cerr);
            break;
        }
        case SKPaymentTransactionStateDeferred:
            goStoreTransaction(self.goHandle, cid, STORE_TX_DEFERRED, "");
            break;
        case SKPaymentTransactionStatePurchasing:
        default:
            break;
        }
        free(cid);
    }
}

- (void)paymentQueueRestoreCompletedTransactionsFinished:(SKPaymentQueue *)queue {
    goStoreRestoreFinished(self.goHandle, "");
}

- (void)paymentQueue:(SKPaymentQueue *)queue restoreCompletedTransactionsFailedWithError:(NSError *)error {
    char *err = copyCString(errorText(error));
    goStoreRestoreFinished(self.goHandle, err);
    free(err);
}

/* Let purchases started from the App Store product page continue. */
- (BOOL)paymentQueue:(SKPaymentQueue *)queue shouldAddStorePayment:(SKPayment *)payment forProduct:(SKProduct *)product {
    if (product.productIdentifier != nil) {
        self.products[product.productIdentifier] = product;
    }
    return YES;
}

@end

/* ── C API ───────────────────────────────────────────────────────── */

static SKPaymentQueue *defaultQueue(void) {
    Class queueClass = NSClassFromString(@"SKPaymentQueue");
    if (queueClass == Nil) return nil;
    return [queueClass defaultQueue];
}

StoreInstance *Store_Create(uintptr_t goHandle) {
    ensureStoreKitLoaded();
    SKPaymentQueue *queue = defaultQueue();
    if (queue == nil) return NULL;

    StoreInstance *inst = calloc(1, sizeof *inst);
    if (inst == NULL) return NULL;

    ApptrixStoreObserver *observer = [[ApptrixStoreObserver alloc] init];
    observer.goHandle = goHandle;
    inst->observer = observer;
    [queue addTransactionObserver:(id)observer];
    return inst;
}

void Store_Destroy(StoreInstance *inst) {
    if (inst == NULL) return;
    SKPaymentQueue *queue = defaultQueue();
    if (queue != nil && inst->observer != nil) {
        [queue removeTransactionObserver:(id)inst->observer];
    }
    if (inst->observer.productsRequest != nil) {
        [inst->observer.productsRequest cancel];
    }
    if (inst->observer.receiptRequest != nil) {
        [inst->observer.receiptRequest cancel];
    }
    inst->observer = nil;
    free(inst);
}

int Store_CanMakePayments(void) {
    ensureStoreKitLoaded();
    Class queueClass = NSClassFromString(@"SKPaymentQueue");
    if (queueClass == Nil) return 0;
    return [queueClass canMakePayments] ? 1 : 0;
}

void Store_RequestProducts(StoreInstance *inst, const char *idsJSON) {
    if (inst == NULL) return;
    @autoreleasepool {
        NSData *data = [NSData dataWithBytes:idsJSON length:strlen(idsJSON)];
        id ids = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
        if (![ids isKindOfClass:[NSArray class]]) {
            goStoreProducts(inst->observer.goHandle, "", "invalid product list");
            return;
        }
        Class requestClass = NSClassFromString(@"SKProductsRequest");
        if (requestClass == Nil) {
            goStoreProducts(inst->observer.goHandle, "", "StoreKit is not available");
            return;
        }
        SKProductsRequest *request = [[requestClass alloc] initWithProductIdentifiers:[NSSet setWithArray:ids]];
        request.delegate = (id)inst->observer;
        inst->observer.productsRequest = request;
        [request start];
    }
}

int Store_Purchase(StoreInstance *inst, const char *productID) {
    if (inst == NULL) return 0;
    @autoreleasepool {
        SKProduct *product = inst->observer.products[[NSString stringWithUTF8String:productID]];
        if (product == nil) return 0;
        SKPaymentQueue *queue = defaultQueue();
        Class paymentClass = NSClassFromString(@"SKMutablePayment");
        if (queue == nil || paymentClass == Nil) return 0;
        SKMutablePayment *payment = [paymentClass paymentWithProduct:product];
        [queue addPayment:payment];
        return 1;
    }
}

void Store_Restore(StoreInstance *inst) {
    if (inst == NULL) return;
    SKPaymentQueue *queue = defaultQueue();
    if (queue == nil) {
        goStoreRestoreFinished(inst->observer.goHandle, "StoreKit is not available");
        return;
    }
    [queue restoreCompletedTransactions];
}

void Store_RefreshReceipt(StoreInstance *inst) {
    if (inst == NULL) return;
    @autoreleasepool {
        Class refreshClass = NSClassFromString(@"SKReceiptRefreshRequest");
        if (refreshClass == Nil) {
            goStoreReceiptRefreshed(inst->observer.goHandle, "StoreKit is not available");
            return;
        }
        SKRequest *request = [[refreshClass alloc] initWithReceiptProperties:nil];
        request.delegate = (id)inst->observer;
        inst->observer.receiptRequest = request;
        [request start];
    }
}

char *Store_CopyReceiptPath(void) {
    @autoreleasepool {
        NSURL *url = [[NSBundle mainBundle] appStoreReceiptURL];
        if (url == nil || url.path == nil) return NULL;
        return copyCString(url.path);
    }
}
