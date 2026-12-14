#ifndef ROUND_REACTIONS_H
#define ROUND_REACTIONS_H

#include <stdbool.h>
#include <stdint.h>

/* Portable gesture recognition; no GPIO, I2C, ESP-IDF or screen calls here. */
typedef enum {
    ROUND_GESTURE_NONE,
    ROUND_GESTURE_PICKED_UP,
    ROUND_GESTURE_SMALL_MOVEMENT,
    ROUND_GESTURE_JOLT,
    ROUND_GESTURE_SHAKE,
    ROUND_GESTURE_TILT_LEFT,
    ROUND_GESTURE_TILT_RIGHT,
    ROUND_GESTURE_FALL, /* gravity vanished for a moment: it is falling */
    ROUND_GESTURE_TAP,  /* one light knock, then calm: someone tapped it */
} round_gesture_t;

typedef struct {
    bool has_sample;
    float previous_x;
    float previous_y;
    float previous_z;
    uint32_t last_handled_ms;
    uint32_t last_any_motion_ms;
    uint32_t last_curious_ms;
    uint32_t last_peak_ms;
    uint32_t peak_window_ms;
    uint8_t peak_count;
    int8_t tilt_zone;
    /* a tap: one spike, then quiet. Told apart from a pick-up by what follows it. */
    bool tap_pending;
    bool tap_was_quiet;       /* it had been still for long enough that a lift would be a pick-up */
    uint32_t tap_ms;
    float tap_aftermath;
    /* free fall */
    uint8_t fall_samples;
    uint32_t last_fall_ms;
    /* spinning: how much the direction of gravity in the screen plane has been turning */
    bool has_angle;
    float previous_angle;
    float spin;
    bool dizzy;                  /* from the accelerometer alone */
    /* spinning from the gyro, which sees it directly */
    float g_error;               /* how far the last reading was from 1 g */
    float gyro_angle;            /* deg turned about the screen axis, remembered for ~1.5 s */
    uint32_t gyro_last_ms;
    bool gyro_dizzy;
    /* rocking: back-and-forth movement that is quick enough and even, per screen axis */
    float rock_filtered[2];
    float rock_extreme[2];        /* the highest or lowest point of the swing in progress */
    uint32_t rock_extreme_ms[2];
    int8_t rock_direction[2];     /* +1 rising, -1 falling, 0 not started */
    float rock_prev_value[2];     /* the last confirmed turning point */
    uint32_t rock_prev_ms[2];
    float rock_last_amplitude[2];
    float rock_count[2];          /* even swings in a row, with a leak */
    float rock;                   /* the larger of the two, for the log */
    bool soothed;
    uint32_t soothed_off_ms;
} round_reactions_t;

void round_reactions_init(round_reactions_t *state, uint32_t now_ms);
round_gesture_t round_reactions_update(round_reactions_t *state,
                                       float x_g, float y_g, float z_g,
                                       uint32_t now_ms);
int8_t round_reactions_tilt_zone(const round_reactions_t *state);
/* The board is being spun (turned over and over in the hand). A held state, with hysteresis. */
/* Feeds the gyro: `spin_dps` is the rotation rate about the axis that points out of the glass.
 * Once it has been fed, dizziness comes from it instead of from the accelerometer's guess. */
void round_reactions_update_gyro(round_reactions_t *state, float spin_dps, uint32_t now_ms);
bool round_reactions_dizzy(const round_reactions_t *state);
/* The board is being rocked gently and steadily. A held state, with hysteresis. */
bool round_reactions_soothed(const round_reactions_t *state);
uint32_t round_reactions_still_ms(const round_reactions_t *state,
                                  uint32_t now_ms);

#endif
