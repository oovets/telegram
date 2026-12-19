# Telegram Desktop med iMessage

[Telegram Desktop](https://github.com/telegramdesktop/tdesktop) 7.5.3 för Mac med iMessage inbyggt: iMessage-knappen i sidoraden visar dina iMessage-chattar i samma fönster som Telegram.

![iMessage i Telegram, med exempeldata](docs/screenshot.png)

*Skärmdumpen visar påhittade chattar.*

## Krav

- En Mac med Apple Silicon, inloggad i Messages med iMessage påslaget.
- Xcode med kommandoradsverktygen, och Rust (`rustup`).
- Homebrew med:

  ```bash
  brew install git automake libtool cmake wget pkg-config gnu-tar ninja nasm meson qtbase ffmpeg@6 openal-soft
  ```

- Ett Apple Development-certifikat i nyckelringen, så att macOS behåller behörigheterna mellan byggen. Sätt annars `TELEGRAM_SIGN_IDENTITY=-`, men då måste behörigheterna ges på nytt efter varje bygge.

## Bygga och installera

Repot ska ligga i `~/tdesktop-mac/tdesktop`. Skripten körs från `~/tdesktop-mac`:

```bash
cd ~/tdesktop-mac && ln -sf tdesktop/mac-build/*.sh tdesktop/mac-build/*.command .
```

Första gången hämtas och byggs beroendena, vilket tar en stund:

```bash
./fetch.sh && ./rust.sh && ./libs.sh rnnoise && ./libs.sh tg_owt && ./libs.sh tde2e && ./prepare-av.sh
```

Avsluta Telegram och bygg appen. Skriptet signerar den och installerar den i `/Applications`:

```bash
./build-local.sh
```

Mer om skripten finns i [`mac-build/README.md`](mac-build/README.md).

## Första start

Ge Telegram följande under **Systeminställningar → Integritet och säkerhet**, och starta sedan om appen:

| Behörighet | Behövs för |
| --- | --- |
| Full Disk Access | att läsa iMessage från `~/Library/Messages/chat.db` |
| Kontakter | att visa namn i stället för nummer |
| Automation → Messages | att skicka texter och filer (macOS frågar vid första sändningen) |
| Hjälpmedel | att svara på och reagera på meddelanden |

Svar och reaktioner kräver också iMessage-CLI:t i `~/.local/libexec/tdesktop-imessage-cli`. Det ingår inte i repot. Texter och filer fungerar utan det.

Utan Full Disk Access kan iMessage-delen i stället ansluta till en [BlueBubbles](https://bluebubbles.app)-server. Ange serverns adress och lösenord i iMessage-vyn.

### Om något inte fungerar

- **Loggen** finns i `~/Library/Application Support/Telegram Desktop/log.txt`. Raderna om iMessage börjar med `BlueBubbles:`.
- **`API_ID_PUBLISHED_FLOOD` vid inloggning:** bygget använder Telegrams test-`api_id`, som inte tar emot nya inloggningar. Bygg med ett eget id genom `build-vendored.sh`, med `TDESKTOP_API_ID` och `TDESKTOP_API_HASH`.
- **Inga chattar eller bara nummer:** kontrollera Full Disk Access och Kontakter, och starta om Telegram.

## Demo med exempeldata

```bash
python3 mac-build/demo/make-sample-db.py /tmp/sample-chat.db
open -n /Applications/Telegram.app --env TDESKTOP_IMESSAGE_DB=/tmp/sample-chat.db
```

## Licens

GPLv3 med OpenSSL-undantag, som originalet. Se [LICENSE](LICENSE).
