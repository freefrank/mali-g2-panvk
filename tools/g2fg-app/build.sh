#!/bin/bash
# Builds the O3 驱动助手 APK (G2 补帧 up to 0.5) without Gradle: aapt2, javac, d8, zipalign, apksigner from the Android SDK in WSL.
# usage (Git Bash): MSYS_NO_PATHCONV=1 wsl -e bash /mnt/c/.../tools/g2fg-app/build.sh
# Output: tools/work/g2fg/o3-driver-assistant.apk, signed with a key of its own made on the first build
# (tools/work/g2fg/g2fg.jks, local only: a new key means uninstalling the old APK first).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
out=$here/../work/g2fg; apk=$out/o3-driver-assistant.apk
SDK=${ANDROID_HOME:-$HOME/Android/Sdk}
BT=$(ls -d $SDK/build-tools/* | sort -V | tail -1)
JAR=$(ls -d $SDK/platforms/android-* | sort -V | tail -1)/android.jar
rm -rf "$out/build"; mkdir -p "$out/build/classes" "$out/build/dex" "$out/build/gen"
"$BT/aapt2" compile --dir "$here/res" -o "$out/build/res.zip"
"$BT/aapt2" link -o "$out/build/base.apk" -I "$JAR" --manifest "$here/AndroidManifest.xml" --java "$out/build/gen" \
   "$out/build/res.zip"
javac -source 11 -target 11 -encoding UTF-8 -Xlint:-options -cp "$JAR" -d "$out/build/classes" \
   $(find "$here/src" "$out/build/gen" -name '*.java')
"$BT/d8" --release --min-api 30 --lib "$JAR" --output "$out/build/dex" $(find "$out/build/classes" -name '*.class')
cp "$out/build/base.apk" "$out/build/unsigned.apk"
(cd "$out/build/dex" && zip -q -j "$out/build/unsigned.apk" classes.dex)
(cd "$here" && zip -q "$out/build/unsigned.apk" assets/*)
"$BT/zipalign" -f -p 4 "$out/build/unsigned.apk" "$out/build/aligned.apk"
if [ ! -f "$out/g2fg.jks" ]; then
   keytool -genkeypair -keystore "$out/g2fg.jks" -storepass g2fg-local -keypass g2fg-local -alias g2fg \
      -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=G2 framegen" > /dev/null 2>&1
fi
"$BT/apksigner" sign --ks "$out/g2fg.jks" --ks-pass pass:g2fg-local --key-pass pass:g2fg-local \
   --out "$apk" "$out/build/aligned.apk"
"$BT/apksigner" verify "$apk"
ls -la "$apk"
