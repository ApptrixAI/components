#!/bin/sh
# Compiles Helper.java into ../billing_helper.dex, which store_android.go
# embeds and loads at runtime. Needs javac and the d8 tool from the Android
# SDK build-tools (set ANDROID_HOME, or have d8 on PATH).
set -e
cd "$(dirname "$0")"
D8=${D8:-$(ls -d "${ANDROID_HOME:-$HOME/Library/Android/sdk}"/build-tools/*/d8 2>/dev/null | sort -V | tail -1)}
[ -x "$D8" ] || D8=d8
TMP=$(mktemp -d)
javac --release 8 -Xlint:-options -d "$TMP/classes" Helper.java
PLATFORM=$(ls -d "${ANDROID_HOME:-$HOME/Library/Android/sdk}"/platforms/android-* 2>/dev/null | sort -V | tail -1)
LIB=""
[ -f "$PLATFORM/android.jar" ] && LIB="--lib $PLATFORM/android.jar"
"$D8" --release --min-api 21 $LIB --output "$TMP" "$TMP/classes/org/apptrix/billing/Helper.class"
mv "$TMP/classes.dex" ../billing_helper.dex
rm -rf "$TMP"
echo "wrote billing_helper.dex"
