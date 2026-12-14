#include <assert.h>
#include <math.h>
#include <stdint.h>

#include "round_reactions.h"

int main(void)
{
    round_reactions_t state;
    round_reactions_init(&state, 0);
    /* A stationary start must not invent a gesture. */
    assert(round_reactions_update(&state, 0, 0, 1, 0) ==
           ROUND_GESTURE_NONE);
    assert(round_reactions_update(&state, 0, 0, 1, 5000) ==
           ROUND_GESTURE_NONE);

    /* A lift after 5 s of rest is happy. It starts with a sharp step and keeps moving, so the
     * decision comes a quarter of a second later. Holding it tilted is one gaze. */
    {
        round_gesture_t seen = ROUND_GESTURE_NONE;
        const float xs[] = {0.40f, 0.55f, 0.70f, 0.80f, 0.90f, 0.90f, 0.90f};
        for (int i = 0; i < 7; ++i) {
            const round_gesture_t g = round_reactions_update(&state, xs[i], 0, 0.92f, 5100 + 50 * i);
            if (g == ROUND_GESTURE_PICKED_UP) { seen = g; }
        }
        assert(seen == ROUND_GESTURE_PICKED_UP);
    }
    assert(round_reactions_tilt_zone(&state) == 1);
    assert(round_reactions_update(&state, 0.0f, 0, 1.0f, 5500) ==
           ROUND_GESTURE_NONE);
    assert(round_reactions_tilt_zone(&state) == 0);
    assert(round_reactions_update(&state, -0.40f, 0, 0.92f, 5600) ==
           ROUND_GESTURE_TILT_LEFT);

    /* One light knock on a board that was lying still, then calm again, is a tap. */
    {
        round_reactions_t tap_state;
        round_reactions_init(&tap_state, 0);
        (void)round_reactions_update(&tap_state, 0, 0, 1, 0);
        round_gesture_t seen = ROUND_GESTURE_NONE;
        uint32_t t_ms = 3000;
        (void)round_reactions_update(&tap_state, 0, 0, 1, t_ms);
        const float zs[] = {1.45f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};   /* a spike of 0.45 g, then rest */
        for (int i = 0; i < 7; ++i) {
            t_ms += 50;
            const round_gesture_t g = round_reactions_update(&tap_state, 0, 0, zs[i], t_ms);
            if (g == ROUND_GESTURE_TAP || g == ROUND_GESTURE_PICKED_UP) { seen = g; }
        }
        assert(seen == ROUND_GESTURE_TAP);
    }

    /* A lift after only 3 s of rest is not enough any more. */
    round_reactions_init(&state, 0);
    (void)round_reactions_update(&state, 0, 0, 1, 0);
    {
        int picked = 0;
        const float xs[] = {0.40f, 0.55f, 0.70f, 0.80f, 0.90f, 0.90f, 0.90f};
        for (int i = 0; i < 7; ++i) {
            if (round_reactions_update(&state, xs[i], 0, 0.92f, 3100 + 50 * i) == ROUND_GESTURE_PICKED_UP) { picked = 1; }
        }
        assert(!picked);
    }

    /* Small motion after quiet is curious, without counting as a pickup. */
    round_reactions_init(&state, 0);
    (void)round_reactions_update(&state, 0, 0, 1, 0);
    assert(round_reactions_update(&state, 0.10f, 0, 1, 2500) !=
           ROUND_GESTURE_SMALL_MOVEMENT);  /* 2.5 s of calm is too little now */
    (void)round_reactions_update(&state, 0.10f, 0, 1, 8000);
    assert(round_reactions_update(&state, 0.20f, 0, 1, 13500) ==
           ROUND_GESTURE_SMALL_MOVEMENT);

    /* Shaking back and forth is not spinning, even with big swings of direction. */
    {
        round_reactions_t spin_state;
        round_reactions_init(&spin_state, 0);
        (void)round_reactions_update(&spin_state, 0, 1, 0, 0);
        uint32_t t_ms = 50;
        for (int i = 0; i < 40; ++i, t_ms += 50) {
            const float sx = (i % 2) ? 0.7f : -0.7f;     /* swinging left and right */
            (void)round_reactions_update(&spin_state, sx, 0.7f, 0, t_ms);
        }
        assert(!round_reactions_dizzy(&spin_state));
        /* Turning it steadily one way, about one turn a second, is. */
        float angle = 1.5707963f;
        for (int i = 0; i < 40; ++i, t_ms += 50) {
            angle += 0.314f;
            (void)round_reactions_update(&spin_state, cosf(angle), sinf(angle), 0, t_ms);
        }
        assert(round_reactions_dizzy(&spin_state));
    }

    /* A trembling hand is not rocking. */
    {
        round_reactions_t r;
        round_reactions_init(&r, 0);
        (void)round_reactions_update(&r, 0, 0, 1, 0);
        uint32_t t_ms = 50;
        for (int i = 0; i < 80; ++i, t_ms += 50) {
            (void)round_reactions_update(&r, (i % 2) ? 0.02f : -0.02f, 0, 1, t_ms);
        }
        assert(!round_reactions_soothed(&r));
        /* Tilting to and fro to steer the eyes (big, slow) is not rocking either. */
        for (int i = 0; i < 160; ++i, t_ms += 50) {
            const float x = 0.45f * sinf(6.2831853f * (float)i / 40.0f);   /* 2 s period, +-0.45 g: slow steering */
            (void)round_reactions_update(&r, x, 0, 0.9f, t_ms);
        }
        assert(!round_reactions_soothed(&r));
        /* A real, gentle, even rock (about 1 Hz) is. */
        for (int i = 0; i < 100; ++i, t_ms += 50) {
            const float x = 0.12f * sinf(6.2831853f * (float)i / 20.0f);
            (void)round_reactions_update(&r, x, 0, 0.99f, t_ms);
        }
        assert(round_reactions_soothed(&r));
    }

    /* One hard shock is surprise; three separated shocks are a deliberate shake. A
     * quick turn of the wrist (about 1.4 g) is just movement, not a shock. */
    round_reactions_init(&state, 0);
    (void)round_reactions_update(&state, 0, 0, 1, 0);
    assert(round_reactions_update(&state, 1.4f, 0, 1, 200) !=
           ROUND_GESTURE_JOLT);
    assert(round_reactions_update(&state, 0, 0, 1, 350) !=
           ROUND_GESTURE_JOLT);
    assert(round_reactions_update(&state, 1.8f, 0, 1, 500) ==
           ROUND_GESTURE_JOLT);
    assert(round_reactions_update(&state, 0, 0, 1, 800) ==
           ROUND_GESTURE_JOLT);
    assert(round_reactions_update(&state, 1.8f, 0, 1, 1100) ==
           ROUND_GESTURE_SHAKE);
    assert(round_reactions_still_ms(&state, 32000) >= 30000U);
    return 0;
}
