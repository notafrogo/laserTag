#ifndef IR_CODE_H
#define IR_CODE_H

/* The IR shot message: packing, timing and decoding. Plain C, no Zephyr, so
 * tests/ir runs it on a laptop. pcb/gun-spec.md §4 is the design.
 *
 * ---- Message (16 bits) ----
 *   bits 15..11  shooter      player ID 1-31
 *   bits 10..8   shot number  the same for the three messages of one shot
 *   bits  7..6   kind         IR_HIT_1, IR_HIT_2, IR_NEAR_MISS
 *   bits  5..0   CRC-6        over the 16-bit game ID, then the 10 bits above
 *
 * ---- Pairing (24 bits) ----
 *   bits 23..8   the gun's Bluetooth address, bytes [1] and [0]
 *   bits  7..0   CRC-8 over those 16 bits
 *
 * ---- On the wire, in carrier cycles ----
 * Start: IR on for start_on, off until start_on + start_off. Then one pulse
 * per symbol plus a closing pulse, each `mark` long. The time from the start
 * of one pulse to the start of the next carries 2 bits, Gray coded, so a
 * pulse timed one step off flips only one bit:
 *   step[0] = 00, step[1] = 01, step[2] = 11, step[3] = 10
 * Bits go out from the top. A hit message has 8 symbols, pairing 12: the
 * length tells them apart. The receiver only times pulse starts, since the
 * sensor stretches pulses.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IR_HIT_1        0
#define IR_HIT_2        1
#define IR_NEAR_MISS    2

#define IR_MSG_BITS     16
#define IR_PAIR_BITS    24
#define IR_MSG_SYMBOLS  (IR_MSG_BITS / 2)
#define IR_PAIR_SYMBOLS (IR_PAIR_BITS / 2)
#define IR_MAX_SHOOTER  31

/* Messages of one shot are this far apart, in carrier cycles (~1 ms). */
#define IR_SHOT_GAP_CYCLES  58

struct ir_profile {
    uint32_t carrier_hz;
    uint8_t  start_on;
    uint8_t  start_off;
    uint8_t  mark;
    uint8_t  step[4];
};

/* TSDP34356: 57.6 kHz, 8-cycle pulses. ~4.8 ms a message. */
extern const struct ir_profile ir_profile_57k6;
/* TSOP38238 fallback: 38 kHz, 10-cycle pulses. ~8 ms a message. */
extern const struct ir_profile ir_profile_38k;

struct ir_msg {
    uint8_t shooter;    /* 1..31 */
    uint8_t shot;       /* 0..7 */
    uint8_t kind;       /* IR_HIT_1, IR_HIT_2, IR_NEAR_MISS */
};

uint16_t ir_msg_pack(const struct ir_msg *msg, uint16_t game_id);
/* False if the CRC fails (another game, or a corrupted message). */
bool ir_msg_unpack(uint16_t word, uint16_t game_id, struct ir_msg *out);
/* The 16-bit game ID for the CRC: 0 outside a match. */
uint16_t ir_game_id(uint32_t lobby_code);

uint32_t ir_pair_pack(uint16_t addr_lsbs);
bool ir_pair_unpack(uint32_t word, uint16_t *addr_lsbs);

/* ---- Sending ----
 * A transmission is a list of IR-on runs. Each element is one pulse: `on`
 * cycles with the LED at `level` (1-4), then `off` cycles dark. */
struct ir_pulse {
    uint16_t on;
    uint16_t off;
    uint8_t  level;
};

#define IR_PULSES_PER_MSG   (1 + IR_MSG_SYMBOLS + 1)
#define IR_PULSES_PER_PAIR  (1 + IR_PAIR_SYMBOLS + 1)
#define IR_PULSES_PER_SHOT  (3 * IR_PULSES_PER_MSG)

/* One message of `nbits` (16 or 24) at `level`, appended at out[0..]. The
 * last pulse's `off` is 0; the caller sets the gap to what follows. Returns
 * the number of pulses written, or 0 if `max` is too small. */
size_t ir_encode(const struct ir_profile *prof, uint32_t word, uint8_t nbits,
                 uint8_t level, struct ir_pulse *out, size_t max);

/* A whole shot: hit, hit, near miss, 1 ms apart. The hit messages go out at
 * `hit_level` (1-3) and the near miss one level higher. */
size_t ir_encode_shot(const struct ir_profile *prof, uint8_t shooter, uint8_t shot,
                      uint16_t game_id, uint8_t hit_level,
                      struct ir_pulse *out, size_t max);

uint32_t ir_pulses_cycles(const struct ir_pulse *p, size_t n);

/* ---- Receiving ----
 * One decoder per sensor. Feed it the time of every pulse start (the
 * sensor's output going active), in microseconds from a free-running timer.
 * Wrap-around is fine. */
struct ir_frame {
    uint8_t  nbits;     /* 16 or 24 */
    uint32_t word;
    uint32_t end_us;    /* start of the closing pulse */
};

struct ir_decoder {
    /* Limits in µs, worked out from the profile. */
    uint32_t sync_min, sync_max;
    uint32_t sym_min, sym_bound[3], sym_max;
    uint32_t idle_us;
    /* State */
    bool     have_last;
    bool     synced;
    uint32_t last_us;
    uint8_t  nsym;
    uint32_t bits;
    uint32_t errors;    /* pulses that broke a message in progress */
};

void ir_decoder_init(struct ir_decoder *d, const struct ir_profile *prof);
/* Returns true and fills `out` when this pulse ended a message. */
bool ir_decoder_pulse(struct ir_decoder *d, uint32_t t_us, struct ir_frame *out);
/* Call when no pulse has come for a while. Returns true and fills `out` if
 * the silence ended a message. Safe to call at any time. */
bool ir_decoder_idle(struct ir_decoder *d, uint32_t now_us, struct ir_frame *out);

#endif /* IR_CODE_H */
