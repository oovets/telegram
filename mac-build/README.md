# Bygga på Mac

Skripten här förutsätter att arbetsmappen är `~/tdesktop-mac` med det här
repot i `~/tdesktop-mac/tdesktop`. Varje skript har en länk i
`~/tdesktop-mac`, och de ska köras därifrån (de läser `env.sh` och gör
`cd tdesktop` relativt den mappen).

Ordning för ett nytt bygge:

1. `fetch.sh` och `rust.sh` hämtar beroendena (tg_owt, tde2e, rnnoise och
   Rust-biblioteken) på de commits som `env.sh` anger, och bygger Rust-delen.
2. `libs.sh <bibliotek>` och `prepare-av.sh` bygger och installerar
   biblioteken i `~/tdesktop-mac/local`. `start.sh` kör ett jobb i bakgrunden
   med logg i `logs/`, och `build-after-libs.sh` väntar in jobben.
3. `build-local.sh` (även `build-mac.sh`) konfigurerar och bygger appen,
   signerar den och installerar den i `/Applications`.

`build-local.sh`:

- Läser in `local-av-first.cmake`, som lägger `local/av/include` först. Annars
  kompileras appen mot Homebrews FFmpeg 8-headers men länkas mot FFmpeg 6.1,
  och notisljud kraschar.
- Signerar med ett Apple Development-certifikat (ändra med
  `TELEGRAM_SIGN_IDENTITY`, eller `-` för ad hoc) så att macOS behåller Full
  Disk Access, Kontakter, Automation och Hjälpmedel mellan byggen.
- Använder Telegrams test-`api_id`. Befintliga inloggningar fungerar, men nya
  inloggningar avvisas med `API_ID_PUBLISHED_FLOOD`. `build-vendored.sh` tar
  ett eget id via `TDESKTOP_API_ID` och `TDESKTOP_API_HASH`.

`Starta-Telegram.command` öppnar appen i `/Applications`; den sparar sina
data i `~/Library/Application Support/Telegram Desktop`.
