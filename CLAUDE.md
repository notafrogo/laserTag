# CLAUDE.md

nRF52840 Zephyr firmware for a laser-tag system. Two binaries:

- `emitter/` — the gun (`LT-E-XXXX`). BLE peripheral to the phone, BLE central to the vest, IR transmitter, Coded PHY mesh node. Owns all game state and decides every hit.
- `reciever/` (sic) — the vest (`LT-V-XXXX`). BLE peripheral to the emitter, VS1838B IR receiver. Passes every IR message it hears to the gun and decides nothing.
- `common/` — plain C with no Zephyr calls, except `ir_hw.c`:
  - `protocol.h`: phone and vest protocol
  - `mesh_core.[ch]`: the mesh protocol
  - `ir_code.[ch]`: the 16-bit IR message, encode and decode (pcb/gun-spec.md §4)
  - `shot_judge.[ch]`: hit or near miss, from the messages of one shot
  - `weapons.h`: weapon table; `gesture.[ch]`: tap to reload and twist, from the accelerometer
  - `ir_hw.[ch]`: IR on the chip, with nrfx (PWM + EasyDMA to send, GPIOTE + PPI + TIMER to time pulses). Pins come from the overlay's `zephyr,user` node; see the header
- `tests/mesh/` — runs `mesh_core.c` on the Mac with simulated guns: `make -C tests/mesh`.
- `tests/ir/` — IR message, judge, tap/twist, and `ir_hw.c` against stand-in nrfx functions: `make -C tests/ir`.
- `tests/compile/check.sh` — compiles the gun, vest, IR layer and bench program against stand-in Zephyr headers (`stubs/`). Not a build; run it after any Zephyr-side change. Add a declaration to `stubs/` when new code uses one.
- `bench/ir_bench/` — test program for pcb/ir-bench-test.md. Shell commands, both send and listen.

The iOS app is a separate git repo, checked out at `../IOS/`, with its own `CLAUDE.md`.

## Critical: keep the iOS app in sync

If a change affects the phone↔emitter BLE interface and the app-side work isn't obvious from the diff, add a `### PENDING` entry to `IOS_SYNC.md` **in the same firmware commit**. That file has the entry format and says when a note is needed.

The interface is:
- `common/include/protocol.h` — `CMD_*` / `RSP_*` opcodes and payloads
- `emitter/src/ble_phone.{c,h}` — GATT services and characteristics
- `emitter/src/main.c::on_phone_rx` — command semantics

IR, vest↔emitter BLE, LED, build and scanner changes don't need a note. Neither do changes to the frames guns send each other, but the mesh messages a gun hands its phone (opcode `0x05`, built in `mesh_core.c::phone_emit`) are part of the interface.

## Build & flash

The board is **`promicro_nrf52840`**, not the nRF52840 DK. It has no usable on-board J-Link; SWD means probing castellated pads.

```bash
cd emitter/    # or reciever/
west build -b promicro_nrf52840 -p
```

Always pass `-p` after changing `app.overlay` or `prj.conf`; otherwise the edits may not be picked up.

- **UF2:** double-tap reset, then drop `build/zephyr/zephyr.uf2` on the drive. This **cannot erase NVS**.
- **SWD (external J-Link):** `west flash --erase` also wipes NVS.

Because UF2 can't clear NVS, the vest deliberately forgets its pairing on every boot. Don't "fix" this by adding `settings_load()`; see the comment in `reciever/src/main.c::main()`.

## Vest pairing

The phone sends `CMD_ENTER_PAIRING`. While the trigger is held, the emitter sends **IR** frames carrying the low 2 bytes of its BLE address. The vest then accepts a BLE connection only from a matching address. §6 of the firmware spec in the iOS repo describes an older BLE-broadcast design; ignore it.

- Pairing is a flag in the emitter, not an `emitter_state`, so re-pairing can't end a match.
- The vest advertises the low 2 address bytes of the gun it wants (`VEST_AD_*` in `protocol.h`), and a gun connects only to a vest that names it. Flash both together: an old vest won't link to a new gun.
- During a game the emitter repeats its full state to the vest every second, so vest commands must be safe to receive again.

## Protocol rules

- Multi-byte fields are little-endian. Read and write them with `sys_get_le*` / `sys_put_le*`, never by casting a buffer to a struct.
- Use `PLOG_INF/WRN/ERR` (`ble_phone.h`) for logs that should reach the phone. Use them sparingly in latency-sensitive windows such as vest GATT discovery: a full TX queue can make iOS drop the link.
- Mesh frames are told apart by the sending gun's Bluetooth address, boot ID and sequence number, not by player ID. The lobby host's gun hands out player IDs; a joiner has none until the host's roster lists its address.
- Mesh messages repeat the sender's current state (counters, not events). When adding one, make it safe to receive twice and safe to miss.

## Mesh

The frame format and rules are at the top of `common/include/mesh_core.h`. `emitter/src/mesh.c` only does the radio, timers and locking.

- Never wait for Bluetooth while holding the mesh lock. Received frames are handled on the system workqueue, and every phone message goes through the queue in `ble_phone.c`, which only that workqueue empties. Don't call `bt_gatt_notify` from anywhere else.
- The scanner shares the radio between the mesh (Coded) and the vest search (1M): 80/20 with no vest linked, mesh only once one is. Call `mesh_start_scanner` whenever the vest link changes.

- Change protocol behaviour in `mesh_core.c` and run `make -C tests/mesh` before building. Add a test there for anything new.
- The phone still gets mesh messages in the older 6-byte-header format, including hit, death and respawn events that guns no longer send each other: the gun works them out from other guns' state.
- Timing constants (`MESH_*_MS` in `mesh_core.h`) were tuned in the simulator, not on hardware.

## Power limits

The Pro Micro regulator is borderline with two BLE connections, the mesh scanner and the IR LED all active. Symptoms are gradual rail droop, missed supervision packets and drops mid-pairing. Keep these mitigations:

- `pwm0` is disabled in both overlays (the board file binds it to the P0.15 LED). The IR uses `pwm1` (gun) and `timer2` (vest), which must stay disabled in devicetree because `ir_hw.c` drives them through nrfx.
- IR pairing frames stop as soon as `ble_vest_link_up()` is true.
- The mesh scanner stays paused from vest connect until `on_vest_gatt_ready`.

Test on hardware before pushing anything that adds concurrent activity: more notifications, faster timers or higher TX power.

## Status notes

- The multiplayer lobby/join/start flow has never run on hardware. Mesh v2 (2026-12-26) has only run in the simulator; `mesh.c` and `main.c` were compile-checked against stand-in headers, not built with the SDK.
- With Nordic's SoftDevice Controller, check on the first two-gun test that a 120-byte mesh frame is received in one piece (see the note in `emitter/prj.conf`).
- The every-32nd-advert `scan_recv` log is a deliberate diagnostic. Leave it unless it gets noisy in a real game.
- The IR rewrite (2026-12-28) has only run in `tests/ir`; the Zephyr side was compile-checked against stand-in headers, not built with the SDK. The prototype overlays use 38 kHz to match the VS1838B; whether that sensor accepts the short 10-cycle pulses is for the bench test. Gun and vest must be flashed together.
- The host's gun ends the match at the time or score limit (`mesh_core_set_limits`) and sends the result to every gun and phone.
