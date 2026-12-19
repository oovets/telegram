#!/bin/bash
. "$HOME/tdesktop-mac/env.sh"
cd tdesktop
python3 .agents/skills/process-inbox/scripts/workspace.py build-wait
env -u QT cmake -S . -B out/Debug -G Ninja \
    -DCMAKE_BUILD_TYPE=Debug -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_C_FLAGS_DEBUG=-g0 -DCMAKE_CXX_FLAGS_DEBUG=-g0 \
    -DCMAKE_OBJC_FLAGS_DEBUG=-g0 -DCMAKE_OBJCXX_FLAGS_DEBUG=-g0 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$MACOSX_DEPLOYMENT_TARGET" \
    -DDESKTOP_APP_USE_PACKAGED=ON -DDESKTOP_APP_ENABLE_LTO=OFF \
    -DTDESKTOP_API_TEST=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DCMAKE_PROJECT_INCLUDE="$LibrariesPath/local-av-first.cmake"
python3 .agents/skills/process-inbox/scripts/workspace.py build-wait
cmake --build out/Debug --config Debug --target Telegram --parallel 10
test -x out/Debug/Telegram.app/Contents/MacOS/Telegram
# Sign with a real development identity so macOS keeps Full Disk Access,
# Contacts and Automation grants across rebuilds; ad-hoc signatures change
# identity on every build. Override with TELEGRAM_SIGN_IDENTITY, or set it
# to - for ad-hoc signing.
SIGN_IDENTITY="${TELEGRAM_SIGN_IDENTITY:-B1565A2C2628026A9A59E9987A389300B8BB3E24}"
if [ "$SIGN_IDENTITY" != "-" ] \
	&& ! security find-identity -v -p codesigning | grep -q "$SIGN_IDENTITY"; then
	echo "Signing identity $SIGN_IDENTITY not found, signing ad-hoc." >&2
	SIGN_IDENTITY=-
fi
for helper in out/Debug/Telegram.app/Contents/Helpers/*; do
	[ -e "$helper" ] || continue
	codesign --force --sign "$SIGN_IDENTITY" --timestamp=none "$helper"
done
codesign --force --sign "$SIGN_IDENTITY" --timestamp=none out/Debug/Telegram.app
codesign --verify --deep --strict --verbose=2 out/Debug/Telegram.app
# Install into /Applications, unless that copy is running: replacing a
# running app's files can get it killed.
if pgrep -qf '^/Applications/Telegram.app/Contents/MacOS/Telegram'; then
	echo "Telegram is running from /Applications; quit it and run:" >&2
	echo "  ditto \"$PWD/out/Debug/Telegram.app\" /Applications/Telegram.app" >&2
else
	rm -rf /Applications/Telegram.app.installing
	ditto out/Debug/Telegram.app /Applications/Telegram.app.installing
	rm -rf /Applications/Telegram.app
	mv /Applications/Telegram.app.installing /Applications/Telegram.app
fi
