/* Hit or near miss. Plain C, no Zephyr: see shot_judge.h. */

#include "shot_judge.h"

#include <string.h>

#define HIT_KINDS ((1u << IR_HIT_1) | (1u << IR_HIT_2))

static bool after(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) > 0;
}

static uint32_t wait_ms(const struct shot_judge *j)
{
    return j->tag ? JUDGE_WAIT_TAG_MS : JUDGE_WAIT_MS;
}

void judge_init(struct shot_judge *j, bool (*is_teammate)(void *ctx, uint8_t pid),
                void *ctx)
{
    memset(j, 0, sizeof(*j));
    j->is_teammate = is_teammate;
    j->ctx = ctx;
}

void judge_reset(struct shot_judge *j, uint8_t my_id, bool training, bool friendly_fire)
{
    memset(j->slots, 0, sizeof(j->slots));
    j->whizz_count = 0;
    j->my_id = my_id;
    j->training = training;
    j->friendly_fire = friendly_fire;
}

void judge_set_tag(struct shot_judge *j, bool connected)
{
    j->tag = connected;
}

static bool teammate(const struct shot_judge *j, uint8_t pid)
{
    return !j->training && j->is_teammate && j->is_teammate(j->ctx, pid);
}

static void expire(struct shot_judge *j, uint32_t now)
{
    for (int i = 0; i < JUDGE_SLOTS; i++) {
        struct judge_slot *s = &j->slots[i];

        if (s->used && (uint32_t)(now - s->first_ms) >= JUDGE_MEMORY_MS) {
            s->used = false;
        }
    }
}

static struct judge_slot *slot_for(struct shot_judge *j, uint32_t now,
                                   uint8_t shooter, uint8_t shot)
{
    struct judge_slot *free_slot = NULL;
    struct judge_slot *oldest = &j->slots[0];

    for (int i = 0; i < JUDGE_SLOTS; i++) {
        struct judge_slot *s = &j->slots[i];

        if (s->used && s->shooter == shooter && s->shot == shot) {
            return s;
        }
        if (!s->used && !free_slot) {
            free_slot = s;
        }
        if (s->used && after(oldest->first_ms, s->first_ms)) {
            oldest = s;
        }
    }
    struct judge_slot *s = free_slot ? free_slot : oldest;

    memset(s, 0, sizeof(*s));
    s->used = true;
    s->shooter = shooter;
    s->shot = shot;
    s->first_ms = now;
    return s;
}

static bool whizz_allowed(struct shot_judge *j, uint32_t now)
{
    if (j->whizz_count == JUDGE_WHIZZ_PER_S &&
        (uint32_t)(now - j->whizz_ms[j->whizz_next]) < 1000) {
        j->dropped_near++;
        return false;
    }
    j->whizz_ms[j->whizz_next] = now;
    j->whizz_next = (uint8_t)((j->whizz_next + 1) % JUDGE_WHIZZ_PER_S);
    if (j->whizz_count < JUDGE_WHIZZ_PER_S) {
        j->whizz_count++;
    }
    return true;
}

enum judge_event judge_msg(struct shot_judge *j, uint32_t now_ms,
                           const struct ir_msg *msg, uint8_t sensors,
                           struct judge_result *out)
{
    if (msg->shooter == 0 || msg->kind > IR_NEAR_MISS) {
        return JUDGE_NONE;
    }
    if (msg->shooter == j->my_id && !j->training) {
        return JUDGE_NONE;      /* your own shot bounced back */
    }
    if (teammate(j, msg->shooter) && !j->friendly_fire) {
        return JUDGE_NONE;      /* no hit, and a teammate's near miss is noise */
    }

    expire(j, now_ms);
    struct judge_slot *s = slot_for(j, now_ms, msg->shooter, msg->shot);

    s->kinds |= (uint8_t)(1u << msg->kind);
    s->sensors |= sensors;
    if (s->was_hit) {
        return JUDGE_NONE;      /* already counted */
    }
    /* Only one kind is not a hit message, so two kinds always include one. */
    if ((s->kinds & HIT_KINDS) && (s->kinds & (s->kinds - 1))) {
        enum judge_event ev = s->reported ? JUDGE_LATE_HIT : JUDGE_HIT;

        s->was_hit = true;
        s->reported = true;
        out->event = ev;
        out->shooter = s->shooter;
        out->sensors = s->sensors;
        return ev;
    }
    return JUDGE_NONE;
}

enum judge_event judge_poll(struct shot_judge *j, uint32_t now_ms,
                            struct judge_result *out)
{
    for (int i = 0; i < JUDGE_SLOTS; i++) {
        struct judge_slot *s = &j->slots[i];

        if (!s->used || s->reported || (uint32_t)(now_ms - s->first_ms) < wait_ms(j)) {
            continue;
        }
        s->reported = true;
        /* Friendly fire on: a teammate's lone message still isn't a whizz. */
        if (teammate(j, s->shooter) || !whizz_allowed(j, now_ms)) {
            continue;
        }
        out->event = JUDGE_NEAR_MISS;
        out->shooter = s->shooter;
        out->sensors = s->sensors;
        return JUDGE_NEAR_MISS;
    }
    expire(j, now_ms);
    return JUDGE_NONE;
}

uint32_t judge_next_due(const struct shot_judge *j, uint32_t now_ms)
{
    uint32_t due = now_ms + 1000;

    for (int i = 0; i < JUDGE_SLOTS; i++) {
        const struct judge_slot *s = &j->slots[i];

        if (s->used && !s->reported) {
            uint32_t at = s->first_ms + wait_ms(j);

            if (after(due, at)) {
                due = after(at, now_ms) ? at : now_ms;
            }
        }
    }
    return due;
}
