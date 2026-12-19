# Building on Mac

These scripts expect `~/tdesktop-mac` as the working folder, with this
repository in `~/tdesktop-mac/tdesktop`. Each script has a link in
`~/tdesktop-mac` and runs from there: it reads `env.sh` and changes to
`tdesktop` relative to that folder.

Order for a new build:

1. `fetch.sh` and `rust.sh` fetch the dependencies (tg_owt, tde2e, rnnoise
   and the Rust libraries) at the commits that `env.sh` names, and build the
   Rust part.
2. `libs.sh <library>` and `prepare-av.sh` build the libraries and install
   them in `~/tdesktop-mac/local`. `start.sh` runs a job in the background
   with its log in `logs/`, and `build-after-libs.sh` waits for those jobs.
3. `build-local.sh` (also `build-mac.sh`) configures and builds the app,
   signs it and installs it in `/Applications`.

What `build-local.sh` does:

- **FFmpeg headers:** it loads `local-av-first.cmake`, which puts
  `local/av/include` first. Otherwise the app compiles against Homebrew's
  FFmpeg 8 headers but links against FFmpeg 6.1, and notification sounds
  crash it.
- **Signing:** it signs with an Apple Development certificate, so that macOS
  keeps Full Disk Access, Contacts, Automation and Accessibility between
  builds. Set another identity with `TELEGRAM_SIGN_IDENTITY`, or `-` for
  ad hoc signing.
- **api_id:** it uses Telegram's test `api_id`. Existing sign-ins keep
  working, but new ones are refused with `API_ID_PUBLISHED_FLOOD`.
  `build-vendored.sh` takes your own id through `TDESKTOP_API_ID` and
  `TDESKTOP_API_HASH`.

`Starta-Telegram.command` opens the app in `/Applications`. The app keeps
its data in `~/Library/Application Support/Telegram Desktop`.
