#!/usr/bin/env bash
# Package libvkwave_app.so (built with the android-arm64 preset) as an
# installable APK. No Java, no Gradle: aapt2 + zipalign + apksigner from the
# SDK build-tools, signed with the debug keystore.
#
#   android/build_apk.sh [-c Release|Debug] [-o out.apk] [file ...]
#
# The APK carries the GLSL shaders (compiled on the device) and, in bundled/,
# the files given: by default DamagedHelmet.glb and neutral.hdr, so that the
# app shows something before any data is pushed. Larger sets go to the device
# with adb (see android/README.md), not into the APK.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
config=Release
out=
while getopts "c:o:" opt; do
  case $opt in
    c) config=$OPTARG ;;
    o) out=$OPTARG ;;
    *) exit 1 ;;
  esac
done
shift $((OPTIND - 1))

build=$root/build/android-arm64
lib=$build/$config/lib/libvkwave_app.so
out=${out:-$build/vkwave-$config.apk}
sdk=${ANDROID_SDK:-$HOME/Android/sdk}
ndk=${ANDROID_NDK:-$HOME/Android/ndk/android-ndk-r30}
abi=arm64-v8a
bt=$(ls -d "$sdk"/build-tools/* | sort -V | tail -1)
platform=$(ls -d "$sdk"/platforms/android-* | sort -V | tail -1)
[ -f "$lib" ] || { echo "missing $lib: cmake --build build/android-arm64 --config $config"; exit 1; }

if [ $# -eq 0 ]; then
  set --
  for f in "$root/data/DamagedHelmet/glTF-Binary/DamagedHelmet.glb" "$root/data/neutral.hdr"; do
    [ -f "$f" ] && set -- "$@" "$f"
  done
fi

stage=$build/apk-stage
rm -rf "$stage"
mkdir -p "$stage/assets/shaders" "$stage/assets/bundled" "$stage/lib/$abi"
cp "$root"/vkwave/shaders/* "$stage/assets/shaders/"
for f in "$@"; do cp "$f" "$stage/assets/bundled/"; done

toolchain=$ndk/toolchains/llvm/prebuilt/linux-x86_64
"$toolchain/bin/llvm-strip" -o "$stage/lib/$abi/libvkwave_app.so" "$lib"
cp "$toolchain/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" "$stage/lib/$abi/"

"$bt/aapt2" compile --dir "$root/android/res" -o "$stage/res.zip"
"$bt/aapt2" link -o "$stage/unaligned.apk" -I "$platform/android.jar" \
  --manifest "$root/android/AndroidManifest.xml" -A "$stage/assets" "$stage/res.zip"
# Native libraries are not aapt2's business: add them as stored entries.
(cd "$stage" && zip -q -u -0 unaligned.apk "lib/$abi/libvkwave_app.so" "lib/$abi/libc++_shared.so")
"$bt/zipalign" -p -f 4 "$stage/unaligned.apk" "$stage/aligned.apk"

keystore=$HOME/.android/debug.keystore
if [ ! -f "$keystore" ]; then
  mkdir -p "$(dirname "$keystore")"
  keytool -genkeypair -v -keystore "$keystore" -storepass android -keypass android \
    -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=Android Debug,O=Android,C=US" > /dev/null 2>&1
fi
"$bt/apksigner" sign --ks "$keystore" --ks-pass pass:android --key-pass pass:android \
  --ks-key-alias androiddebugkey --out "$out" "$stage/aligned.apk"
ls -la "$out"
echo "install: adb install -r $out"
