#include "round_reactions.h"

#include <math.h>
#include <stddef.h>

/* First-pass thresholds. The USB acceleration log lets us tune these on
 * the actual mounted MPU6050 instead of treating another PCB as identical. */
#define SMALL_MOVEMENT_G 0.08f
#define HANDLED_MOVEMENT_G 0.18f
/* A real knock, not a quick turn of the wrist: turning the board by hand to steer
 * the eyes changes the reading by up to about 1.4 g, and must not look like a shock. */
#define JOLT_G 1.60f
#define TILT_ENTER_G 0.35f
#define TILT_LEAVE_G 0.18f
#define SHAKE_PEAK_GAP_MS 250U
#define SHAKE_WINDOW_MS 2500U

/* The new reactions below are first guesses too: tune them from the USB log. */
/* Free fall: the three axes add up to nearly nothing for two readings in a row (100 ms). */
#define FALL_G 0.35f
#define FALL_COOLDOWN_MS 3000U
/* Spinning: the direction of gravity in the screen plane keeps turning. One reading
 * can add at most SPIN_STEP_MAX, so a single flip of the board is not a spin. */
#define SPIN_STEP_MAX 0.8f
#define SPIN_DECAY 0.967f      /* the turn is remembered for about 1.5 s */
#define SPIN_ENTER 1.5f        /* tuned on a real recording: a slow spin peaked at 1.8-1.9, other movement stayed under 0.7 */
#define SPIN_EXIT 0.5f
#define SPIN_MIN_XY_G 0.5f
/* Shaking is not spinning: a shake pushes the reading far from 1 g and swings back and
 * forth, while turning the board by hand keeps about 1 g and goes one way. */
#define SPIN_MAX_G_ERROR 0.30f     /* ignore readings this far from 1 g */
#define SPIN_AFTER_JOLT_MS 1500U   /* and everything for a while after a knock */
/* Rocking: small, reversing movement (a lullaby), not a shake and not a lift. */
/* The gyro's spin: the rate about the screen axis is added up with its sign and forgotten
 * over about 1.5 s. A wheel turned steadily piles up degrees; a shake swings back and forth
 * and cancels out; flipping the board over turns about another axis and adds nothing. */
#define GYRO_SPIN_MEMORY_MS 1500.0f
#define GYRO_SPIN_ENTER_DEG 95.0f    /* tuned on a recording: a hand-turned wheel reached 85-135, shaking and tilting about 80 */
#define GYRO_SPIN_EXIT_DEG 30.0f
#define GYRO_MAX_G_ERROR 0.35f      /* the accelerometer far from 1 g means shaking, not turning */
#define GYRO_AFTER_JOLT_MS 1500U     /* a knock or a shake: what was piled up is wiped */
#define GYRO_STALE_MS 500U           /* without gyro readings for this long, fall back to the accelerometer */

/* Rocking is counted by its turning points. The reading is smoothed first (a hand never
 * moves in a clean wave: there are small jerks in between), then each peak and trough is
 * confirmed once the signal has backed off from it by ROCK_HYSTERESIS_G. The step from one
 * turning point to the next is a half-swing; it counts when it is big enough to be a real
 * movement, quick (a lullaby, not a slow lean to steer the eyes) and about as big as the
 * one before it. An odd swing costs half the count rather than all of it. */
#define ROCK_SMOOTH 0.4f
#define ROCK_HYSTERESIS_G 0.07f
#define ROCK_MIN_AMPLITUDE_G 0.12f
#define ROCK_MAX_AMPLITUDE_G 1.30f
#define ROCK_MIN_HALF_MS 200U
#define ROCK_MAX_HALF_MS 800U      /* a swing slower than this is steering, not rocking */
#define ROCK_SIMILAR 2.5f
#define ROCK_DECAY 0.985f
#define ROCK_ENTER 3.0f            /* about four even half-swings in a row */
#define ROCK_EXIT 1.0f
#define ROCK_REST_MS 4000U         /* after the rocking stops, it cannot start again this soon */
#define ROCK_MAX_G_ERROR 0.35f     /* a shake pushes the reading far from 1 g: not rocking */
#define ROCK_AFTER_JOLT_MS 2500U   /* and nothing counts for a while after a knock */

/* Small reactions need real calm before them, so holding the keychain does not keep
 * setting them off. */
#define PICKUP_QUIET_MS 5000U
/* A tap is one spike of this size after a moment of calm, followed by (almost) none. A lift
 * is the same spike followed by continued movement, so the decision waits 250 ms. */
#define TAP_MIN_G 0.30f
#define TAP_QUIET_MS 1500U
#define TAP_WINDOW_MS 250U
#define TAP_MAX_AFTERMATH_G 0.30f
#define CURIOUS_STILL_MS 5000U
#define CURIOUS_EVERY_MS 8000U

static float absolute(float value)
{
    return value < 0.0f ? -value : value;
}

void round_reactions_init(round_reactions_t *state, uint32_t now_ms)
{
    if (state == NULL) {
        return;
    }
    *state = (round_reactions_t){
        .last_handled_ms = now_ms,
        .last_any_motion_ms = now_ms,
        .last_curious_ms = now_ms - CURIOUS_EVERY_MS,
    };
}

/* One axis of the rocking detector: see ROCK_* above. */
static void rock_axis(round_reactions_t *s, int a, float v, uint32_t now_ms)
{
    s->rock_count[a] *= ROCK_DECAY;
    s->rock_filtered[a] += ROCK_SMOOTH * (v - s->rock_filtered[a]);
    const float f = s->rock_filtered[a];
    if (s->rock_direction[a] == 0) {
        if (s->rock_extreme_ms[a] == 0) {
            s->rock_filtered[a] = v;      /* first reading: start from it */
            s->rock_extreme[a] = v;
            s->rock_extreme_ms[a] = now_ms == 0 ? 1U : now_ms;
            return;
        }
        if (f > s->rock_extreme[a] + ROCK_HYSTERESIS_G) { s->rock_direction[a] = 1; s->rock_extreme[a] = f; s->rock_extreme_ms[a] = now_ms; }
        else if (f < s->rock_extreme[a] - ROCK_HYSTERESIS_G) { s->rock_direction[a] = -1; s->rock_extreme[a] = f; s->rock_extreme_ms[a] = now_ms; }
        return;
    }
    const bool rising = s->rock_direction[a] > 0;
    if (rising ? f > s->rock_extreme[a] : f < s->rock_extreme[a]) {
        s->rock_extreme[a] = f;           /* still going: the turning point moves on */
        s->rock_extreme_ms[a] = now_ms;
        return;
    }
    if (absolute(s->rock_extreme[a] - f) < ROCK_HYSTERESIS_G) { return; }

    /* Backed off far enough: the extreme is a confirmed turning point. */
    if (s->rock_prev_ms[a] != 0) {
        const float amplitude = absolute(s->rock_extreme[a] - s->rock_prev_value[a]);
        const uint32_t half = s->rock_extreme_ms[a] - s->rock_prev_ms[a];
        const float last = s->rock_last_amplitude[a];
        const bool even = last == 0.0f ||
            (amplitude <= last * ROCK_SIMILAR && amplitude * ROCK_SIMILAR >= last);
        if (amplitude >= ROCK_MIN_AMPLITUDE_G && amplitude <= ROCK_MAX_AMPLITUDE_G &&
            half >= ROCK_MIN_HALF_MS && half <= ROCK_MAX_HALF_MS && even) {
            s->rock_count[a] += 1.0f;
            s->rock_last_amplitude[a] = amplitude;
        } else {
            s->rock_count[a] *= 0.5f;
            s->rock_last_amplitude[a] = 0.0f;
        }
    }
    s->rock_prev_value[a] = s->rock_extreme[a];
    s->rock_prev_ms[a] = s->rock_extreme_ms[a];
    s->rock_direction[a] = (int8_t)-s->rock_direction[a];
    s->rock_extreme[a] = f;
    s->rock_extreme_ms[a] = now_ms;
}

round_gesture_t round_reactions_update(round_reactions_t *state,
                                       float x_g, float y_g, float z_g,
                                       uint32_t now_ms)
{
    if (state == NULL) {
        return ROUND_GESTURE_NONE;
    }
    if (!state->has_sample) {
        /* The first reading defines the baseline; it is not a gesture. */
        state->has_sample = true;
        state->previous_x = x_g;
        state->previous_y = y_g;
        state->previous_z = z_g;
        return ROUND_GESTURE_NONE;
    }

    const float delta = absolute(x_g - state->previous_x) +
                        absolute(y_g - state->previous_y) +
                        absolute(z_g - state->previous_z);
    state->previous_x = x_g;
    state->previous_y = y_g;
    state->previous_z = z_g;

    /* Rocking, on each screen axis separately. A knock or a shake wipes it. */
    const float g_total = sqrtf(x_g * x_g + y_g * y_g + z_g * z_g);
    const bool after_jolt = state->last_peak_ms != 0 &&
                            (uint32_t)(now_ms - state->last_peak_ms) < SPIN_AFTER_JOLT_MS;
    state->g_error = absolute(g_total - 1.0f);
    rock_axis(state, 0, x_g, now_ms);
    rock_axis(state, 1, y_g, now_ms);
    if ((state->last_peak_ms != 0 &&
         (uint32_t)(now_ms - state->last_peak_ms) < ROCK_AFTER_JOLT_MS) ||
        absolute(g_total - 1.0f) > ROCK_MAX_G_ERROR) {
        state->rock_count[0] = 0.0f;
        state->rock_count[1] = 0.0f;
    }
    state->rock = state->rock_count[0] > state->rock_count[1] ? state->rock_count[0] : state->rock_count[1];
    if (!state->soothed && state->rock >= ROCK_ENTER &&
        (state->soothed_off_ms == 0 || (uint32_t)(now_ms - state->soothed_off_ms) >= ROCK_REST_MS)) {
        state->soothed = true;
    }
    if (state->soothed && state->rock < ROCK_EXIT) {
        state->soothed = false;
        state->soothed_off_ms = now_ms == 0 ? 1U : now_ms;
    }

    /* Spinning: how far gravity's direction in the screen plane turned since last time. */
    /* The turn is kept with its sign, so back-and-forth swings cancel out and only a
     * steady rotation one way adds up. */
    const bool calm = absolute(g_total - 1.0f) <= SPIN_MAX_G_ERROR && !after_jolt;
    if (x_g * x_g + y_g * y_g > SPIN_MIN_XY_G * SPIN_MIN_XY_G) {
        const float angle = atan2f(y_g, x_g);
        float turn = 0.0f;
        if (state->has_angle && calm) {
            turn = angle - state->previous_angle;
            if (turn > 3.14159265f) { turn -= 6.2831853f; }
            if (turn < -3.14159265f) { turn += 6.2831853f; }
            if (turn > SPIN_STEP_MAX) { turn = SPIN_STEP_MAX; }
            if (turn < -SPIN_STEP_MAX) { turn = -SPIN_STEP_MAX; }
        }
        state->spin = state->spin * SPIN_DECAY + turn;
        state->previous_angle = angle;
        state->has_angle = true;
    } else {
        state->has_angle = false;
        state->spin *= SPIN_DECAY;
    }
    if (after_jolt) { state->spin *= 0.5f; }
    if (!state->dizzy && absolute(state->spin) >= SPIN_ENTER) { state->dizzy = true; }
    if (state->dizzy && absolute(state->spin) < SPIN_EXIT) { state->dizzy = false; }

    /* Free fall: no weight for 100 ms. Checked before the shocks, which come at the landing. */
    if (x_g * x_g + y_g * y_g + z_g * z_g < FALL_G * FALL_G) {
        if (state->fall_samples < 255U) { ++state->fall_samples; }
    } else {
        state->fall_samples = 0;
    }
    if (state->fall_samples >= 2U &&
        (state->last_fall_ms == 0 || (uint32_t)(now_ms - state->last_fall_ms) >= FALL_COOLDOWN_MS)) {
        state->last_fall_ms = now_ms == 0 ? 1U : now_ms;
        state->fall_samples = 0;
        return ROUND_GESTURE_FALL;
    }

    round_gesture_t tilt_event = ROUND_GESTURE_NONE;
    const int8_t old_zone = state->tilt_zone;
    /* Hysteresis keeps a held tilt from restarting its reaction each frame. */
    if (old_zone != 0 && absolute(x_g) < TILT_LEAVE_G) {
        state->tilt_zone = 0;
    } else if (x_g >= TILT_ENTER_G) {
        state->tilt_zone = 1;
    } else if (x_g <= -TILT_ENTER_G) {
        state->tilt_zone = -1;
    }
    if (state->tilt_zone != 0 && state->tilt_zone != old_zone) {
        tilt_event = state->tilt_zone < 0 ? ROUND_GESTURE_TILT_LEFT
                                           : ROUND_GESTURE_TILT_RIGHT;
    }

    const uint32_t quiet_ms = now_ms - state->last_handled_ms;
    const uint32_t still_ms = now_ms - state->last_any_motion_ms;
    if (delta >= SMALL_MOVEMENT_G) {
        state->last_any_motion_ms = now_ms;
    }
    if (delta >= HANDLED_MOVEMENT_G) {
        state->last_handled_ms = now_ms;
    }

    /* Three separate shocks within 2.5 s are an intentional shake. */
    if (delta >= JOLT_G &&
        (state->last_peak_ms == 0 ||
         (uint32_t)(now_ms - state->last_peak_ms) >= SHAKE_PEAK_GAP_MS)) {
        if (state->peak_count == 0 ||
            (uint32_t)(now_ms - state->peak_window_ms) > SHAKE_WINDOW_MS) {
            state->peak_count = 0;
            state->peak_window_ms = now_ms;
        }
        state->last_peak_ms = now_ms;
        if (++state->peak_count >= 3U) {
            state->peak_count = 0;
            return ROUND_GESTURE_SHAKE;
        }
        return ROUND_GESTURE_JOLT;
    }
    /* A tap or a lift that starts with a sharp spike: decide after a quarter of a second. */
    if (state->tap_pending) {
        /* The first 100 ms are the knock itself bouncing back; what counts is what follows. */
        if ((uint32_t)(now_ms - state->tap_ms) >= 100U) { state->tap_aftermath += delta; }
        if ((uint32_t)(now_ms - state->tap_ms) >= TAP_WINDOW_MS) {
            state->tap_pending = false;
            if (state->tap_aftermath < TAP_MAX_AFTERMATH_G) { return ROUND_GESTURE_TAP; }
            if (state->tap_was_quiet) { return ROUND_GESTURE_PICKED_UP; }
        }
        return tilt_event;
    }
    if (delta >= TAP_MIN_G && delta < JOLT_G && quiet_ms >= TAP_QUIET_MS) {
        state->tap_pending = true;
        state->tap_was_quiet = quiet_ms >= PICKUP_QUIET_MS;
        state->tap_ms = now_ms == 0 ? 1U : now_ms;
        state->tap_aftermath = 0.0f;
        return tilt_event;
    }
    if (delta >= HANDLED_MOVEMENT_G && quiet_ms >= PICKUP_QUIET_MS) {
        return ROUND_GESTURE_PICKED_UP;
    }
    if (delta >= SMALL_MOVEMENT_G && delta < HANDLED_MOVEMENT_G &&
        still_ms >= CURIOUS_STILL_MS &&
        (uint32_t)(now_ms - state->last_curious_ms) >= CURIOUS_EVERY_MS) {
        state->last_curious_ms = now_ms;
        return ROUND_GESTURE_SMALL_MOVEMENT;
    }
    return tilt_event;
}

void round_reactions_update_gyro(round_reactions_t *state, float spin_dps, uint32_t now_ms)
{
    if (state == NULL) {
        return;
    }
    float dt_ms = state->gyro_last_ms == 0 ? 50.0f : (float)(uint32_t)(now_ms - state->gyro_last_ms);
    if (dt_ms > 200.0f) { dt_ms = 200.0f; }
    state->gyro_last_ms = now_ms == 0 ? 1U : now_ms;
    const float keep = 1.0f - dt_ms / GYRO_SPIN_MEMORY_MS;
    state->gyro_angle = state->gyro_angle * (keep > 0.0f ? keep : 0.0f) + spin_dps * dt_ms / 1000.0f;
    if (state->last_peak_ms != 0 && (uint32_t)(now_ms - state->last_peak_ms) < GYRO_AFTER_JOLT_MS) {
        state->gyro_angle = 0.0f;
    }
    if (state->g_error > GYRO_MAX_G_ERROR) { state->gyro_angle *= 0.6f; } /* a shake, not a turn */
    if (!state->gyro_dizzy && absolute(state->gyro_angle) >= GYRO_SPIN_ENTER_DEG) { state->gyro_dizzy = true; }
    if (state->gyro_dizzy && absolute(state->gyro_angle) < GYRO_SPIN_EXIT_DEG) { state->gyro_dizzy = false; }
}

bool round_reactions_dizzy(const round_reactions_t *state)
{
    if (state == NULL) { return false; }
    /* The gyro is the better witness while it is reporting; otherwise use the guess. */
    if (state->gyro_last_ms != 0) { return state->gyro_dizzy; }
    return state->dizzy;
}

bool round_reactions_soothed(const round_reactions_t *state)
{
    return state != NULL && state->soothed;
}

int8_t round_reactions_tilt_zone(const round_reactions_t *state)
{
    return state == NULL ? 0 : state->tilt_zone;
}

uint32_t round_reactions_still_ms(const round_reactions_t *state,
                                  uint32_t now_ms)
{
    return state == NULL ? 0 : now_ms - state->last_any_motion_ms;
}
