/* IR shot message. Plain C, no Zephyr: see ir_code.h. */

#include "ir_code.h"

#include <string.h>

/* x^6 + x^5 + x^3 + x^2 + x + 1 (CRC-6/GSM). For 10 data bits it catches
 * every error of 1, 2 or 3 bits; checked by tests/ir. */
#define CRC6_POLY   0x2F
#define CRC8_POLY   0x07

/* The start gap of the 38 kHz profile is longer than the 57.6 kHz one so it
 * can't be mistaken for its longest step (40 cycles). */
const struct ir_profile ir_profile_57k6 = {
    .carrier_hz = 57600, .start_on = 16, .start_off = 32, .mark = 8,
    .step = { 20, 25, 30, 35 },
};

const struct ir_profile ir_profile_38k = {
    .carrier_hz = 38000, .start_on = 16, .start_off = 36, .mark = 10,
    .step = { 22, 28, 34, 40 },
};

/* Gray code: symbol value -> step index, and back. */
static const uint8_t sym_to_step[4] = { 0, 1, 3, 2 };
static const uint8_t step_to_sym[4] = { 0, 1, 3, 2 };

/* ===== Error checks ===== */

/* Shift `nbits` of `value`, top bit first, through a CRC register. */
static uint32_t crc_bits(uint32_t crc, uint8_t width, uint32_t poly,
                         uint32_t value, uint8_t nbits)
{
    uint32_t top = 1u << (width - 1);
    uint32_t mask = (1u << width) - 1;

    for (int i = nbits - 1; i >= 0; i--) {
        uint32_t fb = ((crc & top) ? 1u : 0u) ^ ((value >> i) & 1u);

        crc = (crc << 1) & mask;
        if (fb) {
            crc ^= poly;
        }
    }
    return crc;
}

static uint8_t msg_crc(uint16_t data10, uint16_t game_id)
{
    uint32_t crc = crc_bits(0, 6, CRC6_POLY, game_id, 16);

    return (uint8_t)crc_bits(crc, 6, CRC6_POLY, data10, 10);
}

uint16_t ir_msg_pack(const struct ir_msg *msg, uint16_t game_id)
{
    uint16_t data10 = (uint16_t)(((msg->shooter & 0x1F) << 5) |
                                 ((msg->shot & 0x07) << 2) | (msg->kind & 0x03));

    return (uint16_t)((data10 << 6) | msg_crc(data10, game_id));
}

bool ir_msg_unpack(uint16_t word, uint16_t game_id, struct ir_msg *out)
{
    uint16_t data10 = word >> 6;

    if ((word & 0x3F) != msg_crc(data10, game_id)) {
        return false;
    }
    out->shooter = (uint8_t)(data10 >> 5);
    out->shot = (uint8_t)((data10 >> 2) & 0x07);
    out->kind = (uint8_t)(data10 & 0x03);
    return out->shooter != 0 && out->kind <= IR_NEAR_MISS;
}

uint16_t ir_game_id(uint32_t lobby_code)
{
    return (uint16_t)(lobby_code ^ (lobby_code >> 16));
}

uint32_t ir_pair_pack(uint16_t addr_lsbs)
{
    uint16_t v = (uint16_t)((addr_lsbs >> 8) | (addr_lsbs << 8));  /* [1] then [0] */

    return ((uint32_t)v << 8) | crc_bits(0, 8, CRC8_POLY, v, 16);
}

bool ir_pair_unpack(uint32_t word, uint16_t *addr_lsbs)
{
    uint16_t v = (uint16_t)(word >> 8);

    if ((word & 0xFF) != crc_bits(0, 8, CRC8_POLY, v, 16)) {
        return false;
    }
    *addr_lsbs = (uint16_t)((v >> 8) | (v << 8));
    return true;
}

/* ===== Sending ===== */

size_t ir_encode(const struct ir_profile *prof, uint32_t word, uint8_t nbits,
                 uint8_t level, struct ir_pulse *out, size_t max)
{
    uint8_t nsym = nbits / 2;
    size_t n = 0;

    if (max < (size_t)nsym + 2) {
        return 0;
    }
    out[n++] = (struct ir_pulse){ prof->start_on, prof->start_off, level };
    for (int i = nsym - 1; i >= 0; i--) {
        uint8_t sym = (word >> (2 * i)) & 0x03;
        uint8_t step = prof->step[sym_to_step[sym]];

        out[n++] = (struct ir_pulse){ prof->mark, (uint16_t)(step - prof->mark), level };
    }
    out[n++] = (struct ir_pulse){ prof->mark, 0, level };
    return n;
}

size_t ir_encode_shot(const struct ir_profile *prof, uint8_t shooter, uint8_t shot,
                      uint16_t game_id, uint8_t hit_level,
                      struct ir_pulse *out, size_t max)
{
    static const uint8_t kinds[3] = { IR_HIT_1, IR_HIT_2, IR_NEAR_MISS };
    size_t n = 0;

    for (int i = 0; i < 3; i++) {
        struct ir_msg m = { shooter, shot, kinds[i] };
        uint8_t level = kinds[i] == IR_NEAR_MISS ? hit_level + 1 : hit_level;
        size_t k;

        if (level > 4) {
            level = 4;
        }
        if (n > 0) {
            /* Measured from the end of the closing pulse. The decoder ends a
             * message when the next pulse is further off than any step. */
            out[n - 1].off = IR_SHOT_GAP_CYCLES * prof->carrier_hz / 57600;
        }
        k = ir_encode(prof, ir_msg_pack(&m, game_id), IR_MSG_BITS, level,
                      &out[n], max - n);
        if (k == 0) {
            return 0;
        }
        n += k;
    }
    return n;
}

uint32_t ir_pulses_cycles(const struct ir_pulse *p, size_t n)
{
    uint32_t total = 0;

    for (size_t i = 0; i < n; i++) {
        total += p[i].on + p[i].off;
    }
    return total;
}

/* ===== Receiving ===== */

/* `half_cycles` / 2 carrier cycles, in µs. */
static uint32_t half_cyc_us(const struct ir_profile *prof, uint32_t half_cycles)
{
    return (uint32_t)(((uint64_t)half_cycles * 1000000u) / (2u * prof->carrier_hz));
}

void ir_decoder_init(struct ir_decoder *d, const struct ir_profile *prof)
{
    uint32_t spacing2 = (uint32_t)(prof->step[1] - prof->step[0]);   /* half steps x2 */
    uint32_t sync2 = 2u * (prof->start_on + prof->start_off);
    uint32_t sym_max2 = 2u * prof->step[3] + spacing2;

    memset(d, 0, sizeof(*d));
    /* Each step accepts up to half the spacing either side. */
    d->sym_min = half_cyc_us(prof, 2u * prof->step[0] - spacing2);
    for (int i = 0; i < 3; i++) {
        d->sym_bound[i] = half_cyc_us(prof, (uint32_t)prof->step[i] + prof->step[i + 1]);
    }
    d->sym_max = half_cyc_us(prof, sym_max2);
    /* The start gap gets the rest of the room up to the longest step. */
    d->sync_min = half_cyc_us(prof, (sync2 + sym_max2) / 2);
    d->sync_max = half_cyc_us(prof, sync2 + (sync2 - (sync2 + sym_max2) / 2));
    /* Silence that means the last message is over. */
    d->idle_us = d->sym_max + half_cyc_us(prof, 4);
}

static bool finish(struct ir_decoder *d, struct ir_frame *out)
{
    bool ok = d->synced && (d->nsym == IR_MSG_SYMBOLS || d->nsym == IR_PAIR_SYMBOLS);

    if (ok) {
        out->nbits = (uint8_t)(d->nsym * 2);
        out->word = d->bits;
        out->end_us = d->last_us;
    } else if (d->synced && d->nsym > 0) {
        d->errors++;
    }
    d->synced = false;
    d->nsym = 0;
    d->bits = 0;
    return ok;
}

bool ir_decoder_pulse(struct ir_decoder *d, uint32_t t_us, struct ir_frame *out)
{
    bool done = false;

    if (!d->have_last) {
        d->have_last = true;
        d->last_us = t_us;
        return false;
    }

    uint32_t dt = t_us - d->last_us;

    if (d->synced && dt >= d->sym_min && dt <= d->sym_max) {
        uint8_t step = 0;

        while (step < 3 && dt > d->sym_bound[step]) {
            step++;
        }
        d->bits = (d->bits << 2) | step_to_sym[step];
        d->nsym++;
        d->last_us = t_us;
        if (d->nsym == IR_PAIR_SYMBOLS) {
            return finish(d, out);      /* nothing is longer */
        }
        return false;
    }

    /* Anything else ends what was in progress. */
    if (d->synced) {
        done = finish(d, out);
    }
    if (dt >= d->sync_min && dt <= d->sync_max) {
        d->synced = true;               /* the previous pulse was a start */
        d->nsym = 0;
        d->bits = 0;
    }
    d->last_us = t_us;
    return done;
}

bool ir_decoder_idle(struct ir_decoder *d, uint32_t now_us, struct ir_frame *out)
{
    if (!d->have_last || !d->synced || (uint32_t)(now_us - d->last_us) <= d->idle_us) {
        return false;
    }
    return finish(d, out);
}
