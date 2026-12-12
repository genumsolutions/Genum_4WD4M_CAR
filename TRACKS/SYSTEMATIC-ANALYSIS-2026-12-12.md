# Systematic analysis — 4WD4M car links, apps, screens (2026-12-12)

Owner report: car off the saved router -> car starts fine on its own Wi-Fi
(`4WD4MCar_WiFi`); phone joins that Wi-Fi in phone Settings; the app
**Connect button does not connect**. It worked when the car was on the
external router. Also: Remote and Pro remote-control screens must match;
check remote screen, control panel, connectivity tabs; make UI/UX simple;
storyboard for app + car OLED; fix switching between communication methods.

## 1. Reasons (evidence: code read in both apps + `logs-fix/4wd-live.log`)

### R1 — the app dialled the old router address (main cause)
- `handleWifiConnect` dialled `wifiUrl`. `wifiUrl` is restored from the
  remembered per-car `lastWifiUrl` (`useControlHub.ts` restore ~line 1183).
- After the router was forgotten on the car, that remembered value is the
  old router lease (e.g. `ws://192.168.1.73:81`). The car is no longer there.
- On the router the same remembered address was still correct, so it
  "worked fine" there. On the car hotspot it must be `ws://192.168.245.1:81`.
- The rescue (`findCarForUser`, subnet sweep) ran only after the Blink
  timeout, and on success it never called `setWifiUrl`, so the stale address
  was saved again (`lastWifiUrl: wifiUrl` persist effect). Every tap repeated
  the same wrong dial.

### R2 — car serving flaps on the flashed firmware (3.0.19, old image)
- Live log 18:24-19:01: `API frozen` 46953x, `serving restored` 46943x.
- Cause in car code: park serving at heap < 22000, restore at >= 23000;
  parking frees ~7 kB, so heap jumps over the resume line and drops back —
  a loop at idle heap ~19-20 kB. The phone's dial can land in a parked gap.
- Fix already in car code (not yet flashed): `WIFI_API_PARK_MIN_MS 5000`
  minimum hold in the freeze path (`WebServerComm.h:94`,
  `WebServerComm.cpp` `handle()` ~1791). Rejected: keep the beacon up while
  Bluetooth is live — softAP costs ~58 kB; BT (~104 kB) + softAP do not fit
  (heap panic risk). While a Bluetooth client is live the car by design
  turns its hotspot off (`suspendAP()`); Wi-Fi takeover needs the app
  `LINK;DROP;BT` handoff, which the app sends.

### R3 — phone on a no-internet hotspot
- Android may route the app's traffic over mobile data when the car hotspot
  has no internet and the app does not bind to the Wi-Fi network. No
  `bindProcessToNetwork` exists in either app (checked).
- Mitigation in code: dial the AP gateway first when the phone IP is on the
  car subnet (below). Remaining device step for the user: turn mobile data
  OFF (or set the hotspot to "stay connected") while testing on the car
  Wi-Fi. A native bind needs a new APK build; not done here — tests cannot
  prove it.

### R4 — Remote and Pro screens drifted
- Remote: accent from `theme/accent.ts` (light navy `#1e3a8a`, dark
  `#60a5fa`); Pro: hard-coded `#1e3a8a`, no `src/theme/` at all.
- ToolsScreen differs (Remote has the tab title logic). `OledDisplay.tsx`
  was already identical. `useControlHub.ts` differs only by a
  `PROJECT_CATEGORIES` guard (Pro newer) — kept, not overwritten.
- `global.css` differs (Remote 136 lines, Pro 107). Not copied: each app
  owns its whole-app palette; copying it would change every Pro screen,
  not only remote control. Flagged, not done (see §4 risks).

## 2. Fixes applied (this turn, both apps unless stated)

1. **Phone-network-aware dial** — `connection/dial.ts` (both):
   `phoneIpOnCarApSubnet()` + `carApWsUrlForPhoneIp()` (new, pure, tested).
2. **Connect order** — `useControlHub.ts` (both): hub now tracks `phoneIp`
   from NetInfo; `handleWifiConnect` builds `dialUrls` = [car-AP URL when
   phone is on 192.168.245.x/.244.x] + [remembered URL]; tries each with
   the existing retry (4 tries, 1500 ms gap); on success
   `setWifiUrl(workingUrl)` so `lastWifiUrl` stores the address that worked.
   Rescue paths also `setWifiUrl(CAR_WS_URL(foundHost))`.
   Pinned strings kept: `await closeBluetoothForHandoff()`,
   `await waitForTransportHandoff()`, `await wifiService.connect(wsUrl)`.
3. **Same remote screens in Pro** — copied Remote → Pro (identical now):
   `RemoteControlScreen.tsx`, `ToolsScreen.tsx`,
   `DeviceConnectionScreen.tsx`, `connection/ConnectionSection.tsx`,
   `connection/WifiPanel.tsx`, `connection/ConnectionCard.tsx`,
   plus `theme/palette.ts`, `theme/accent.ts`, `theme/chrome.ts`
   (Pro had no theme folder; nothing imported the old `#1e3a8a` copies there).
   Pro-only `dark:` classes in those files are gone (Remote uses theme
   tokens). Pro `tsc --noEmit` passes after the copy.
4. **Car freeze-gap fix** — already in car code from the previous turn
   (5000 ms park hold). NOT compiled/flashed this turn: `arduino-cli` was
   not found on this machine (checked 2026-12-12), and COM3 currently
   answers `OPEN failed` in the monitor log (car unplugged). Flash only
   when: user present, wheels up, car on USB, identity confirmed by boot
   name/MAC (`4WD4M Car`, mode `4WD4M`, MAC `08:b6:1f:98:2f:f4`) — never by
   port number alone. App-only image at `0x10000`, 115200 baud.
5. **Handoff retries** — already in both apps from the previous turn
   (1200 ms wait; Wi-Fi 4 tries; Bluetooth 3 tries when switching from
   Wi-Fi). Unchanged here.

## 3. Storyboard

### App flow (same in Remote and Pro now)

| Step | Screen | What the user sees / does | Rule |
|---|---|---|---|
| 1 | Home / Projects tab | Pick the car project | — |
| 2 | Control Panel (`Tools`) | Connection section: method picker (Bluetooth / Wi-Fi), phone's own network name, car network, Connect/Disconnect | One Connect button; app knows the phone's network |
| 3 | Remote (`RemoteControl`) | Link status chip, mode chooser, drive controls (joystick/d-pad), speed/trim sliders, telemetry strip, OLED mirror | Deck opens only when the car answers (`waitForCarAnswer`), not on socket-open alone |
| 4 | Connectivity tab (in Remote + panel) | `ConnectionSection` + `WifiPanel`: one flat network list (car hotspot tagged, saved routers, scan, Add network) | Tap a row to switch the car; car hotspot is shown, not a switch target |
| 5 | Switch method | Tap the other method → app sends `LINK;DROP;<old>` + stop, waits 1200 ms, dials new (Wi-Fi: AP-first when phone on car hotspot, retries x4; BT: retries x3) | Old link closes first; never two links at once |
| 6 | Link drops | Reconnect dialog names the method; Reconnect / Cancel. No silent auto-redial | User taps |

Simple-English errors: "Car did not answer at that address. Check the car
is powered and this phone is on the same network as the car." — no codes.

### Car OLED (`Oled_1_3.cpp`, one screen, rotating lines)

| Line | Content | Source |
|---|---|---|
| Header | `4WD4M Car` (FW_NAME) | Config |
| 2 | `Mode : <token>` | ModeManager |
| 3 | `Status : <word>` (`!!! Ready !!!` when idle) | status word |
| 4 | `Speed : <n>` + link bars when connected | speed + link state |
| 5 | Link line, rotating: `Bluetooth : <BT name>` / `Type : SPP`, or `WiFi : <ssid>` + `IP : <ip>`, or both toggles alternate | `setLinkContext` / `extraBuf` (`AP:<name>,<ip>` fallback) |
| Stub modes | `WORK IN PROGRESS` / `COMING SOON` replaces body lines | mode flags |

OLED matches the app story: it shows the network the car is actually on
(joined SSID or its own AP name) and the live IP — the same facts the app
now dials from. No OLED code change needed.

## 4. Checks run this turn

- Remote: `tsc --noEmit --skipLibCheck` exit 0. Vitest: dial 21,
  dualLinkOrder 7, discovery 19, methods 16, toolsScreenFlow 9,
  oneActiveLink 22 = **94 passed**.
- Pro: `tsc --noEmit --skipLibCheck` exit 0 after the screen/theme copy.
  Same 6 files = **94 passed**.
- Tests check dial order/strings only — they are not device proof (F-61).
  The car was not connected (COM3 open failed) and no app build was
  installed this turn, so the on-car Connect re-test is still open.
- Not done: `global.css` unification (whole-palette risk), native Android
  network binding (needs APK), car rebuild/flash (no arduino-cli, car
  unplugged), folder tidy of loose root `*.log` (monitor still writes
  `logs-fix/4wd-live.log`; do it when the monitor stops).

## 5. User next steps (in order)

1. Turn mobile data OFF on the phone (test on car Wi-Fi).
2. Power the car (wheels up). Join `4WD4MCar_WiFi` in phone Settings.
3. Install the new app build (Remote and Pro) — say the word and I build.
4. Tap Connect in the app. Expect: connected via Wi-Fi.
5. Test switches: Wi-Fi → Bluetooth, Bluetooth → Wi-Fi, twice each.
6. When ready to flash: car on USB, wheels up, hand near power switch —
   I will confirm the boot name/MAC first, flash the park-hold firmware,
   then re-test. Never flash without you present.

## 6. Files changed this turn

- `genumsolutions-remote/mobile/src/components/tools/connection/dial.ts` (+ helpers)
- `genumsolutions-app/mobile/src/components/tools/connection/dial.ts` (same)
- `genumsolutions-remote/mobile/src/components/tools/useControlHub.ts` (phoneIp + dial order + setWifiUrl on success)
- `genumsolutions-app/mobile/src/components/tools/useControlHub.ts` (same)
- `dial.test.ts` in both (+2 tests each: phone on .245/.244, phone on router)
- Pro only: `RemoteControlScreen.tsx`, `ToolsScreen.tsx`,
  `DeviceConnectionScreen.tsx`, `connection/ConnectionSection.tsx`,
  `connection/WifiPanel.tsx`, `connection/ConnectionCard.tsx` (copied from
  Remote), `theme/palette.ts`, `theme/accent.ts`, `theme/chrome.ts` (new)
- This file. No git commit made.
