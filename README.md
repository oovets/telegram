# Telegram Desktop with iMessage

[Telegram Desktop](https://github.com/telegramdesktop/tdesktop) 7.5.3 for Mac, with iMessage built in. The iMessage button in the side bar shows your iMessage chats in the same window as Telegram.

![iMessage in Telegram, with sample data](docs/screenshot.png)

*The chats in the screenshot are made up.*

## Requirements

- An Apple Silicon Mac signed in to Messages, with iMessage turned on.
- Xcode with the command line tools, and Rust (`rustup`).
- Homebrew with:

  ```bash
  brew install git automake libtool cmake wget pkg-config gnu-tar ninja nasm meson qtbase ffmpeg@6 openal-soft
  ```

- An Apple Development certificate in the keychain, so that macOS keeps the app's permissions between builds. You can set `TELEGRAM_SIGN_IDENTITY=-` instead, but then you must grant the permissions again after every build.

## Build and install

The repository goes in `~/tdesktop-mac/tdesktop`, and the scripts run from `~/tdesktop-mac`:

```bash
cd ~/tdesktop-mac && ln -sf tdesktop/mac-build/*.sh tdesktop/mac-build/*.command .
```

The first time, fetch and build the dependencies. This takes a while:

```bash
./fetch.sh && ./rust.sh && ./libs.sh rnnoise && ./libs.sh tg_owt && ./libs.sh tde2e && ./prepare-av.sh
```

Quit Telegram, then build the app. The script signs it and installs it in `/Applications`:

```bash
./build-local.sh
```

The scripts are described in [`mac-build/README.md`](mac-build/README.md).

## First start

Grant Telegram the following in **System Settings → Privacy & Security**, then restart the app:

| Permission | Needed to |
| --- | --- |
| Full Disk Access | read iMessage from `~/Library/Messages/chat.db` |
| Contacts | show names instead of numbers |
| Automation → Messages | send texts and files (macOS asks on the first send) |
| Accessibility | reply to messages and react to them |

Replies and reactions also need the iMessage CLI at `~/.local/libexec/tdesktop-imessage-cli`, which is not part of this repository. Texts and files work without it.

Without Full Disk Access, the iMessage view can connect to a [BlueBubbles](https://bluebubbles.app) server instead. Enter the server's address and password in the iMessage view.

### Troubleshooting

- **Log:** the log is at `~/Library/Application Support/Telegram Desktop/log.txt`. The iMessage lines start with `BlueBubbles:`.
- **`API_ID_PUBLISHED_FLOOD` when signing in:** the build uses Telegram's test `api_id`, which does not accept new sign-ins. Build with your own id through `build-vendored.sh`, setting `TDESKTOP_API_ID` and `TDESKTOP_API_HASH`.
- **No chats, or numbers instead of names:** check Full Disk Access and Contacts, then restart Telegram.

## Demo with sample data

```bash
python3 mac-build/demo/make-sample-db.py /tmp/sample-chat.db
open -n /Applications/Telegram.app --env TDESKTOP_IMESSAGE_DB=/tmp/sample-chat.db
```

## License

GPLv3 with the OpenSSL exception, as the original. See [LICENSE](LICENSE).
