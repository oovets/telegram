# Telegram Desktop med iMessage

En egen version av [Telegram Desktop](https://github.com/telegramdesktop/tdesktop) 7.5.3 för Mac. Utöver vanliga Telegram finns följande:

## iMessage i Telegram

- **En egen iMessage-sektion** i chattlistan, med historik, bilder, svar och reaktioner (`Telegram/SourceFiles/bluebubbles/`).
- **BlueBubbles-server** kan användas för att läsa och skicka iMessage från en annan dator.
- **Lokalt på Macen:** om Telegram har Full Disk Access läses chattarna direkt från `~/Library/Messages/chat.db`, utan server.
  - **Texter och filer** skickas genom Messages med AppleScript. Varje sändning bekräftas mot databasen.
  - **Svar och reaktioner** går genom iMessage-CLI:t i `~/.local/libexec/tdesktop-imessage-cli`.
- **Namn från Kontakter:** chattar visar namnen från macOS Kontakter i stället för nummer. Saknas ett namn där frågas BlueBubbles-servern.
- **Notiser** visas även för iMessage.

## Andra ändringar

- **Ljudkrasch rättad:** notisljudet kraschar inte längre appen. Bygget använder alltid den lokala FFmpeg 6.1, inte Homebrews version.
- **Data i Application Support:** appens data ligger i `~/Library/Application Support/Telegram Desktop/`, också i debug-byggen. Därför kan appen ligga i /Applications.
- **Signering:** appen signeras med ett Apple Development-certifikat, så macOS behörigheter finns kvar efter varje nytt bygge.

## Bygga

Se [`mac-build/README.md`](mac-build/README.md).

Behörigheter som macOS frågar efter:
- **Full Disk Access:** för att läsa Messages.
- **Kontakter:** för namnen.
- **Automation (Messages):** för att skicka.
- **Hjälpmedel (Accessibility):** för svar och reaktioner.

## Licens

GPLv3 med OpenSSL-undantag, som originalet. Se [LICENSE](LICENSE).
