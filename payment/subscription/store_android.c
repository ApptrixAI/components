#include "store_android.h"

#include <android/log.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "SubscriptionStore"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#define PKG "com.android.billingclient.api."
#define SIG "Lcom/android/billingclient/api/"

/* ── Process-wide JNI state ────────────────────────────────────────── */

static JavaVM *_jvm;
static jobject _activity;  /* global ref */
static jobject _loader;    /* global ref: the activity's ClassLoader */
static jclass  _helperCls; /* global ref: org.apptrix.billing.Helper */
static int     _available; /* BillingClient resolved through _loader */

/* ── Per-instance state ────────────────────────────────────────────── */

#define MAX_PRODUCTS 64

typedef struct {
    char   *id;
    jobject details; /* global ref to ProductDetails */
} CachedProduct;

/* A Handler is the native context behind one Helper object, either the
   InvocationHandler of a listener proxy or a Runnable carrying a command. */
typedef struct {
    BillingInstance *inst;
    int              kind;    /* BILLING_EV_* this listener reports */
    int              cmd;     /* command type for runnables */
    char            *a, *b;   /* command string arguments */
} Handler;

struct BillingInstance {
    uintptr_t     goHandle;
    jobject       client; /* global ref, NULL until created */
    int           destroyed;
    CachedProduct products[MAX_PRODUCTS];
    int           productCount;
    Handler      *updatedHandler; /* lives as long as the client */
};

/* Instances are never freed: a listener registered with the library may still
   fire after Billing_Destroy, and the handle check below keeps that safe. */

/* ── JNI helpers ──────────────────────────────────────────────────── */

static JNIEnv *getEnv(void) {
    if (!_jvm) return NULL;
    JNIEnv *env = NULL;
    if ((*_jvm)->GetEnv(_jvm, (void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED)
        (*_jvm)->AttachCurrentThread(_jvm, &env, NULL);
    return env;
}

static int checkException(JNIEnv *env) {
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        return 1;
    }
    return 0;
}

/* Clears a pending exception without logging it. */
static int quietException(JNIEnv *env) {
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return 1;
    }
    return 0;
}

/* Loads a class by dotted name through the activity's class loader. Returns
   a local ref or NULL. */
static jclass loadClass(JNIEnv *env, const char *name) {
    if (!_loader) return NULL;
    jclass loaderCls = (*env)->GetObjectClass(env, _loader);
    jmethodID load = (*env)->GetMethodID(env, loaderCls, "loadClass",
                                         "(Ljava/lang/String;)Ljava/lang/Class;");
    (*env)->DeleteLocalRef(env, loaderCls);
    jstring jname = (*env)->NewStringUTF(env, name);
    jclass cls = (jclass)(*env)->CallObjectMethod(env, _loader, load, jname);
    (*env)->DeleteLocalRef(env, jname);
    if (quietException(env)) return NULL;
    return cls;
}

static jobject callObj(JNIEnv *env, jobject obj, const char *name, const char *sig) {
    jclass cls = (*env)->GetObjectClass(env, obj);
    jmethodID m = (*env)->GetMethodID(env, cls, name, sig);
    (*env)->DeleteLocalRef(env, cls);
    if (quietException(env) || !m) return NULL;
    jobject r = (*env)->CallObjectMethod(env, obj, m);
    if (checkException(env)) return NULL;
    return r;
}

static jint callInt(JNIEnv *env, jobject obj, const char *name) {
    jclass cls = (*env)->GetObjectClass(env, obj);
    jmethodID m = (*env)->GetMethodID(env, cls, name, "()I");
    (*env)->DeleteLocalRef(env, cls);
    if (quietException(env) || !m) return 0;
    jint r = (*env)->CallIntMethod(env, obj, m);
    if (checkException(env)) return 0;
    return r;
}

static jlong callLong(JNIEnv *env, jobject obj, const char *name) {
    jclass cls = (*env)->GetObjectClass(env, obj);
    jmethodID m = (*env)->GetMethodID(env, cls, name, "()J");
    (*env)->DeleteLocalRef(env, cls);
    if (quietException(env) || !m) return 0;
    jlong r = (*env)->CallLongMethod(env, obj, m);
    if (checkException(env)) return 0;
    return r;
}

static int callBool(JNIEnv *env, jobject obj, const char *name) {
    jclass cls = (*env)->GetObjectClass(env, obj);
    jmethodID m = (*env)->GetMethodID(env, cls, name, "()Z");
    (*env)->DeleteLocalRef(env, cls);
    if (quietException(env) || !m) return 0;
    jboolean r = (*env)->CallBooleanMethod(env, obj, m);
    if (checkException(env)) return 0;
    return r ? 1 : 0;
}

/* Returns a malloc'd UTF-8 copy of a Java string ("" for null). */
static char *copyString(JNIEnv *env, jstring s) {
    if (!s) return strdup("");
    const char *utf = (*env)->GetStringUTFChars(env, s, NULL);
    char *out = strdup(utf ? utf : "");
    if (utf) (*env)->ReleaseStringUTFChars(env, s, utf);
    return out;
}

static char *callString(JNIEnv *env, jobject obj, const char *name) {
    jstring s = (jstring)callObj(env, obj, name, "()Ljava/lang/String;");
    char *out = copyString(env, s);
    if (s) (*env)->DeleteLocalRef(env, s);
    return out;
}

/* Iterates a java.util.List: returns size and fills get(). */
static jint listSize(JNIEnv *env, jobject list) {
    return list ? callInt(env, list, "size") : 0;
}

static jobject listGet(JNIEnv *env, jobject list, jint i) {
    jclass cls = (*env)->GetObjectClass(env, list);
    jmethodID get = (*env)->GetMethodID(env, cls, "get", "(I)Ljava/lang/Object;");
    (*env)->DeleteLocalRef(env, cls);
    if (quietException(env) || !get) return NULL;
    jobject r = (*env)->CallObjectMethod(env, list, get, i);
    if (checkException(env)) return NULL;
    return r;
}

static jobject newArrayList(JNIEnv *env) {
    jclass cls = (*env)->FindClass(env, "java/util/ArrayList");
    jmethodID init = (*env)->GetMethodID(env, cls, "<init>", "()V");
    jobject list = (*env)->NewObject(env, cls, init);
    (*env)->DeleteLocalRef(env, cls);
    return checkException(env) ? NULL : list;
}

static void listAdd(JNIEnv *env, jobject list, jobject item) {
    jclass cls = (*env)->GetObjectClass(env, list);
    jmethodID add = (*env)->GetMethodID(env, cls, "add", "(Ljava/lang/Object;)Z");
    (*env)->DeleteLocalRef(env, cls);
    (*env)->CallBooleanMethod(env, list, add, item);
    checkException(env);
}

/* Calls a static factory such as Foo.newBuilder(). */
static jobject callStatic(JNIEnv *env, const char *className, const char *name, const char *sig) {
    jclass cls = loadClass(env, className);
    if (!cls) return NULL;
    jmethodID m = (*env)->GetStaticMethodID(env, cls, name, sig);
    jobject r = NULL;
    if (!quietException(env) && m) {
        r = (*env)->CallStaticObjectMethod(env, cls, m);
        if (checkException(env)) r = NULL;
    }
    (*env)->DeleteLocalRef(env, cls);
    return r;
}

/* Calls builder.name(arg) returning the builder (or built object). The
   argument local ref is not released. */
static jobject callWith(JNIEnv *env, jobject obj, const char *name, const char *sig, jobject arg) {
    jclass cls = (*env)->GetObjectClass(env, obj);
    jmethodID m = (*env)->GetMethodID(env, cls, name, sig);
    (*env)->DeleteLocalRef(env, cls);
    if (quietException(env) || !m) return NULL;
    jobject r = (*env)->CallObjectMethod(env, obj, m, arg);
    if (checkException(env)) return NULL;
    return r;
}

/* ── JSON buffer ──────────────────────────────────────────────────── */

typedef struct {
    char  *buf;
    size_t len, cap;
} JSON;

static void jsonRaw(JSON *j, const char *s) {
    size_t n = strlen(s);
    if (j->len + n + 1 > j->cap) {
        size_t cap = j->cap ? j->cap * 2 : 1024;
        while (cap < j->len + n + 1) cap *= 2;
        char *nb = realloc(j->buf, cap);
        if (!nb) return;
        j->buf = nb;
        j->cap = cap;
    }
    memcpy(j->buf + j->len, s, n);
    j->len += n;
    j->buf[j->len] = '\0';
}

static void jsonString(JSON *j, const char *s) {
    jsonRaw(j, "\"");
    char esc[8];
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"':  jsonRaw(j, "\\\""); break;
        case '\\': jsonRaw(j, "\\\\"); break;
        case '\n': jsonRaw(j, "\\n"); break;
        case '\r': jsonRaw(j, "\\r"); break;
        case '\t': jsonRaw(j, "\\t"); break;
        default:
            if (*p < 0x20) {
                snprintf(esc, sizeof esc, "\\u%04x", *p);
                jsonRaw(j, esc);
            } else {
                esc[0] = (char)*p;
                esc[1] = '\0';
                jsonRaw(j, esc);
            }
        }
    }
    jsonRaw(j, "\"");
}

static void jsonKey(JSON *j, const char *key) {
    jsonString(j, key);
    jsonRaw(j, ":");
}

static void jsonInt(JSON *j, long long v) {
    char tmp[32];
    snprintf(tmp, sizeof tmp, "%lld", v);
    jsonRaw(j, tmp);
}

static void jsonJavaString(JSON *j, JNIEnv *env, jobject obj, const char *getter) {
    char *s = callString(env, obj, getter);
    jsonString(j, s);
    free(s);
}

static const char *jsonText(JSON *j) {
    return j->buf ? j->buf : "";
}

/* ── Events to Go ─────────────────────────────────────────────────── */

static void emit(BillingInstance *inst, int kind, int code, const char *msg, const char *json) {
    if (!inst || inst->destroyed) return;
    goBillingEvent(inst->goHandle, kind, code, (char *)(msg ? msg : ""), (char *)(json ? json : ""));
}

/* Reads responseCode and debugMessage from a BillingResult. */
static int billingResult(JNIEnv *env, jobject result, char **msg) {
    *msg = strdup("");
    if (!result) return -1;
    int code = callInt(env, result, "getResponseCode");
    free(*msg);
    *msg = callString(env, result, "getDebugMessage");
    return code;
}

/* ── Product and purchase serialisation ───────────────────────────── */

/* The cache is written on the UI thread and read from Go threads. */
static pthread_mutex_t _cacheMu = PTHREAD_MUTEX_INITIALIZER;

static void cacheProduct(JNIEnv *env, BillingInstance *inst, const char *id, jobject details) {
    pthread_mutex_lock(&_cacheMu);
    for (int i = 0; i < inst->productCount; i++) {
        if (strcmp(inst->products[i].id, id) == 0) {
            (*env)->DeleteGlobalRef(env, inst->products[i].details);
            inst->products[i].details = (*env)->NewGlobalRef(env, details);
            pthread_mutex_unlock(&_cacheMu);
            return;
        }
    }
    if (inst->productCount < MAX_PRODUCTS) {
        inst->products[inst->productCount].id = strdup(id);
        inst->products[inst->productCount].details = (*env)->NewGlobalRef(env, details);
        inst->productCount++;
    }
    pthread_mutex_unlock(&_cacheMu);
}

static jobject cachedProduct(BillingInstance *inst, const char *id) {
    jobject found = NULL;
    pthread_mutex_lock(&_cacheMu);
    for (int i = 0; i < inst->productCount; i++) {
        if (strcmp(inst->products[i].id, id) == 0) {
            found = inst->products[i].details;
            break;
        }
    }
    pthread_mutex_unlock(&_cacheMu);
    return found;
}

static void writePricingPhase(JSON *j, JNIEnv *env, jobject phase) {
    jsonRaw(j, "{");
    jsonKey(j, "price");      jsonJavaString(j, env, phase, "getFormattedPrice");
    jsonRaw(j, ",");
    jsonKey(j, "micros");     jsonInt(j, callLong(env, phase, "getPriceAmountMicros"));
    jsonRaw(j, ",");
    jsonKey(j, "currency");   jsonJavaString(j, env, phase, "getPriceCurrencyCode");
    jsonRaw(j, ",");
    jsonKey(j, "period");     jsonJavaString(j, env, phase, "getBillingPeriod");
    jsonRaw(j, ",");
    jsonKey(j, "recurrence"); jsonInt(j, callInt(env, phase, "getRecurrenceMode"));
    jsonRaw(j, ",");
    jsonKey(j, "cycles");     jsonInt(j, callInt(env, phase, "getBillingCycleCount"));
    jsonRaw(j, "}");
}

static void writeOffer(JSON *j, JNIEnv *env, jobject offer) {
    jsonRaw(j, "{");
    jsonKey(j, "basePlan"); jsonJavaString(j, env, offer, "getBasePlanId");
    jsonRaw(j, ",");
    jsonKey(j, "offerId");  jsonJavaString(j, env, offer, "getOfferId");
    jsonRaw(j, ",");
    jsonKey(j, "token");    jsonJavaString(j, env, offer, "getOfferToken");
    jsonRaw(j, ",");
    jsonKey(j, "phases");   jsonRaw(j, "[");
    jobject phases = callObj(env, offer, "getPricingPhases", "()" SIG "ProductDetails$PricingPhases;");
    if (phases) {
        jobject list = callObj(env, phases, "getPricingPhaseList", "()Ljava/util/List;");
        jint n = listSize(env, list);
        for (jint i = 0; i < n; i++) {
            jobject phase = listGet(env, list, i);
            if (!phase) continue;
            if (i > 0) jsonRaw(j, ",");
            writePricingPhase(j, env, phase);
            (*env)->DeleteLocalRef(env, phase);
        }
        if (list) (*env)->DeleteLocalRef(env, list);
        (*env)->DeleteLocalRef(env, phases);
    }
    jsonRaw(j, "]}");
}

static void writeProduct(JSON *j, JNIEnv *env, BillingInstance *inst, jobject details) {
    char *id = callString(env, details, "getProductId");
    cacheProduct(env, inst, id, details);

    jsonRaw(j, "{");
    jsonKey(j, "id");          jsonString(j, id);
    jsonRaw(j, ",");
    jsonKey(j, "title");       jsonJavaString(j, env, details, "getTitle");
    jsonRaw(j, ",");
    jsonKey(j, "description"); jsonJavaString(j, env, details, "getDescription");
    jsonRaw(j, ",");
    jsonKey(j, "offers");      jsonRaw(j, "[");
    jobject offers = callObj(env, details, "getSubscriptionOfferDetails", "()Ljava/util/List;");
    jint n = listSize(env, offers);
    for (jint i = 0; i < n; i++) {
        jobject offer = listGet(env, offers, i);
        if (!offer) continue;
        if (i > 0) jsonRaw(j, ",");
        writeOffer(j, env, offer);
        (*env)->DeleteLocalRef(env, offer);
    }
    if (offers) (*env)->DeleteLocalRef(env, offers);
    jsonRaw(j, "]}");
    free(id);
}

static void writePurchase(JSON *j, JNIEnv *env, jobject purchase) {
    jsonRaw(j, "{");
    jsonKey(j, "products"); jsonRaw(j, "[");
    jobject products = callObj(env, purchase, "getProducts", "()Ljava/util/List;");
    jint n = listSize(env, products);
    for (jint i = 0; i < n; i++) {
        jstring id = (jstring)listGet(env, products, i);
        if (i > 0) jsonRaw(j, ",");
        char *s = copyString(env, id);
        jsonString(j, s);
        free(s);
        if (id) (*env)->DeleteLocalRef(env, id);
    }
    if (products) (*env)->DeleteLocalRef(env, products);
    jsonRaw(j, "],");
    jsonKey(j, "token");        jsonJavaString(j, env, purchase, "getPurchaseToken");
    jsonRaw(j, ",");
    jsonKey(j, "state");        jsonInt(j, callInt(env, purchase, "getPurchaseState"));
    jsonRaw(j, ",");
    jsonKey(j, "autoRenewing"); jsonRaw(j, callBool(env, purchase, "isAutoRenewing") ? "true" : "false");
    jsonRaw(j, ",");
    jsonKey(j, "acknowledged"); jsonRaw(j, callBool(env, purchase, "isAcknowledged") ? "true" : "false");
    jsonRaw(j, ",");
    jsonKey(j, "orderId");      jsonJavaString(j, env, purchase, "getOrderId");
    jsonRaw(j, ",");
    jsonKey(j, "time");         jsonInt(j, callLong(env, purchase, "getPurchaseTime"));
    jsonRaw(j, "}");
}

static void writePurchaseList(JSON *j, JNIEnv *env, jobject list) {
    jsonRaw(j, "[");
    jint n = listSize(env, list);
    for (jint i = 0; i < n; i++) {
        jobject p = listGet(env, list, i);
        if (!p) continue;
        if (i > 0) jsonRaw(j, ",");
        writePurchase(j, env, p);
        (*env)->DeleteLocalRef(env, p);
    }
    jsonRaw(j, "]");
}

/* ── Listener dispatch (InvocationHandler.invoke) ─────────────────── */

static jobject boxInt(JNIEnv *env, jint v) {
    jclass cls = (*env)->FindClass(env, "java/lang/Integer");
    jmethodID m = (*env)->GetStaticMethodID(env, cls, "valueOf", "(I)Ljava/lang/Integer;");
    jobject r = (*env)->CallStaticObjectMethod(env, cls, m, v);
    (*env)->DeleteLocalRef(env, cls);
    return r;
}

static jobject boxBool(JNIEnv *env, jboolean v) {
    jclass cls = (*env)->FindClass(env, "java/lang/Boolean");
    jmethodID m = (*env)->GetStaticMethodID(env, cls, "valueOf", "(Z)Ljava/lang/Boolean;");
    jobject r = (*env)->CallStaticObjectMethod(env, cls, m, v);
    (*env)->DeleteLocalRef(env, cls);
    return r;
}

static jobject arg(JNIEnv *env, jobjectArray args, jint i) {
    if (!args || (*env)->GetArrayLength(env, args) <= i) return NULL;
    return (*env)->GetObjectArrayElement(env, args, i);
}

static jobject nativeInvoke(JNIEnv *env, jclass cls, jlong ctx, jobject proxy, jobject method, jobjectArray args) {
    (void)cls;
    Handler *h = (Handler *)(intptr_t)ctx;
    char *name = callString(env, method, "getName");
    jobject ret = NULL;

    if (strcmp(name, "hashCode") == 0) {
        ret = boxInt(env, (jint)(intptr_t)h);
    } else if (strcmp(name, "equals") == 0) {
        jobject other = arg(env, args, 0);
        ret = boxBool(env, (*env)->IsSameObject(env, proxy, other));
        if (other) (*env)->DeleteLocalRef(env, other);
    } else if (strcmp(name, "toString") == 0) {
        ret = (*env)->NewStringUTF(env, "org.apptrix.billing.Helper");
    } else if (h && h->inst && !h->inst->destroyed) {
        BillingInstance *inst = h->inst;
        jobject result = arg(env, args, 0);
        char *msg = NULL;
        int code = 0;

        if (strcmp(name, "onBillingServiceDisconnected") == 0) {
            emit(inst, BILLING_EV_DISCONNECTED, -1, "disconnected", "");
        } else if (strcmp(name, "onBillingSetupFinished") == 0) {
            code = billingResult(env, result, &msg);
            emit(inst, BILLING_EV_SETUP, code, msg, "");
        } else if (strcmp(name, "onAcknowledgePurchaseResponse") == 0) {
            code = billingResult(env, result, &msg);
            emit(inst, BILLING_EV_ACK, code, msg, "");
        } else if (strcmp(name, "onProductDetailsResponse") == 0) {
            code = billingResult(env, result, &msg);
            jobject second = arg(env, args, 1);
            jobject list = NULL;
            if (second) {
                /* Library 8 passes QueryProductDetailsResult, 7 and earlier a List. */
                jclass listCls = (*env)->FindClass(env, "java/util/List");
                if ((*env)->IsInstanceOf(env, second, listCls)) {
                    list = (*env)->NewLocalRef(env, second);
                } else {
                    list = callObj(env, second, "getProductDetailsList", "()Ljava/util/List;");
                }
                (*env)->DeleteLocalRef(env, listCls);
            }
            JSON j = {0};
            jsonRaw(&j, "[");
            jint n = listSize(env, list);
            for (jint i = 0; i < n; i++) {
                jobject details = listGet(env, list, i);
                if (!details) continue;
                if (i > 0) jsonRaw(&j, ",");
                writeProduct(&j, env, inst, details);
                (*env)->DeleteLocalRef(env, details);
            }
            jsonRaw(&j, "]");
            emit(inst, BILLING_EV_PRODUCTS, code, msg, jsonText(&j));
            free(j.buf);
            if (list) (*env)->DeleteLocalRef(env, list);
            if (second) (*env)->DeleteLocalRef(env, second);
        } else if (strcmp(name, "onQueryPurchasesResponse") == 0 || strcmp(name, "onPurchasesUpdated") == 0) {
            code = billingResult(env, result, &msg);
            jobject list = arg(env, args, 1);
            JSON j = {0};
            writePurchaseList(&j, env, list);
            int kind = name[2] == 'Q' ? BILLING_EV_PURCHASES : BILLING_EV_UPDATED;
            emit(inst, kind, code, msg, jsonText(&j));
            free(j.buf);
            if (list) (*env)->DeleteLocalRef(env, list);
        } else {
            LOGE("unhandled listener method %s", name);
        }
        free(msg);
        if (result) (*env)->DeleteLocalRef(env, result);
    }

    free(name);
    return ret;
}

/* Creates a Helper wrapping h and a Proxy implementing the named interface. */
static jobject makeProxy(JNIEnv *env, const char *iface, Handler *h) {
    jclass ifaceCls = loadClass(env, iface);
    if (!ifaceCls) {
        LOGE("interface %s not found", iface);
        return NULL;
    }
    jmethodID init = (*env)->GetMethodID(env, _helperCls, "<init>", "(J)V");
    jobject helper = (*env)->NewObject(env, _helperCls, init, (jlong)(intptr_t)h);
    if (checkException(env) || !helper) {
        (*env)->DeleteLocalRef(env, ifaceCls);
        return NULL;
    }

    jclass classCls = (*env)->FindClass(env, "java/lang/Class");
    jobjectArray ifaces = (*env)->NewObjectArray(env, 1, classCls, ifaceCls);
    (*env)->DeleteLocalRef(env, classCls);

    jclass proxyCls = (*env)->FindClass(env, "java/lang/reflect/Proxy");
    jmethodID newProxy = (*env)->GetStaticMethodID(env, proxyCls, "newProxyInstance",
        "(Ljava/lang/ClassLoader;[Ljava/lang/Class;Ljava/lang/reflect/InvocationHandler;)Ljava/lang/Object;");
    jobject proxy = (*env)->CallStaticObjectMethod(env, proxyCls, newProxy, _loader, ifaces, helper);
    if (checkException(env)) proxy = NULL;

    (*env)->DeleteLocalRef(env, proxyCls);
    (*env)->DeleteLocalRef(env, ifaces);
    (*env)->DeleteLocalRef(env, helper);
    (*env)->DeleteLocalRef(env, ifaceCls);
    return proxy;
}

static Handler *newHandler(BillingInstance *inst, int kind) {
    Handler *h = calloc(1, sizeof *h);
    if (h) {
        h->inst = inst;
        h->kind = kind;
    }
    return h;
}

/* ── UI-thread commands ───────────────────────────────────────────── */

enum {
    CMD_CREATE = 1,
    CMD_DESTROY,
    CMD_QUERY_PRODUCTS,
    CMD_QUERY_PURCHASES,
    CMD_PURCHASE,
    CMD_ACKNOWLEDGE,
};

static void uiCreate(JNIEnv *env, BillingInstance *inst) {
    if (inst->client) return;

    jclass clientCls = loadClass(env, PKG "BillingClient");
    if (!clientCls) {
        emit(inst, BILLING_EV_SETUP, -1, "Play Billing Library not found", "");
        return;
    }
    jmethodID newBuilder = (*env)->GetStaticMethodID(env, clientCls, "newBuilder",
        "(Landroid/content/Context;)" SIG "BillingClient$Builder;");
    jobject builder = quietException(env) || !newBuilder ? NULL
            : (*env)->CallStaticObjectMethod(env, clientCls, newBuilder, _activity);
    (*env)->DeleteLocalRef(env, clientCls);
    if (checkException(env) || !builder) {
        emit(inst, BILLING_EV_SETUP, -1, "BillingClient.newBuilder failed", "");
        return;
    }

    inst->updatedHandler = newHandler(inst, BILLING_EV_UPDATED);
    jobject listener = makeProxy(env, PKG "PurchasesUpdatedListener", inst->updatedHandler);
    if (!listener) {
        emit(inst, BILLING_EV_SETUP, -1, "PurchasesUpdatedListener proxy failed", "");
        return;
    }
    jobject b2 = callWith(env, builder, "setListener", "(" SIG "PurchasesUpdatedListener;)" SIG "BillingClient$Builder;", listener);
    (*env)->DeleteLocalRef(env, listener);
    if (b2) (*env)->DeleteLocalRef(env, b2);

    /* Pending purchases: library 7+ takes PendingPurchasesParams, older
       versions a bare call. */
    jobject ppBuilder = callStatic(env, PKG "PendingPurchasesParams", "newBuilder",
        "()" SIG "PendingPurchasesParams$Builder;");
    if (ppBuilder) {
        jobject r = callObj(env, ppBuilder, "enableOneTimeProducts", "()" SIG "PendingPurchasesParams$Builder;");
        if (r) (*env)->DeleteLocalRef(env, r);
        jobject params = callObj(env, ppBuilder, "build", "()" SIG "PendingPurchasesParams;");
        if (params) {
            r = callWith(env, builder, "enablePendingPurchases",
                "(" SIG "PendingPurchasesParams;)" SIG "BillingClient$Builder;", params);
            if (r) (*env)->DeleteLocalRef(env, r);
            (*env)->DeleteLocalRef(env, params);
        }
        (*env)->DeleteLocalRef(env, ppBuilder);
    } else {
        jobject r = callObj(env, builder, "enablePendingPurchases", "()" SIG "BillingClient$Builder;");
        if (r) (*env)->DeleteLocalRef(env, r);
    }

    /* Optional: automatic reconnection (library 7.1+). */
    jobject r = callObj(env, builder, "enableAutoServiceReconnection", "()" SIG "BillingClient$Builder;");
    if (r) (*env)->DeleteLocalRef(env, r);

    jobject client = callObj(env, builder, "build", "()" SIG "BillingClient;");
    (*env)->DeleteLocalRef(env, builder);
    if (!client) {
        emit(inst, BILLING_EV_SETUP, -1, "BillingClient.build failed", "");
        return;
    }
    inst->client = (*env)->NewGlobalRef(env, client);
    (*env)->DeleteLocalRef(env, client);

    Handler *setup = newHandler(inst, BILLING_EV_SETUP);
    jobject stateListener = makeProxy(env, PKG "BillingClientStateListener", setup);
    if (!stateListener) {
        emit(inst, BILLING_EV_SETUP, -1, "BillingClientStateListener proxy failed", "");
        return;
    }
    jclass cls = (*env)->GetObjectClass(env, inst->client);
    jmethodID start = (*env)->GetMethodID(env, cls, "startConnection", "(" SIG "BillingClientStateListener;)V");
    (*env)->DeleteLocalRef(env, cls);
    if (!quietException(env) && start) {
        (*env)->CallVoidMethod(env, inst->client, start, stateListener);
        if (checkException(env)) emit(inst, BILLING_EV_SETUP, -1, "startConnection failed", "");
    }
    (*env)->DeleteLocalRef(env, stateListener);
}

static void uiDestroy(JNIEnv *env, BillingInstance *inst) {
    if (inst->client) {
        jclass cls = (*env)->GetObjectClass(env, inst->client);
        jmethodID end = (*env)->GetMethodID(env, cls, "endConnection", "()V");
        (*env)->DeleteLocalRef(env, cls);
        if (!quietException(env) && end) {
            (*env)->CallVoidMethod(env, inst->client, end);
            checkException(env);
        }
        (*env)->DeleteGlobalRef(env, inst->client);
        inst->client = NULL;
    }
    pthread_mutex_lock(&_cacheMu);
    for (int i = 0; i < inst->productCount; i++) {
        free(inst->products[i].id);
        (*env)->DeleteGlobalRef(env, inst->products[i].details);
    }
    inst->productCount = 0;
    pthread_mutex_unlock(&_cacheMu);
}

/* Splits a JSON array of plain strings; good enough for product IDs. */
static int parseIDs(const char *json, char ***out) {
    int cap = 8, n = 0;
    char **ids = malloc(cap * sizeof *ids);
    const char *p = json;
    while ((p = strchr(p, '"')) != NULL) {
        const char *end = strchr(p + 1, '"');
        if (!end) break;
        if (n == cap) {
            cap *= 2;
            ids = realloc(ids, cap * sizeof *ids);
        }
        ids[n++] = strndup(p + 1, end - p - 1);
        p = end + 1;
    }
    *out = ids;
    return n;
}

static void uiQueryProducts(JNIEnv *env, BillingInstance *inst, const char *idsJSON) {
    if (!inst->client) {
        emit(inst, BILLING_EV_PRODUCTS, -1, "not connected", "[]");
        return;
    }
    char **ids;
    int n = parseIDs(idsJSON, &ids);

    jobject list = newArrayList(env);
    jstring subs = (*env)->NewStringUTF(env, "subs");
    for (int i = 0; i < n; i++) {
        jobject pb = callStatic(env, PKG "QueryProductDetailsParams$Product", "newBuilder",
            "()" SIG "QueryProductDetailsParams$Product$Builder;");
        if (!pb) break;
        jstring jid = (*env)->NewStringUTF(env, ids[i]);
        jobject r = callWith(env, pb, "setProductId", "(Ljava/lang/String;)" SIG "QueryProductDetailsParams$Product$Builder;", jid);
        if (r) (*env)->DeleteLocalRef(env, r);
        r = callWith(env, pb, "setProductType", "(Ljava/lang/String;)" SIG "QueryProductDetailsParams$Product$Builder;", subs);
        if (r) (*env)->DeleteLocalRef(env, r);
        jobject product = callObj(env, pb, "build", "()" SIG "QueryProductDetailsParams$Product;");
        if (product) {
            listAdd(env, list, product);
            (*env)->DeleteLocalRef(env, product);
        }
        (*env)->DeleteLocalRef(env, jid);
        (*env)->DeleteLocalRef(env, pb);
    }
    (*env)->DeleteLocalRef(env, subs);
    for (int i = 0; i < n; i++) free(ids[i]);
    free(ids);

    jobject qb = callStatic(env, PKG "QueryProductDetailsParams", "newBuilder",
        "()" SIG "QueryProductDetailsParams$Builder;");
    jobject params = NULL;
    if (qb) {
        jobject r = callWith(env, qb, "setProductList", "(Ljava/util/List;)" SIG "QueryProductDetailsParams$Builder;", list);
        if (r) (*env)->DeleteLocalRef(env, r);
        params = callObj(env, qb, "build", "()" SIG "QueryProductDetailsParams;");
        (*env)->DeleteLocalRef(env, qb);
    }
    (*env)->DeleteLocalRef(env, list);
    if (!params) {
        emit(inst, BILLING_EV_PRODUCTS, -1, "QueryProductDetailsParams failed", "[]");
        return;
    }

    jobject listener = makeProxy(env, PKG "ProductDetailsResponseListener", newHandler(inst, BILLING_EV_PRODUCTS));
    if (listener) {
        jclass cls = (*env)->GetObjectClass(env, inst->client);
        jmethodID m = (*env)->GetMethodID(env, cls, "queryProductDetailsAsync",
            "(" SIG "QueryProductDetailsParams;" SIG "ProductDetailsResponseListener;)V");
        (*env)->DeleteLocalRef(env, cls);
        if (!quietException(env) && m) {
            (*env)->CallVoidMethod(env, inst->client, m, params, listener);
            if (checkException(env)) emit(inst, BILLING_EV_PRODUCTS, -1, "queryProductDetailsAsync failed", "[]");
        }
        (*env)->DeleteLocalRef(env, listener);
    } else {
        emit(inst, BILLING_EV_PRODUCTS, -1, "ProductDetailsResponseListener proxy failed", "[]");
    }
    (*env)->DeleteLocalRef(env, params);
}

static void uiQueryPurchases(JNIEnv *env, BillingInstance *inst) {
    if (!inst->client) {
        emit(inst, BILLING_EV_PURCHASES, -1, "not connected", "[]");
        return;
    }
    jobject qb = callStatic(env, PKG "QueryPurchasesParams", "newBuilder", "()" SIG "QueryPurchasesParams$Builder;");
    jobject params = NULL;
    if (qb) {
        jstring subs = (*env)->NewStringUTF(env, "subs");
        jobject r = callWith(env, qb, "setProductType", "(Ljava/lang/String;)" SIG "QueryPurchasesParams$Builder;", subs);
        if (r) (*env)->DeleteLocalRef(env, r);
        (*env)->DeleteLocalRef(env, subs);
        params = callObj(env, qb, "build", "()" SIG "QueryPurchasesParams;");
        (*env)->DeleteLocalRef(env, qb);
    }
    if (!params) {
        emit(inst, BILLING_EV_PURCHASES, -1, "QueryPurchasesParams failed", "[]");
        return;
    }
    jobject listener = makeProxy(env, PKG "PurchasesResponseListener", newHandler(inst, BILLING_EV_PURCHASES));
    if (listener) {
        jclass cls = (*env)->GetObjectClass(env, inst->client);
        jmethodID m = (*env)->GetMethodID(env, cls, "queryPurchasesAsync",
            "(" SIG "QueryPurchasesParams;" SIG "PurchasesResponseListener;)V");
        (*env)->DeleteLocalRef(env, cls);
        if (!quietException(env) && m) {
            (*env)->CallVoidMethod(env, inst->client, m, params, listener);
            if (checkException(env)) emit(inst, BILLING_EV_PURCHASES, -1, "queryPurchasesAsync failed", "[]");
        }
        (*env)->DeleteLocalRef(env, listener);
    } else {
        emit(inst, BILLING_EV_PURCHASES, -1, "PurchasesResponseListener proxy failed", "[]");
    }
    (*env)->DeleteLocalRef(env, params);
}

static void uiPurchase(JNIEnv *env, BillingInstance *inst, const char *id, const char *token) {
    jobject details = cachedProduct(inst, id);
    if (!inst->client || !details) {
        emit(inst, BILLING_EV_UPDATED, -1, "product not loaded", "[]");
        return;
    }
    jobject pb = callStatic(env, PKG "BillingFlowParams$ProductDetailsParams", "newBuilder",
        "()" SIG "BillingFlowParams$ProductDetailsParams$Builder;");
    if (!pb) {
        emit(inst, BILLING_EV_UPDATED, -1, "ProductDetailsParams failed", "[]");
        return;
    }
    jobject r = callWith(env, pb, "setProductDetails", "(" SIG "ProductDetails;)" SIG "BillingFlowParams$ProductDetailsParams$Builder;", details);
    if (r) (*env)->DeleteLocalRef(env, r);
    if (token && *token) {
        jstring jtoken = (*env)->NewStringUTF(env, token);
        r = callWith(env, pb, "setOfferToken", "(Ljava/lang/String;)" SIG "BillingFlowParams$ProductDetailsParams$Builder;", jtoken);
        if (r) (*env)->DeleteLocalRef(env, r);
        (*env)->DeleteLocalRef(env, jtoken);
    }
    jobject pdp = callObj(env, pb, "build", "()" SIG "BillingFlowParams$ProductDetailsParams;");
    (*env)->DeleteLocalRef(env, pb);
    if (!pdp) {
        emit(inst, BILLING_EV_UPDATED, -1, "ProductDetailsParams.build failed", "[]");
        return;
    }
    jobject list = newArrayList(env);
    listAdd(env, list, pdp);
    (*env)->DeleteLocalRef(env, pdp);

    jobject fb = callStatic(env, PKG "BillingFlowParams", "newBuilder", "()" SIG "BillingFlowParams$Builder;");
    jobject params = NULL;
    if (fb) {
        r = callWith(env, fb, "setProductDetailsParamsList", "(Ljava/util/List;)" SIG "BillingFlowParams$Builder;", list);
        if (r) (*env)->DeleteLocalRef(env, r);
        params = callObj(env, fb, "build", "()" SIG "BillingFlowParams;");
        (*env)->DeleteLocalRef(env, fb);
    }
    (*env)->DeleteLocalRef(env, list);
    if (!params) {
        emit(inst, BILLING_EV_UPDATED, -1, "BillingFlowParams failed", "[]");
        return;
    }

    jclass cls = (*env)->GetObjectClass(env, inst->client);
    jmethodID launch = (*env)->GetMethodID(env, cls, "launchBillingFlow",
        "(Landroid/app/Activity;" SIG "BillingFlowParams;)" SIG "BillingResult;");
    (*env)->DeleteLocalRef(env, cls);
    if (quietException(env) || !launch) {
        emit(inst, BILLING_EV_UPDATED, -1, "launchBillingFlow missing", "[]");
    } else {
        jobject result = (*env)->CallObjectMethod(env, inst->client, launch, _activity, params);
        if (checkException(env)) {
            emit(inst, BILLING_EV_UPDATED, -1, "launchBillingFlow threw", "[]");
        } else {
            char *msg = NULL;
            int code = billingResult(env, result, &msg);
            /* OK means the sheet is showing; the outcome comes via
               onPurchasesUpdated. Anything else ends the flow now. */
            if (code != 0) emit(inst, BILLING_EV_UPDATED, code, msg, "[]");
            free(msg);
            if (result) (*env)->DeleteLocalRef(env, result);
        }
    }
    (*env)->DeleteLocalRef(env, params);
}

static void uiAcknowledge(JNIEnv *env, BillingInstance *inst, const char *token) {
    if (!inst->client) {
        emit(inst, BILLING_EV_ACK, -1, "not connected", "");
        return;
    }
    jobject ab = callStatic(env, PKG "AcknowledgePurchaseParams", "newBuilder", "()" SIG "AcknowledgePurchaseParams$Builder;");
    jobject params = NULL;
    if (ab) {
        jstring jtoken = (*env)->NewStringUTF(env, token);
        jobject r = callWith(env, ab, "setPurchaseToken", "(Ljava/lang/String;)" SIG "AcknowledgePurchaseParams$Builder;", jtoken);
        if (r) (*env)->DeleteLocalRef(env, r);
        (*env)->DeleteLocalRef(env, jtoken);
        params = callObj(env, ab, "build", "()" SIG "AcknowledgePurchaseParams;");
        (*env)->DeleteLocalRef(env, ab);
    }
    if (!params) {
        emit(inst, BILLING_EV_ACK, -1, "AcknowledgePurchaseParams failed", "");
        return;
    }
    jobject listener = makeProxy(env, PKG "AcknowledgePurchaseResponseListener", newHandler(inst, BILLING_EV_ACK));
    if (listener) {
        jclass cls = (*env)->GetObjectClass(env, inst->client);
        jmethodID m = (*env)->GetMethodID(env, cls, "acknowledgePurchase",
            "(" SIG "AcknowledgePurchaseParams;" SIG "AcknowledgePurchaseResponseListener;)V");
        (*env)->DeleteLocalRef(env, cls);
        if (!quietException(env) && m) {
            (*env)->CallVoidMethod(env, inst->client, m, params, listener);
            if (checkException(env)) emit(inst, BILLING_EV_ACK, -1, "acknowledgePurchase failed", "");
        }
        (*env)->DeleteLocalRef(env, listener);
    } else {
        emit(inst, BILLING_EV_ACK, -1, "AcknowledgePurchaseResponseListener proxy failed", "");
    }
    (*env)->DeleteLocalRef(env, params);
}

/* Runnable.run on the UI thread: executes and frees the command. */
static void nativeRun(JNIEnv *env, jclass cls, jlong ctx) {
    (void)cls;
    Handler *h = (Handler *)(intptr_t)ctx;
    if (!h) return;
    BillingInstance *inst = h->inst;
    if (inst && (!inst->destroyed || h->cmd == CMD_DESTROY)) {
        switch (h->cmd) {
        case CMD_CREATE:          uiCreate(env, inst); break;
        case CMD_DESTROY:         uiDestroy(env, inst); break;
        case CMD_QUERY_PRODUCTS:  uiQueryProducts(env, inst, h->a); break;
        case CMD_QUERY_PURCHASES: uiQueryPurchases(env, inst); break;
        case CMD_PURCHASE:        uiPurchase(env, inst, h->a, h->b); break;
        case CMD_ACKNOWLEDGE:     uiAcknowledge(env, inst, h->a); break;
        }
    }
    free(h->a);
    free(h->b);
    free(h);
}

/* Posts a command to the UI thread via a Helper runnable. */
static void post(BillingInstance *inst, int cmd, const char *a, const char *b) {
    JNIEnv *env = getEnv();
    if (!env || !_helperCls || !_activity) return;

    Handler *h = newHandler(inst, 0);
    if (!h) return;
    h->cmd = cmd;
    h->a = a ? strdup(a) : NULL;
    h->b = b ? strdup(b) : NULL;

    jmethodID init = (*env)->GetMethodID(env, _helperCls, "<init>", "(J)V");
    jobject runnable = (*env)->NewObject(env, _helperCls, init, (jlong)(intptr_t)h);
    if (checkException(env) || !runnable) {
        free(h->a); free(h->b); free(h);
        return;
    }
    jclass actCls = (*env)->GetObjectClass(env, _activity);
    jmethodID run = (*env)->GetMethodID(env, actCls, "runOnUiThread", "(Ljava/lang/Runnable;)V");
    (*env)->CallVoidMethod(env, _activity, run, runnable);
    checkException(env);
    (*env)->DeleteLocalRef(env, actCls);
    (*env)->DeleteLocalRef(env, runnable);
}

/* ── Helper class loading ─────────────────────────────────────────── */

static int loadHelperClass(JNIEnv *env, const void *dex, int dexLen) {
    jbyteArray dexBytes = (*env)->NewByteArray(env, dexLen);
    (*env)->SetByteArrayRegion(env, dexBytes, 0, dexLen, (const jbyte *)dex);

    jclass bbCls = (*env)->FindClass(env, "java/nio/ByteBuffer");
    jmethodID wrap = (*env)->GetStaticMethodID(env, bbCls, "wrap", "([B)Ljava/nio/ByteBuffer;");
    jobject bb = (*env)->CallStaticObjectMethod(env, bbCls, wrap, dexBytes);
    (*env)->DeleteLocalRef(env, bbCls);
    (*env)->DeleteLocalRef(env, dexBytes);
    if (checkException(env) || !bb) return 0;

    jclass dexCls = (*env)->FindClass(env, "dalvik/system/InMemoryDexClassLoader");
    if (checkException(env) || !dexCls) {
        (*env)->DeleteLocalRef(env, bb);
        return 0;
    }
    jmethodID dexInit = (*env)->GetMethodID(env, dexCls, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V");
    jobject dexLoader = (*env)->NewObject(env, dexCls, dexInit, bb, _loader);
    (*env)->DeleteLocalRef(env, bb);
    if (checkException(env) || !dexLoader) {
        (*env)->DeleteLocalRef(env, dexCls);
        return 0;
    }
    jmethodID load = (*env)->GetMethodID(env, dexCls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
    jstring name = (*env)->NewStringUTF(env, "org.apptrix.billing.Helper");
    jclass local = (jclass)(*env)->CallObjectMethod(env, dexLoader, load, name);
    (*env)->DeleteLocalRef(env, name);
    (*env)->DeleteLocalRef(env, dexLoader);
    (*env)->DeleteLocalRef(env, dexCls);
    if (checkException(env) || !local) {
        LOGE("failed to load helper class");
        return 0;
    }
    _helperCls = (jclass)(*env)->NewGlobalRef(env, local);
    (*env)->DeleteLocalRef(env, local);

    JNINativeMethod methods[] = {
        { "invoke0", "(JLjava/lang/Object;Ljava/lang/reflect/Method;[Ljava/lang/Object;)Ljava/lang/Object;", (void *)nativeInvoke },
        { "run0", "(J)V", (void *)nativeRun },
    };
    if ((*env)->RegisterNatives(env, _helperCls, methods, 2) != 0) {
        LOGE("RegisterNatives failed");
        checkException(env);
        (*env)->DeleteGlobalRef(env, _helperCls);
        _helperCls = NULL;
        return 0;
    }
    return 1;
}

/* ── Public API ────────────────────────────────────────────────────── */

void Billing_Init(JavaVM *vm, JNIEnv *env, jobject activity, const void *dex, int dexLen) {
    if (_jvm) return;
    if (!vm || !env || !activity) return;

    _jvm = vm;
    _activity = (*env)->NewGlobalRef(env, activity);

    jclass actCls = (*env)->GetObjectClass(env, activity);
    jmethodID getCL = (*env)->GetMethodID(env, actCls, "getClassLoader", "()Ljava/lang/ClassLoader;");
    jobject loader = (*env)->CallObjectMethod(env, activity, getCL);
    (*env)->DeleteLocalRef(env, actCls);
    if (checkException(env) || !loader) return;
    _loader = (*env)->NewGlobalRef(env, loader);
    (*env)->DeleteLocalRef(env, loader);

    if (!loadHelperClass(env, dex, dexLen)) {
        LOGE("Billing_Init: helper class unavailable");
        return;
    }

    jclass client = loadClass(env, PKG "BillingClient");
    if (client) {
        _available = 1;
        (*env)->DeleteLocalRef(env, client);
    } else {
        LOGE("Billing_Init: " PKG "BillingClient not found in the APK");
    }
}

int Billing_Available(void) {
    return _available && _helperCls != NULL;
}

BillingInstance *Billing_Create(uintptr_t goHandle) {
    if (!Billing_Available()) return NULL;
    BillingInstance *inst = calloc(1, sizeof *inst);
    if (!inst) return NULL;
    inst->goHandle = goHandle;
    post(inst, CMD_CREATE, NULL, NULL);
    return inst;
}

void Billing_Destroy(BillingInstance *inst) {
    if (!inst || inst->destroyed) return;
    inst->destroyed = 1;
    post(inst, CMD_DESTROY, NULL, NULL);
}

void Billing_QueryProducts(BillingInstance *inst, const char *idsJSON) {
    if (!inst || inst->destroyed) return;
    post(inst, CMD_QUERY_PRODUCTS, idsJSON, NULL);
}

void Billing_QueryPurchases(BillingInstance *inst) {
    if (!inst || inst->destroyed) return;
    post(inst, CMD_QUERY_PURCHASES, NULL, NULL);
}

int Billing_Purchase(BillingInstance *inst, const char *productID, const char *offerToken) {
    if (!inst || inst->destroyed) return 0;
    if (!cachedProduct(inst, productID)) return 0;
    post(inst, CMD_PURCHASE, productID, offerToken);
    return 1;
}

void Billing_Acknowledge(BillingInstance *inst, const char *token) {
    if (!inst || inst->destroyed) return;
    post(inst, CMD_ACKNOWLEDGE, token, NULL);
}
