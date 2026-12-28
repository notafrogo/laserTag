#ifndef SHOT_JUDGE_H
#define SHOT_JUDGE_H

/* Decides hit or near miss from the IR messages a player's sensors hear.
 * Plain C, no Zephyr; tested in tests/ir. Rules from pcb/gun-spec.md §4:
 *
 * - One shot is three messages: hit, hit, near miss. Messages are grouped by
 *   shooter and shot number, whichever sensor (gun or tag) heard them, and a
 *   message heard twice counts once.
 * - Two different messages of a shot make a hit, at once. One message alone
 *   is a near miss, reported after a short wait in case another turns up.
 *   A late message can still turn a near miss into a hit, never the reverse.
 * - A shot number is remembered for 300 ms; it repeats after 8 shots.
 * - Your own shots don't count, except in training. Near misses from
 *   teammates are ignored, and so are their hits unless friendly fire is on.
 * - At most 5 near misses a second.
 */

#include <stdbool.h>
#include <stdint.h>

#include "ir_code.h"

#define JUDGE_SLOTS             8
#define JUDGE_MEMORY_MS         300
#define JUDGE_WAIT_MS           25      /* gun sensors only */
#define JUDGE_WAIT_TAG_MS       100     /* a tag adds Bluetooth delay */
#define JUDGE_WHIZZ_PER_S       5

enum judge_event {
    JUDGE_NONE,
    JUDGE_HIT,
    JUDGE_NEAR_MISS,
    JUDGE_LATE_HIT,     /* a near miss already reported turned out to be a hit */
};

struct judge_result {
    enum judge_event event;
    uint8_t shooter;
    uint8_t sensors;    /* every sensor that heard this shot */
};

struct judge_slot {
    bool     used;
    bool     reported;  /* hit or near miss already given out */
    bool     was_hit;
    uint8_t  shooter;
    uint8_t  shot;
    uint8_t  kinds;     /* bit per message kind heard */
    uint8_t  sensors;
    uint32_t first_ms;
};

struct shot_judge {
    uint8_t  my_id;
    bool     training;
    bool     friendly_fire;
    bool     tag;
    bool   (*is_teammate)(void *ctx, uint8_t player_id);
    void    *ctx;
    struct judge_slot slots[JUDGE_SLOTS];
    uint32_t whizz_ms[JUDGE_WHIZZ_PER_S];
    uint8_t  whizz_next;
    uint8_t  whizz_count;
    uint32_t dropped_near;  /* near misses cut by the rate limit */
};

void judge_init(struct shot_judge *j, bool (*is_teammate)(void *ctx, uint8_t pid),
                void *ctx);
/* Called at the start of every match or training session. Forgets shots. */
void judge_reset(struct shot_judge *j, uint8_t my_id, bool training, bool friendly_fire);
void judge_set_tag(struct shot_judge *j, bool connected);

/* A message that passed its error check. Returns JUDGE_HIT or JUDGE_LATE_HIT
 * when it completes a hit, else JUDGE_NONE. */
enum judge_event judge_msg(struct shot_judge *j, uint32_t now_ms,
                           const struct ir_msg *msg, uint8_t sensors,
                           struct judge_result *out);

/* Near misses whose wait is over, one per call. Call until JUDGE_NONE. */
enum judge_event judge_poll(struct shot_judge *j, uint32_t now_ms,
                            struct judge_result *out);

/* When judge_poll next has something to do, or `now_ms` + 1 s if nothing. */
uint32_t judge_next_due(const struct shot_judge *j, uint32_t now_ms);

#endif /* SHOT_JUDGE_H */
