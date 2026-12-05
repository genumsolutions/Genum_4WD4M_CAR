# TODO — Genum_4WD4M_CAR

## 2026-12-05 3.0.8 speed-ramp retarget — DEVICE (3.0.8 flashed, rows pending)

- Firmware marker is 3.0.8 (`6f3dd0d`). `L298NControl::setSpeed()` applies a sub-5%
  change directly when no ramp is in flight, and only retargets an in-flight ramp
  from the current duty when the change is significant; repeated speed echoes no
  longer restart the ramp and produce residue motion. Shared with 2WD1M 3.0.8.
  This car has no steering servo, so the 2WD1M boot-sequencing half does not apply.
- Source gates pass (firmware contract 0 failures, webpage JS PASS) and Arduino CI
  is green on `9e016f1`.
- Build: the local `arduino-cli` build passed (1,832,754 B flash / 79,380 B RAM).
  The 2026-12-02 22:54 3.0.6-era binary that used to sit in `.build/`
  (1,832,896 B, SHA-256 `5f792554…961cc98`) is now in `.build-backup/`.
- **Flash-ready image (2026-12-05).** CI publishes the compiled image: run
  `47491388603` at `8371318` uploaded `4WD4M-firmware-8371318…` (90-day
  retention) on arduino-cli 1.6.0 / core 4.0.0 / Huge APP. Application 1,900,112 B
  (1,899,958 B of a 3,145,728 B slot, 60%), RAM 81,408 B (24%). App SHA-256
  `017810f7dadd21e72546424f0544cbfa3565c52f19ab0f4be6dbc76fc919dc65`, merged
  `78880bb7…25f66c3cc`. Staged in `.build/`. The upload already on the car is a
  workstation build, so reflashing this artifact is what makes the next session
  hash-checked.
- **Flashed 2026-12-05 (owner report).** 3.0.6 was never flashed (see the blocked
  attempt below), so 3.0.8 is the first image this board received after 3.0.0, and
  the OLED reports `3.0.8`. Only the version is confirmed: no `/status` capture,
  reset reason or crash count came with it, and no behaviour row has been run
  (F-61).
- Next: 307-2 (`/status` agrees with the OLED), 307-3 (speed echo does not restart
  the ramp), then the U-144 handoff rows — separately from the 2WD1M.

## 2026-12-01 bench round — WIP (3.0.6 source, unflashed)

Owner flashed 3.0.0 on both cars and saw no change; that is correct — since the tree restore the
only source diff is the `FW_VERSION` string (`git diff 46bfb97..HEAD -- '*.cpp' '*.h' '*.ino'` is
`Config.h` only). Assessment, evidence and the requirement register:
`../../organize/todo/2026-12-01-link-round.md`; new invariants 16–21 in `FAILSAFE.md`.

Bench findings this round: (1) the own hotspot is visible but the phone cannot join; (2) over
Bluetooth the car shows connected while the app never sees a link and controls stay locked;
(3) neither side notices a disconnect; (4) the two trees must stay one codebase.

Root cause in this tree: `BluetoothComm::connected()` proved liveness only through a successful
write, so an attached-but-dead socket reported connected forever, parked the AP and pinned LINKCAP
at 0. **Fixed in source (3.0.1):** the window opens at attachment and is fed by a byte in either
direction (`BT_SPP_STALL_MS`, 6 s); one final STATE is sent on the loss edge; `LINK_OWNER_HOLD_MS`
is 250 ms; and `markFirmwareVersion()` no longer erases the saved router on a version change.
Compiled clean. Status stays `WIP` until flashed and confirmed on the car (F-61).

### 3.0.6 update (2026-12-02)

- Firmware marker is 3.0.6 in `Config.h`; source contracts, webpage JS and
  syntax gates pass locally, and GitHub Arduino CI run `46734060909` passed
  for commit `b483e77`.
- 3.0.6 has NOT been flashed to this car. The reconnect-admission fix is in
  source only, so all device rows remain unproven (F-61).
- Next: flash 3.0.6, confirm `/status` and OLED read 3.0.6, then run the
  BT/Wi-Fi handoff, reconnect and fail-safe rows separately from the 2WD1M.
  Do not infer this car's behavior from the 2WD1M bench.
- Flash-ready cold build (core 4.0.0 / Huge APP) on 2026-12-02:
  1,832,622 B program storage (58%), 79,388 B RAM (24%). Application SHA-256
  `69c5157c1a8207b986b281c3f52d4061d847c79f04d11fc83c92a305576057dd`;
  merged image SHA-256
  `5687d79eda945b2027926d73ec3f6f8943d04e24d4c4033024f7a94e8a002b7b`.
  Artifacts are in `.build/` (gitignored, local).

### 2026-12-04 flash attempt — BLOCKED (no board)

- `arduino-cli board list` and `serial.tools.list_ports` both report no device, so
  3.0.6 was NOT uploaded. No device row is proven (F-61).
- Current on-disk `.build/Genum_4WD4M_CAR.ino.bin`: 1,832,896 B, SHA-256
  `5f79255488ce46c10b3d1aa91dc83c830b9a34c2c631ad57e94fb02d2961cc98`; merged
  SHA-256 `e4957e05eeb0e556410f998df64028f004cfdc1ed6152a2c8de475f57ab3e001`.
  The 2026-12-02 value `69c5157c…` is superseded: the image was rebuilt after the
  `LINK;DROP` commits and contains `3.0.6` + `LINK;DROPPED`.
- The binary (22:54) predates the uncommitted `L298NControl.cpp` edit (23:43), so
  it does not include that change. Resolve the edit before any rebuild; record the
  new hash if the image changes.
- Source gates on the current tree: firmware contract 0 failures, webpage JS PASS,
  `FW_VERSION` is 3.0.6.
- Next: connect the board, confirm its port/MAC, flash application-only at 115200,
  confirm `/status` and the OLED read 3.0.6, then run the U-144 handoff rows.

## 2026-11-27 U-143 — WIP (not flashed)

Owner audit round, both cars. Findings and evidence live in
`../../organize/todo/2026-11-27-owner-audit.md`. Two defects fixed in this tree (1.3.23):

- **U-143a** `FACTORY;RESET` now resets the live webpage setting (`pageOff_ = false`).
The wipe removed the NVS key but left the RAM flag, so a muted page stayed muted
until the next power cycle — one setting that did not return to its default.
- **U-143b** the boot OLED join row now requires `bootAutojoin_`: with "remember
last router" OFF the panel shows the own hotspot instead of naming a saved router
the car is deliberately not joining.

**U-144 (same day, 1.3.24):** residue pass only — stale `BT ↔ SERVER` header, the
retired `ESP_CLI` page note, the auto-join-OFF claim in the wipe comment, a
duplicate `<pgmspace.h>` include, and a wrong `BT` in the boot-defaults log. No
behaviour change.

Gates: contract 0 failures, webpage-js all PASS, syntax 9/9, real compile
1,899,054 B flash / 81,416 B RAM with 0 warnings. Flash + device round still owed,
so this stays `WIP`.

## 2026-11-26 device round — OPEN

First on-car test of 4.0.0. The cross-repo queue is `../organize/todo/2026-11-26-device-test.md`:
T3 (disconnect state/OLED — `WIP` in both trees 2026-11-26), T4 (boot to last router), T9 (state
survives power cycle), T10 (reset also clears the DB — firmware half done with T3), T6 (motor
lag/jitter), T7 (page D-pad position — code done, unflashed), T5 (port every fix to the 2WD1M
tree). T4 will trip the `boot-hop-off` gates on purpose; update the gate literals with the new
requirement instead of deleting the rule.

**T3 as landed here:** `ModeManager::resetHeldDriveState()` is the single definition of "back to
boot defaults" for held drive state, called by `onLinkLost()` (the `isConnectedNow()` true→false
edge in `checkFailsafe()`) and by `factoryResetState()` (`FACTORY;RESET`). Speed drops to
`MIN_SPEED`, the drive is stopped in the same loop (`runsAutonomous` exempt, like the failsafe),
and the panel repaints idle in that tick without waiting for the 1 s broadcast or asking
`hasWsClients()`. Code only — **not flashed**, so the acceptance in the detail file is unproven.

**T4 as landed here:** `loadStoredWifi()` defaults `boot_autojoin` to **true**, `FACTORY;RESET`
restores that default (and still cannot hop — the wipe clears `storedSsid_`), and the boot-join
OLED row now shows `AP:<ssid>,joining <n>s`. The gate literal, the companion page check and
mutants M127–M129 were inverted with the code (rule id `boot-hop-off` kept so the mutants still
resolve).

**T10 as landed here:** `FACTORY;RESET` now reaches `ModeManager::factoryResetState()` from the
`.ino` system hook (keyed on the `FACTORY;CLEARED` reply) so the panel and RAM land on defaults in
the same tick. **Not flashed.**

## Phase 0 — repo baseline + rename (2026-09-28) — DONE
- [x] **P0-1** fresh copy from donor 1.8.4 (`d0bf8c0`) via `git archive` — no `.git/`, no
      `secrets.h`, no `build/`, donor TRACKS not carried
- [x] **P0-2** rename: `Genum_4WD4M_CAR.ino` · FW_NAME `4WD4M Car` · FW_VERSION `1.0.0` ·
      BT `4WD CAR` · AP `4WDCar_Wifi` · AP subnet 192.168.245.1/24 · CI workflow name ·
      header comments · `storyboard.md` · `secrets.h.example` · `.gitignore`
- [x] **P0-3** fresh `Readme.md` (v2 architecture, identity table, donor lineage)
- [x] **P0-4** `TRACKS/` skeleton (this folder)
- [x] **P0-5** rename sweep CLEAN (grep: zero `Genum_WIRELESS_CAR`/`WirelessCar_Wifi`/
      `WIRELESS CAR`/`192.168.244` outside storyboard history notes)
- [x] **P0-6** git init + baseline commit **`ac1a9c8`** (main, root commit; 30 files; secrets.h
      NOT tracked — verified)
- [x] **P0-7** Gate G0: **PASSED twice** — local `arduino-cli` (huge_app) **1,742,066 B (55%) /
      69,516 B (21%) RAM** + CI run `36376315823` **GREEN: 1,742,018 B (55%)** (run
      `36376298563` failed on the root commit — deltas-report needs a parent; one-time
      fresh-repo artifact, recorded here so it never reads as a regression)

## Phase 1 — v2 re-architecture — DONE 2026-09-28 (commit `a48705e`, CI GREEN)
- [x] **P1-1** drive 4WD4M over BOTH transports: the WIRE source already passed the drive gate;
      the real blocker was transport ROUTING — fixed by permanent wiring (comm_ = web,
      auxComm_ = BT, no mode-based swap) + unconditional `handle()` + always-on servers.
      Queued web lines now drain as WIRE source (was default-source echo).
- [x] **P1-2** `WebServerComm::beginAlwaysOn()` — AP + HTTP :80 + WS :81 up at boot, never
      stopped; `handle()` unconditional; WIFICFG stores + rejoins WITHOUT switching modes;
      own-AP reserved entry always listed; `connected()` transport-honest (WS clients or
      joined STA — broadcasting AP alone is not a link).
- [x] **P1-3** `ESP_SER`/`ESP_CLI` → CS in the registry (CAPS announces; tokens still toggle,
      car renders COMING SOON, WiFi truth rides extraInfo_ on those frames).
- [x] **P1-4** setup commands over AP WS: works via WS → `handleCommand(…, WIRE)` → system
      hook (was already valid; verified + kept; `REQ_STATE`/`REQ_NETW` broadcast live).
- [x] **P1-5** failsafe/safe-stop unchanged (2 s silence, `S`/`SPD0`/`ESTOP` universal,
      link-loss safe-stop now correct on BOTH transports — `isConnectedNow()` = any link up);
      boot restore REFUSES retired (CS) modes → donor-NVS ESP_SER state cannot boot the
      refit testbed into a stub. Boot splash v1.0.0 verify = device round T0.
- [x] **P1-6** compile size: local **1,742,162 B (55%) / 69,516 B (21%)** · CI run
      `36377627226` **1,742,098 B (55%)** — +64 B over baseline for the whole v2 change.

## Phase 2 — app integration (BLOCKED on Phase 1; app repo, OTA-safe steps)
See `guide/PLAN-2026-09-28-4WD4M-CAR-REFERENCE-DESIGN.md` § Phase 2.

## Phase 3 — device verification round (BLOCKED on Phase 1 + bench)
See `TRACKS/DEVICE-TESTS.md` round 1.

## Phase U-96 follow-up — 2026-10-06 — DONE
- [x] **U-96a** fix the BROKEN BUILD: `WRITE_PERI_REG` on a brownout symbol that does not
      exist on core 3.3.x (`Genum_4WD4M_CAR.ino`). Two commits in a row had guessed a symbol
      wrong (`c3c29e6` then `d34b52c`); neither built. Removed — see FAILSAFE #12 for why it
      cannot be done, and why the old comment's polarity was inverted.
- [x] **U-96b** `#error` guard pinning `CONFIG_ESP_BROWNOUT_DET_LVL == 0`, so a future core
      bump that changes the default fails the BUILD instead of silently reintroducing
      spurious resets.
- [x] **U-96c** close the gate blind spot: `tools/check-firmware-syntax.ps1` now sweeps the
      `.ino` (was `-Filter *.cpp`) and **refuses to pass if it finds no `.ino`**. Proven to
      fail on a deliberately broken sketch, not merely to pass — see FAILSAFE #13.
- [x] **U-96d** app: surface the U-95 restart record. The car already sent
      `reset_reason`/`boot_count`/`crash_count`/`last_crash_phase`/`last_crash_heap` on
      `/status`; the app parsed `free_heap` from the same object and dropped these. Now
      parsed + shown as a "Restarts" row. **No firmware change was needed** — this was
      purely an app-side blind spot.
- [x] **U-96e** OWNER: flash main and confirm. Gates green / builds green on your toolchain. (Local gates: syntax 10/10, mutate-gates PASS, webpage-js PASS, relay-contract PASS - 2026-10-08)
- [x] **U-96f** align core versions: the local gate runs **3.3.12**; `arduino-ci.yml` pins
      **3.3.11**. They are not proving the same thing. Low risk, worth settling.
- [ ] **U-96g** the reset LOOP itself is still uncured. U-95 made it *observable*, nothing
      more. First read after flash: `/status` → restart record, or the app's Restarts row.
      If `crash_count` is climbing, `reset_reason` + `last_crash_phase` name the culprit —
      `http-root` and `relay-tls` are the two known suspects.
- [ ] **U-96h** `RELAYCFG` has ZERO app surface (firmware U-94 Phase 2 has it; the app has no
      hit for the string). Deliberate today — the `armed-handshake` gate blocks the relay by
      design until the relay service is deployed + `RELAY_HOST` is set. **Do not unblock it.**
- [x] **U-96i** the version handshake now exists, both repos (2026-10-11). The car's `/status`
      carries `"fw":"<FW_VERSION>"` (`3168cac`, pinned by the `status-fw` gate rule + mutants
      M66/M67 — the slot must exist AND be fed from FW_VERSION in its argument position). The
      app parses it into `telemetry.fwVersion`, passes it to `syncCrashReport` (the fleet
      table's `fw_version` was previously always `""`), and the `statusJson.fw` mislabel that
      carried the BOARD ID is fixed (`25e72a9`). The bundled catalog row is now a commented
      model fact (1.2.4), not a claim about a live car. Source-level only — F-61; the
      handshake is proven by gates, not by a device. NOTE: pre-1.2.5 cars send no `fw`, so
      the app treats absent as unknown until the owner flashes.

## Sweep — scan removed from the car's own page (2026-10-09) — DONE
- [x] **owner** the car's own page no longer offers a scan. The network table, its Scan
      button, the `lastScanSig` diff gate and both `.nets` CSS blocks (portrait + the
      landscape seam move) are gone (`78b15e9`, `fb218dc`, and this sweep). The router
      dropdown is now the page's only network control; the saved-router registry, the
      protocol and the app's scan are untouched.
- [x] **gate** `page-net-table` is retired. `page-router-dropdown` was vacuous (its only
      assertion was `rSel` truthy, and the sandbox manufactures an element for any id), so
      it now asserts the dropdown's markup and the wired commands against the page source:
      `ROUTERS;USE` on select, `WIFICFG` save on Add, `ROUTERS;DEL` on Delete, and the two
      `__add__`/`__delete__` option branches.
- [x] **harness** the five orphans left by the scan removal (M56-M62, still labelled
      `page-net-table`) are re-aimed at `page-router-dropdown`; the full harness runs green.
- [x] **OLED** the dead `modeHasDash` member (dangling since the drive-dashboard assignment
      was dropped) is removed. The unreachable ESP_SER drawing block is retained; the file
      header comment was corrected to say "retained", matching the in-code note.
- [x] **decision** the app still sends `ROUTERS;SCAN`; the page keeps the
      `STARTED`/`BUSY`/`CANCELLED` reply notes so a scan the app fires is still narrated on
      the page. Firmware scan is unchanged.
