#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/tdesktop"

if [[ $(uname -s) != Darwin ]]; then
    echo "Run this script on a Mac with Xcode." >&2
    exit 1
fi
if [[ "$PWD" = *" "* ]]; then
    echo "Unpack the project to a path without spaces." >&2
    exit 1
fi
if [[ -z "${DEVELOPER_DIR:-}" && -d /Applications/Xcode.app/Contents/Developer ]]; then
    export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
fi
xcodebuild -version
unset QT
arch=$(uname -m)
config=()
if [[ -n "${TDESKTOP_API_ID:-}" || -n "${TDESKTOP_API_HASH:-}" ]]; then
    config=(-DTDESKTOP_API_TEST=OFF "-DTDESKTOP_API_ID=${TDESKTOP_API_ID:?API-id saknas}" "-DTDESKTOP_API_HASH=${TDESKTOP_API_HASH:?API-hash saknas}")
elif [[ ! -f out/CMakeCache.txt ]]; then
    config=(-DTDESKTOP_API_TEST=ON)
    echo "Using Telegram's limited test credentials."
fi
python3 .agents/skills/process-inbox/scripts/workspace.py build-wait
bash Telegram/build/prepare/mac.sh skip-release
if [[ -f out/CMakeCache.txt ]]; then
    python3 .agents/skills/process-inbox/scripts/workspace.py build-wait
    env -u QT cmake -S . -B out ${config[@]+"${config[@]}"}
else
    python3 .agents/skills/process-inbox/scripts/workspace.py build-wait
    ./Telegram/configure.sh -DCMAKE_CONFIGURATION_TYPES=Debug \
        -DCMAKE_OSX_ARCHITECTURES="$arch" -DDESKTOP_APP_MAC_ARCH="$arch" \
        -DCMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED=NO "${config[@]}"
fi
python3 .agents/skills/process-inbox/scripts/workspace.py build-wait
cmake --build out --config Debug --target Telegram
test -x out/Debug/Telegram.app/Contents/MacOS/Telegram
echo "Done! The app is in $PWD/out/Debug/Telegram.app"
