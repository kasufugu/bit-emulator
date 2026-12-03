#!/bin/bash
# Manual APK assembly for NES.emu fork (Gradle-free): aapt2 + d8 output + zipalign + apksigner
# Usage: assemble.sh <package.name> <output.apk>
set -e
source ~/workspace/nes-emu-build/env.sh
PKG=$1
OUT=$2
BT=$TOOLS/android-sdk/build-tools/36.0.0
AJAR=$TOOLS/android-sdk/platforms/android-36/android.jar
PROJ=$REPO/NES.emu/build/android
M=$HOME/workspace/nes-emu-build/manual
W=$M/assemble-work
rm -rf $W
mkdir -p $W
# Inject package attribute (normally supplied by AGP namespace)
sed "s|<manifest xmlns:android=\"http://schemas.android.com/apk/res/android\"|<manifest xmlns:android=\"http://schemas.android.com/apk/res/android\" package=\"$PKG\"|" \
  $PROJ/src/main/AndroidManifest.xml > $W/AndroidManifest.xml
grep -q "package=\"$PKG\"" $W/AndroidManifest.xml
# Compile + link resources and assets
$BT/aapt2 compile --dir $PROJ/src/main/res -o $W/res.zip
$BT/aapt2 link -o $W/base.apk -I $AJAR --manifest $W/AndroidManifest.xml $W/res.zip \
  -A $PROJ/src/main/assets --min-sdk-version 24 --target-sdk-version 36
# Add dex and native libs
cd $W
cp $M/dex/classes.dex .
for abi in arm64-v8a armeabi-v7a x86 x86_64; do
  mkdir -p lib/$abi
  cp $PROJ/src/main/jniLibs/$abi/libmain.so lib/$abi/
done
zip -q base.apk classes.dex
zip -q -0 base.apk -r lib
# Align and sign (debug key)
$BT/zipalign -f -P 16 4 base.apk aligned.apk
$BT/apksigner sign --ks $M/debug.keystore --ks-pass pass:android --key-pass pass:android --out $OUT aligned.apk
$BT/apksigner verify $OUT
echo "ASSEMBLED: $OUT"
