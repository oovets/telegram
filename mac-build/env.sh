set -eu
export LibrariesPath="$HOME/tdesktop-mac"
export PATH="/opt/homebrew/bin:/opt/homebrew/sbin:$HOME/.cargo/bin:$PATH"
export GIT=https://github.com
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
unset QT
export SDKROOT=$(xcrun --sdk macosx --show-sdk-path)
export MACOSX_DEPLOYMENT_TARGET=$(sed -nE 's/^.*set\(QT_SUPPORTED_MIN_MACOS_VERSION "([0-9.]+)"\).*/\1/p' /opt/homebrew/opt/qtbase/lib/cmake/Qt6/Qt6ConfigExtras.cmake | head -1)
export CMAKE_PREFIX_PATH="/opt/homebrew/opt/ffmpeg@6:/opt/homebrew/opt/openal-soft:$LibrariesPath/local/tdesktop_rust:$LibrariesPath/local/rnnoise:$LibrariesPath/local/tg_owt:$LibrariesPath/local/tde2e"
export PKG_CONFIG_PATH="/opt/homebrew/opt/ffmpeg@6/lib/pkgconfig:/opt/homebrew/opt/openal-soft/lib/pkgconfig:$LibrariesPath/local/rnnoise/lib/pkgconfig"
export CMAKE_GENERATOR=Ninja CMAKE_BUILD_TYPE=Debug
export CARGO_PROFILE_DEV_DEBUG=0 CARGO_INCREMENTAL=0 CARGO_BUILD_JOBS=6
export RUSTUP_TOOLCHAIN=1.96.1
export CMAKE_BUILD_PARALLEL_LEVEL=10
export GIT_TERMINAL_PROMPT=0
cd "$LibrariesPath"
build_wait() {
    python3 "$LibrariesPath/tdesktop/.agents/skills/process-inbox/scripts/workspace.py" build-wait
}
export TDE2E="51743dfd01dff6179e2d8f7095729caa4e2222e9"
export WEBRTC="b0f60203a4348eb4062346a18276170a499f9234"
export TLOTTIE="92df98dc209bc39b1e567ec74a8c86a0af5239de"
export WALLET_ENGINE="e59e0d89d7ee90c388bf36e3334c5b276f396697"
export TINYASR="e034289132667fa8e87dd8d474a4dc59d447b2dc"
export TINYLID="dc720ee2289ff0cbf5959a888294be1b928ac072"
export TMATH="07d318749f99f6fb876d94191fb816595eb32eb3"
export TMARKDOWN="dd7cf4866be733acc1e22becc257143f4720c198"
export RUST_PATCHES="9fe617ab53d7699e9f7d39c6f6f4104b1b48e50b"
export RUST_TOOLCHAIN="1.96.1"
export CARGO_PROFILE_DEV_STRIP=false CARGO_PROFILE_DEV_BUILD_OVERRIDE_STRIP=false
export CMAKE_PREFIX_PATH="$LibrariesPath/local/av:${CMAKE_PREFIX_PATH#*:}"
export PKG_CONFIG_PATH="$LibrariesPath/local/av/lib/pkgconfig:${PKG_CONFIG_PATH#*:}"
