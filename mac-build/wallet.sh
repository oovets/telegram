#!/bin/bash
. "$HOME/tdesktop-mac/env.sh"
cd tdesktop_rust
build_wait
cargo run --config profile.dev.build-override.strip=false --manifest-path ../wallet-engine/bindgen/cpp/bindgen/Cargo.toml --locked -- \
  --library --out-dir "$LibrariesPath/local/tdesktop_rust/include/wallet_engine" \
  target/release/libtdesktop_rust.dylib
