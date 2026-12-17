# Tether

Two screenless bracelets. A double press sends a heartbeat to the other wrist,
relayed through each owner's nearby iPhone.

## Layout

| Folder | What it is |
|---|---|
| `firmware/` | ESP32 firmware (ESP-IDF v6.1.1, NimBLE). Reads Apple notifications (ANCS, app identifier only), flashes the LED for Tether alerts, sends double presses to the companion app. |
| `push-server/` | Cloudflare Worker `tether-test`: Home Screen web app, quiet Web Push enrollment, press-test log, and PC tools. |
| `ios-app/` | Companion app (SwiftUI + CoreBluetooth). Built unsigned by GitHub Actions, installed with iloader. |
| `.github/workflows/ios-build.yml` | Builds `Tether.ipa` on GitHub's Xcode 27 runner. |

## Firmware

From the **IDF_v6.1.1_Powershell** window:

```
cd C:\esp\tether\firmware
idf.py set-target esp32
idf.py build
idf.py -p COM3 flash monitor --timestamps
```

Button: GPIO 27 to GND (internal pull-up). LED: GPIO 2, active-high.

LED patterns: one 400 ms flash = Tether alert; two quick blinks = app received your
double press; long flash = app asked to play; three fast blinks = press not delivered.

## Push server

From a regular PowerShell window in `push-server/` (needs your existing `secrets.local.json`):

```
npm install
npx wrangler deploy
node tools/send.mjs T01          # quiet test alert to the enrolled iPhone
node tools/setup-app-token.mjs   # one time: token for the companion app
node tools/presses.mjs           # what the companion app reported
```

`secrets.local.json` stays on your PC. It is in `.gitignore`; never commit it.

## Companion app

Every push that changes `ios-app/` builds an IPA (or run **Actions > Build iOS app > Run
workflow**). Download the `Tether-ipa-…` artifact, unzip it, and install the `.ipa` with
iloader's **Import IPA**. Free signing lasts 7 days; the app shows the time left.
