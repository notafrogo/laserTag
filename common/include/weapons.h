#ifndef WEAPONS_H
#define WEAPONS_H

/* What each weapon does. The gun reports its weapon in the mesh player state;
 * the target looks it up here to work out damage. The shot itself only
 * carries the shooter's ID (pcb/gun-spec.md §4).
 *
 * Damage is a percentage of the match's damage setting. All values are
 * starting points, not tuned in play. */

#include <stdbool.h>
#include <stdint.h>

#define WEAPON_BASE         0   /* the core blaster with no module */
#define WEAPON_LONG_RANGE   1
#define WEAPON_RAPID        2
#define WEAPON_COUNT        3
#define WEAPON_UNKNOWN      0xFF

struct weapon {
    uint8_t hit_level;      /* LED level of the hit messages, 1-3; near miss is one higher */
    uint8_t damage_pct;
    uint8_t graze_pct;      /* damage for a near miss, 0 = none */
    bool    bolt;           /* a twist must work the bolt before the next shot */
};

static const struct weapon weapon_table[WEAPON_COUNT] = {
    [WEAPON_BASE]       = { .hit_level = 1, .damage_pct = 100, .graze_pct = 0 },
    [WEAPON_LONG_RANGE] = { .hit_level = 2, .damage_pct = 100, .graze_pct = 0, .bolt = true },
    [WEAPON_RAPID]      = { .hit_level = 1, .damage_pct = 60,  .graze_pct = 0 },
};

/* An unknown weapon (not heard yet, or newer firmware) acts as the base one. */
static inline const struct weapon *weapon_get(uint8_t id)
{
    return &weapon_table[id < WEAPON_COUNT ? id : WEAPON_BASE];
}

/* Damage of one hit (or graze) from `id`, given the match setting. At least 1
 * for a hit, so no weapon does nothing. */
static inline uint8_t weapon_damage(uint8_t id, uint8_t match_damage, bool graze)
{
    const struct weapon *w = weapon_get(id);
    uint32_t pct = graze ? w->graze_pct : w->damage_pct;
    uint32_t d = (match_damage * pct + 50) / 100;

    if (!graze && d == 0) {
        d = 1;
    }
    return d > 255 ? 255 : (uint8_t)d;
}

/* The outdoor setting raises every weapon one level, up to L3. */
static inline uint8_t weapon_hit_level(uint8_t id, bool outdoor)
{
    uint8_t level = weapon_get(id)->hit_level + (outdoor ? 1 : 0);

    return level > 3 ? 3 : level;
}

#endif /* WEAPONS_H */
