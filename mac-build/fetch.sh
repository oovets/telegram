#!/bin/bash
. "$HOME/tdesktop-mac/env.sh"
fetch_pinned() {
    git init "$1"
    git -C "$1" remote add origin "https://github.com/$2.git"
    git -C "$1" fetch --depth=1 origin "$3"
    git -C "$1" checkout --detach FETCH_HEAD
}
fetch_pinned tg_owt desktop-app/tg_owt "$WEBRTC"
git -C tg_owt submodule update --init --recursive --depth=1 --jobs 5
fetch_pinned tde2e tdlib/td "$TDE2E"
fetch_pinned rnnoise xiph/rnnoise 70f1d256acd4b34a572f999a05c87bf00b67730d
