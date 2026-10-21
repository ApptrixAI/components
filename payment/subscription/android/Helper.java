package org.apptrix.billing;

import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;

/**
 * Bridges Play Billing Library listener callbacks and UI-thread work into the
 * native code in store_android.c, which registers the native methods.
 *
 * Instances are handed to java.lang.reflect.Proxy as the InvocationHandler
 * for a billing listener interface, or to Activity.runOnUiThread as a
 * Runnable. The ctx value is an opaque pointer owned by the native side.
 *
 * Rebuild billing_helper.dex with android/build.sh after changing this file.
 */
public final class Helper implements InvocationHandler, Runnable {
    private final long ctx;

    public Helper(long ctx) {
        this.ctx = ctx;
    }

    private static native Object invoke0(long ctx, Object proxy, Method method, Object[] args);

    private static native void run0(long ctx);

    @Override
    public Object invoke(Object proxy, Method method, Object[] args) {
        return invoke0(ctx, proxy, method, args);
    }

    @Override
    public void run() {
        run0(ctx);
    }
}
