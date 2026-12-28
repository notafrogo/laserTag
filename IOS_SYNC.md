# iOS App Sync Notes

This file is the explicit channel between firmware changes here and
the iOS app, a separate git repo checked out at `../IOS/`. The Claude
"firmware → app sync" routine reads it **first**, processes any
`### PENDING` entries, then falls back to git-log heuristics for
anything not explicitly noted.

Use this file whenever a firmware change needs the app to do something
the routine couldn't reliably figure out from diffs alone:

- New opcodes whose UX implications aren't obvious from the bytes
- New files / views the app needs
- Semantic changes (existing opcode now means something different)
- Multi-file orchestration ("when X happens, do Y, Z, and W")
- Payload-shape changes that need careful migration on the app side

Mechanically-obvious changes (e.g. you added `CMD_FOO = 0x21` and the
serialize path is right next to the existing enum) don't need a note —
the routine will pick those up from the git log on its own.

---

## Workflow

1. **When making a firmware change that affects iOS**, add a `### PENDING`
   subsection under `## Pending` below. Format below.
2. **Commit the firmware change including this note in the same commit.**
   That way the SHA-to-note mapping is unambiguous.
3. **Run the sync routine.** It will:
   - Read each `### PENDING` entry in order
   - Apply the iOS changes
   - Replace each processed entry with one line under `## Applied`: date,
     firmware SHA, iOS SHA, summary. Details belong in the commit message;
     lasting gotchas belong in the relevant `CLAUDE.md`
   - Commit and push both repos
4. **If the routine hits ambiguity it can't resolve** (e.g. you said "add
   a screen for X" but X is underspecified), it stops and reports
   instead of guessing. Fix the note, re-run.

## Pending-entry format

```
### PENDING <one-line summary>

**Firmware:** <sha or branch>
**Why:** <short rationale — what protocol change drove this>

**iOS changes:**
- File: laserTag/<File>.swift
  - <bullet of exact change>
  - <another bullet>
- File: laserTag/<NewFile>.swift (new)
  - <what it does>
- Wire into: <DashboardView tab / sheet / NavigationStack entry / etc.>

**Notes / gotchas:**
- <anything subtle the routine should know>
```

Keep it terse — file paths and changes, not paragraphs. The routine has
access to both repos so it can look things up.

---

## Pending

_None._

---

## Applied

Newest first. For full notes on these entries, run `git show 5acc573:IOS_SYNC.md`.

- 2026-12-28: firmware branch `mesh-v2` (IR rewrite) → iOS `041c512` — GAME_END carries the winning team in payload[1] (0xFF = draw) and the host's gun ends matches at the limits; the phone ends one itself only if no result arrives within 15 s. `CMD_SET_WEAPON` (0x20: weapon_id) with a lobby picker, resent when the gun reconnects. `RSP_NEAR_MISS` (0xA2: shooter_id) plays a whizz on the phone. The match config ends with a flags byte after the boundary, bit 0 = outdoor.
- 2026-12-26: firmware branch `mesh-v2` → iOS `3b9a07f` — `RSP_PLAYER_ID` (0x9C: player_id, team_id) tells a joiner's phone the ID the host's gun assigned, before the first roster; the `player_id` in `CMD_BROADCAST_LOBBY_JOIN` is ignored. Forwarded `0x05` mesh messages keep their layout, but the scoreboard message is gone and player-state messages carry real kill counts. The gun refuses a match config over 237 bytes (no `RSP_GAME_CFG_ACK`).
- 2026-12-26: firmware branch `mesh-v2` → iOS `3b9a07f` — the match config (`CMD_BROADCAST_GAME_CFG` and the forwarded `GAME_START`) now has name length 0 for every player, so the largest match is 203 bytes. The layout is unchanged; joiners take names from the lobby roster.
- 2026-12-26: firmware branch `mesh-v2` → iOS `3b9a07f` — `CMD_EXIT_PAIRING` (0x1F, no payload, no ack); the gun respawns itself in a match and sends `RSP_RESPAWN_ACK`; when a phone subscribes, the gun re-sends vest status and, in a match, `RSP_START_ACK` + state.
- 2026-05-28: firmware `6bb6a9d` → iOS `0f893e9` — debug overlay, `CMD_DEBUG_FIRE` / `CMD_DEBUG_HIT`
- 2026-05-28: firmware `cc9f143` → iOS `44e300f` — multiplayer lobby/join/start wiring
- 2026-05-26: firmware `81eb927` (iOS-only) → iOS `42c52ea` — training mode magazine size
- 2026-05-26: firmware `1ed47b6`, `ccdbdcd` (iOS-only) → iOS `b792f21` — training mode: Target Practice, Reaction Time
- 2026-05-26: firmware `9d511b2` (iOS-only) → iOS `72284ef` — vest-disconnect banner fix
- 2026-05-25: firmware `d683f9f` → iOS `147b4b5` — `RSP_LOG` (0x9B) and log viewer
