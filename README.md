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

That builds bracelet **A** (`Tether-A`). For bracelet **B** (`Tether-B`), use its own build
folder so the two never mix (replace COM4 with board B's port):

```
idf.py -B build_b -D SDKCONFIG=build_b/sdkconfig -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.board_b" set-target esp32
idf.py -B build_b -D SDKCONFIG=build_b/sdkconfig -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.board_b" -p COM4 flash monitor --timestamps
```

Board B starts in calibration mode (LED never blinks for alerts) until its phone's Tether
app identifier is known; set it in `sdkconfig.board_b`.

Button: GPIO 27 to GND (internal pull-up). LED: GPIO 2, active-high.

Button and LED (firmware tether-12, app 0.2.5 or later):

| Pattern | Meaning |
|---|---|
| one quick tick | the server accepted your double press |
| lub-dub (short, long) | a heartbeat from your partner arrived |
| three blinks | your partner's bracelet played your heartbeat |
| fast flicker | your press could not be delivered |
| one long flash / three short | mute on / mute off (hold 1.5 s until a tiny blip, then release) |
| long fast flicker, then restart | forgot the paired phone (hold 10 s) |

In the app, **Forget bracelet** makes the phone drop the bracelet it remembers.

Moving a bracelet to a different phone: hold its button 10 s, tap **Forget This Device** for it in
the old phone's Bluetooth settings, then `node tools/device.mjs revoke B` and
`node tools/device.mjs create B --partner A` for fresh codes.

## Push server (relay)

From a regular PowerShell window in `push-server/` (needs your existing `secrets.local.json`).
One-time setup:

```
npm install
npx wrangler d1 create tether-db                    # copy the database_id into wrangler.jsonc
npx wrangler d1 migrations apply tether-db --remote
node tools/setup-relay.mjs                          # uploads the VAPID private key as a Worker secret
npx wrangler deploy
```

Devices (codes last 30 minutes; type them on the phone, never share them):

```
node tools/device.mjs create A --partner A   # one-phone loopback test: A sends to itself
node tools/device.mjs create A --partner B   # real pair (run for B too, with --partner A)
node tools/device.mjs import-web A           # reuse the web app already enrolled on this phone
node tools/device.mjs list
node tools/events.mjs                        # last 30 events with outcome and timing
```

`secrets.local.json` stays on your PC. It is in `.gitignore`; never commit it.

## Companion app

Every push that changes `ios-app/` builds an IPA (or run **Actions > Build iOS app > Run
workflow**). Download the `Tether-ipa-…` artifact, unzip it, and install the `.ipa` with
iloader's **Import IPA**. Free signing lasts 7 days; the app shows the time left.
