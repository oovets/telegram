#!/bin/bash
. "$HOME/tdesktop-mac/env.sh"
rustup toolchain install "$RUST_TOOLCHAIN" --profile minimal --no-self-update
git init rust-patches
cd rust-patches
git remote add origin "$GIT/desktop-app/patches.git"
git fetch --depth=1 origin "$RUST_PATCHES"
git checkout --detach FETCH_HEAD
cd "$LibrariesPath"

git init tlottie
cd tlottie
git remote add origin "$GIT/dkaraush/tlottie.git"
git fetch --depth=1 origin "$TLOTTIE"
git checkout --detach FETCH_HEAD
cd "$LibrariesPath"

export GIT_LFS_SKIP_SMUDGE=1
git init wallet-engine
cd wallet-engine
git remote add origin "$GIT/i582/wallet-engine.git"
git fetch --depth=1 origin "$WALLET_ENGINE"
git checkout --detach FETCH_HEAD
git apply ../rust-patches/wallet-engine.patch
cd "$LibrariesPath"

git init tinyasr
cd tinyasr
git remote add origin "$GIT/dkaraush/tinyasr.git"
git sparse-checkout set --cone include src
git fetch --depth=1 --filter=blob:none origin "$TINYASR"
git checkout FETCH_HEAD
cd "$LibrariesPath"

git init tinylid
cd tinylid
git remote add origin "$GIT/dkaraush/tinylid.git"
git fetch --depth=1 origin "$TINYLID"
git checkout --detach FETCH_HEAD
cd "$LibrariesPath"

git init tmath
cd tmath
git remote add origin "$GIT/desktop-app/tmath.git"
git fetch --depth=1 origin "$TMATH"
git checkout --detach FETCH_HEAD
cd "$LibrariesPath"

git init tmarkdown
cd tmarkdown
git remote add origin "$GIT/desktop-app/tmarkdown.git"
git fetch --depth=1 origin "$TMARKDOWN"
git checkout --detach FETCH_HEAD
cd "$LibrariesPath"

build_wait
cargo new --lib --vcs none tdesktop_rust
cd tdesktop_rust
printf 'pub use ::tlottie;\npub use ::wallet_engine;\npub use ::tinyasr;\npub use ::tinylid;\npub use ::tmath_c;\npub use ::tmarkdown_c;\n' > src/lib.rs
cp ../rust-patches/tdesktop_rust/Cargo.toml ../rust-patches/tdesktop_rust/Cargo.lock .
# macOS 27 rejects SDK 27+ proc macros if rustc's strip misaligns their string table.
build_wait
cargo rustc --locked --lib --release \
  --crate-type staticlib --crate-type cdylib \
  --config "profile.release.opt-level='z'" \
  --config "profile.release.lto='thin'" \
  --config "profile.release.codegen-units=1" \
  --config "profile.release.panic='unwind'" \
  --config "profile.release.package.tlottie.opt-level=3" \
  --config "profile.release.package.tinyasr.opt-level=3" \
  --config "profile.release.package.tinylid.opt-level=3" \
  --config "profile.release.package.tmath.opt-level=3" \
  --config "profile.release.package.tmarkdown.opt-level=3" \
  --config "profile.release.build-override.strip=false" \
  -- --print native-static-libs
install -d "$LibrariesPath/local/tdesktop_rust/lib" "$LibrariesPath/local/tdesktop_rust/include/tlottie" "$LibrariesPath/local/tdesktop_rust/include/wallet_engine" "$LibrariesPath/local/tdesktop_rust/include/tinyasr" "$LibrariesPath/local/tdesktop_rust/include/tinylid" "$LibrariesPath/local/tdesktop_rust/include/tmath" "$LibrariesPath/local/tdesktop_rust/include/tmarkdown"
install -m 644 target/release/libtdesktop_rust.a "$LibrariesPath/local/tdesktop_rust/lib/libtdesktop_rust.a"
install -m 644 ../tlottie/include/tlottie.h "$LibrariesPath/local/tdesktop_rust/include/tlottie/tlottie.h"
install -m 644 ../tinyasr/include/tinyasr.h "$LibrariesPath/local/tdesktop_rust/include/tinyasr/tinyasr.h"
install -m 644 ../tinylid/include/tinylid.h "$LibrariesPath/local/tdesktop_rust/include/tinylid/tinylid.h"
install -m 644 ../tmath/include/tmath.h "$LibrariesPath/local/tdesktop_rust/include/tmath/"
cp -R ../tmath/replay/. "$LibrariesPath/local/tdesktop_rust/include/tmath/"
install -m 644 ../tmarkdown/include/tmarkdown.h "$LibrariesPath/local/tdesktop_rust/include/tmarkdown/"
build_wait
cargo run --manifest-path ../wallet-engine/bindgen/cpp/bindgen/Cargo.toml --locked -- \
  --library --out-dir "$LibrariesPath/local/tdesktop_rust/include/wallet_engine" \
  target/release/libtdesktop_rust.dylib


