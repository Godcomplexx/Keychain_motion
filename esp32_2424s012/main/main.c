#include <stdbool.h>
#include <stdint.h>

#include "board_config.h"
#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "look_face.h"
#include "pet_face.h"
#include "round_display.h"
#include "round_motion.h"
#include "round_orientation.h"
#include "round_reactions.h"
#include "round_touch.h"

#define ORIENTATION_HOLD_MS 1000U
/* 40 frames per second. Motion is still sampled every 50 ms (two frames), so
 * the gesture thresholds keep the sample spacing they were tuned for. */
#define FRAME_PERIOD_MS 25U

static const char *TAG = "round_pet";

static const char *gesture_name(round_gesture_t gesture)
{
    switch (gesture) {
    case ROUND_GESTURE_PICKED_UP: return "picked_up";
    case ROUND_GESTURE_SMALL_MOVEMENT: return "small_movement";
    case ROUND_GESTURE_JOLT: return "jolt";
    case ROUND_GESTURE_SHAKE: return "shake";
    case ROUND_GESTURE_FALL: return "fall";
    case ROUND_GESTURE_TAP: return "tap";
    case ROUND_GESTURE_TILT_LEFT: return "tilt_left";
    case ROUND_GESTURE_TILT_RIGHT: return "tilt_right";
    default: return "none";
    }
}

static int8_t tilt_percent(float acceleration_g)
{
    if (acceleration_g > 1.0f) { return 100; }
    if (acceleration_g < -1.0f) { return -100; }
    return (int8_t)(acceleration_g * 100.0f);
}

static pet_behavior_id_t face_for_gesture(round_gesture_t gesture,
                                          uint32_t *duration_ms)
{
    switch (gesture) {
    case ROUND_GESTURE_PICKED_UP:
        *duration_ms = 2000U;
        return PET_HAPPY;
    case ROUND_GESTURE_SMALL_MOVEMENT:
        *duration_ms = 2200U;
        return PET_CURIOUS;
    case ROUND_GESTURE_JOLT:
        *duration_ms = 1200U;
        return PET_SURPRISED;
    case ROUND_GESTURE_SHAKE:
        *duration_ms = 1800U;
        return PET_ANGRY;
    case ROUND_GESTURE_FALL:
        *duration_ms = 1800U;
        return PET_STARTLED;
    case ROUND_GESTURE_TAP:
        *duration_ms = 2200U;
        return PET_CURIOUS; /* "who is there?" */
    default:
        *duration_ms = 0;
        return PET_NEUTRAL; /* Tilt is a held base state, not a timed reaction. */
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK(round_display_init());
    ESP_ERROR_CHECK(look_face_init());
    ESP_ERROR_CHECK(round_touch_init());
    const bool motion_ready = round_motion_init();
    const gpio_config_t button = {
        .pin_bit_mask = 1ULL << ROUND_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, /* BOOT pulls the pin low. */
    };
    ESP_ERROR_CHECK(gpio_config(&button));
    bool orientation_mode = false;
    bool button_was_down = false;
    bool button_handled = false;
    uint32_t button_down_ms = 0;

    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    round_reactions_t gestures;
    round_reactions_init(&gestures, now_ms);
    round_motion_sample_t sample = {0.0f, 0.0f, 1.0f};
    pet_behavior_id_t reaction = PET_NEUTRAL;
    pet_behavior_id_t shown = PET_NEUTRAL;
    uint32_t reaction_started_ms = now_ms;
    uint32_t reaction_duration_ms = 0;
    uint32_t shown_started_ms = now_ms;
    uint32_t last_motion_read_ms = now_ms - 50U;
    uint32_t last_motion_log_ms = now_ms;
    uint32_t last_motion_success_ms = now_ms;
    bool reacting = false;
    uint32_t inverted_since_ms = 0;            /* when the top edge first pointed down */
    pet_behavior_id_t last_natural_base = PET_NEUTRAL;
    uint32_t dizzy_preview_until_ms = 0;
    uint32_t asleep_since_ms = 0;              /* for switching the screen off */
    bool was_lonely = false;                   /* so being picked up after a long time is a happy moment */
    uint32_t reaction_ended_ms = 0;            /* light reactions wait a little after the last one */
    int backlight = 255;                       /* what the backlight is at now */
    const uint32_t boot_ms = now_ms;           /* for the greeting: asleep, then waking up, then it looks around */
    float dizzy_acc_ms = 0.0f;                 /* how long it has been spun lately */
    uint32_t sick_until_ms = 0;
    float rough = 0.0f;                        /* how roughly it has been handled lately */
    float affection = 0.0f;                    /* how much it has been rocked gently lately, in seconds */
    bool sulky = false;
    float move_ema = 0.0f;                     /* the small tremor of a hand holding it */
    float prev_ax = 0.0f, prev_ay = 0.0f, prev_az = 1.0f;
    float held_ms = 0.0f;                      /* how long it has been held upright in a hand */

    ESP_LOGI(TAG, "Look face: tilt gaze, plus the Figma emotions (happy, surprised, angry, curious, bored, sleepy, asleep)");
    TickType_t frame_wake = xTaskGetTickCount();
    while (true) {
        /* A fixed period, not a pause after each frame, keeps motion even. */
        xTaskDelayUntil(&frame_wake, pdMS_TO_TICKS(FRAME_PERIOD_MS));
        now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        bool reaction_started = false;

        /* Holding BOOT for a second opens or closes the mounting check. */
        const bool button_down = gpio_get_level(ROUND_BUTTON_GPIO) == 0;
        if (button_down && !button_was_down) {
            button_down_ms = now_ms;
            button_handled = false;
        }
#if ROUND_BOOT_PREVIEW
        /* A short press shows the next emotion for a few seconds, for looking at them. */
        if (!button_down && button_was_down && !button_handled) {
            /* PET_ID_COUNT stands for "dizzy", which is not a behaviour of its own. */
            static const pet_behavior_id_t PREVIEW[] = {
                PET_HAPPY, PET_SURPRISED, PET_ANGRY, PET_CURIOUS,
                PET_BORED, PET_SLEEPY, PET_ASLEEP, PET_STARTLED,
                PET_WAKE_UP, PET_UPSIDE_DOWN, PET_SOOTHED, PET_ID_COUNT,
                PET_CHARGING,
            };
            static size_t preview_index;
            const pet_behavior_id_t shown_now = PREVIEW[preview_index];
            preview_index = (preview_index + 1) % (sizeof(PREVIEW) / sizeof(PREVIEW[0]));
            if (shown_now == PET_ID_COUNT) {
                dizzy_preview_until_ms = now_ms + 4000U;
                ESP_LOGI(TAG, "preview face=dizzy");
            } else {
                reaction = shown_now;
                reaction_duration_ms = 4000U;
                reaction_started_ms = now_ms;
                reacting = true;
                reaction_started = true;
                ESP_LOGI(TAG, "preview face=%u", (unsigned)reaction);
            }
        }
#endif
        button_was_down = button_down;
        if (button_down && !button_handled &&
            (uint32_t)(now_ms - button_down_ms) >= ORIENTATION_HOLD_MS) {
            button_handled = true;
            orientation_mode = !orientation_mode;
            if (orientation_mode) {
                round_orientation_start(now_ms);
            } else {
                look_face_invalidate(); /* The check drew over the face. */
            }
        }
        if (orientation_mode) {
            round_motion_sample_t raw;
            const bool have_raw = motion_ready && round_motion_read_raw(&raw);
            const esp_err_t err = round_orientation_render(
                have_raw ? &raw : NULL, now_ms);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Orientation render failed: %s", esp_err_to_name(err));
            }
            continue;
        }

        if (motion_ready &&
            (uint32_t)(now_ms - last_motion_read_ms) >= 50U) {
            last_motion_read_ms = now_ms;
            if (round_motion_read(&sample)) {
                last_motion_success_ms = now_ms;
                {
                    const float d = (sample.x_g > prev_ax ? sample.x_g - prev_ax : prev_ax - sample.x_g) +
                                    (sample.y_g > prev_ay ? sample.y_g - prev_ay : prev_ay - sample.y_g) +
                                    (sample.z_g > prev_az ? sample.z_g - prev_az : prev_az - sample.z_g);
                    move_ema = move_ema * 0.99f + d * 0.01f;
                    prev_ax = sample.x_g;
                    prev_ay = sample.y_g;
                    prev_az = sample.z_g;
                }
                const round_gesture_t gesture = round_reactions_update(
                    &gestures, sample.x_g, sample.y_g, sample.z_g, now_ms);
                round_motion_sample_t spin_rate;
                if (round_motion_read_gyro(&spin_rate)) {
                    round_reactions_update_gyro(&gestures, spin_rate.z_g, now_ms);
                }
#if ROUND_DEBUG_MOTION
                round_motion_sample_t gyro = {0, 0, 0};
                const bool have_gyro = round_motion_read_gyro(&gyro);
                ESP_LOGI(TAG, "mot %.2f %.2f %.2f gyro=%d %.1f %.1f %.1f rock=%.2f spin=%.2f soothed=%d dizzy=%d",
                         sample.x_g, sample.y_g, sample.z_g, have_gyro, gyro.x_g, gyro.y_g, gyro.z_g,
                         gestures.rock, gestures.spin, gestures.soothed, gestures.dizzy);
#endif
                if ((uint32_t)(now_ms - last_motion_log_ms) >= 1000U) {
                    last_motion_log_ms = now_ms;
                    ESP_LOGI(TAG, "accel x=%.2fg y=%.2fg z=%.2fg still=%lums",
                             sample.x_g, sample.y_g, sample.z_g,
                             (unsigned long)round_reactions_still_ms(&gestures,
                                                                       now_ms));
                }
                if (gesture != ROUND_GESTURE_NONE) {
                    ESP_LOGI(TAG, "gesture=%s", gesture_name(gesture));
                    if (gesture == ROUND_GESTURE_JOLT) { rough += 1.0f; }
                    if (gesture == ROUND_GESTURE_SHAKE) { rough += 2.0f; }
                    uint32_t duration_ms;
                    const pet_behavior_id_t next = face_for_gesture(
                        gesture, &duration_ms);
                    /* A full shake stays visible despite its later jolts. */
                    /* Happy and curious are light: not while another reaction runs, and
                     * not within 4 s of the last one, so the face does not flicker. */
                    const bool light = next == PET_HAPPY || next == PET_CURIOUS;
                    const uint32_t pause_ms = affection >= 15.0f ? 1500U : 4000U;   /* a loved pet is quicker to smile */
                    const bool rested = !reacting && !sulky &&                      /* a roughly handled one is not */
                        (reaction_ended_ms == 0 || (uint32_t)(now_ms - reaction_ended_ms) >= pause_ms);
                    if (next != PET_NEUTRAL && (!light || rested) &&
                        (next == PET_STARTLED || !reacting ||
                         (reaction != PET_ANGRY && reaction != PET_STARTLED) ||
                         next == PET_ANGRY)) {
                        reaction = next;
                        reaction_duration_ms = duration_ms;
                        reaction_started_ms = now_ms;
                        reacting = true;
                        reaction_started = true;
                    }
                }
            }
        }

        /* Touch is only logged: the face keeps a persistent picture, so a
         * diagnostic cross drawn over it would never be wiped. */
        round_touch_point_t touch;
        if (round_touch_read(&touch)) {
            ESP_LOGI(TAG, "touch x=%u y=%u gesture=0x%02x",
                     touch.x, touch.y, touch.gesture);
        }

        if (reacting &&
            (uint32_t)(now_ms - reaction_started_ms) >= reaction_duration_ms) {
            reacting = false;
            reaction_ended_ms = now_ms;
        }

        /* Even boredom and sleep come from measured stillness, not a demo timer. */
        const bool motion_live = motion_ready && gestures.has_sample &&
            (uint32_t)(now_ms - last_motion_success_ms) < 1000U;
        /* How it has been treated lately fades with time: roughness over about 3 minutes, being
         * rocked over about 5. */
        const float frame_s = (float)FRAME_PERIOD_MS / 1000.0f;
        rough -= rough * frame_s / 180.0f;
        if (motion_live && round_reactions_soothed(&gestures)) { affection += frame_s; }
        affection -= affection * frame_s / 300.0f;
        if (rough >= 4.0f) { sulky = true; } else if (rough < 2.0f) { sulky = false; }
        /* Held upright in a hand for a good while: it strikes a pose and looks pleased. */
        const bool holding = motion_live && sample.y_g > 0.7f && move_ema >= 0.018f && move_ema <= 0.20f && !sulky;
        if (holding) { held_ms += (float)FRAME_PERIOD_MS; } else if (held_ms > 0.0f) { held_ms -= 2.0f * (float)FRAME_PERIOD_MS; }
        if (held_ms < 0.0f) { held_ms = 0.0f; }
        pet_behavior_id_t base = PET_NEUTRAL;
        if (motion_live) {
            const int8_t zone = round_reactions_tilt_zone(&gestures);
            if (zone < 0) { base = PET_LOOK_LEFT; }
            if (zone > 0) { base = PET_LOOK_RIGHT; }
            if (zone == 0) {
                const uint32_t still_ms = round_reactions_still_ms(
                    &gestures, now_ms);
                if (still_ms >= 300000U) { base = PET_ASLEEP; }
                else if (still_ms >= 120000U) { base = PET_SLEEPY; }
                else if (still_ms >= 30000U) { base = PET_BORED; }
            }
        }
        /* Turned over and held there: indignant. Rocked gently: soothed. */
        if (motion_live) {
            if (sample.y_g < -0.75f) {
                if (inverted_since_ms == 0) { inverted_since_ms = now_ms; }
            } else if (sample.y_g > -0.35f) {
                inverted_since_ms = 0;
            }
        } else {
            inverted_since_ms = 0;
        }
        if (inverted_since_ms != 0 && (uint32_t)(now_ms - inverted_since_ms) >= 700U) {
            base = PET_UPSIDE_DOWN;
        } else if (motion_live && round_reactions_soothed(&gestures)) {
            base = PET_SOOTHED;
        } else if (held_ms >= 45000.0f) {
            base = PET_HAPPY;
        }
        /* Not picked up for a long time: lonely. */
        const bool lonely = motion_live &&
            round_reactions_still_ms(&gestures, now_ms) >= ROUND_LONELY_AFTER_MS;
        look_face_set_lonely(lonely);
        /* Coming out of sleep: wake up first, then whatever else. After being lonely, the
         * first thing it feels is joy. */
        if ((last_natural_base == PET_ASLEEP || last_natural_base == PET_SLEEPY) &&
            base != PET_ASLEEP && base != PET_SLEEPY) {
            reaction = was_lonely ? PET_HAPPY : PET_WAKE_UP;
            reaction_duration_ms = was_lonely ? 2500U : 1800U;
            reaction_started_ms = now_ms;
            reacting = true;
            reaction_started = true;
        }
        last_natural_base = base;
        was_lonely = lonely;
        const bool dizzy_now = motion_live &&
            (round_reactions_dizzy(&gestures) || now_ms < dizzy_preview_until_ms);
        if (dizzy_now) {
            dizzy_acc_ms += (float)FRAME_PERIOD_MS;
        } else if (dizzy_acc_ms > 0.0f) {
            dizzy_acc_ms -= 0.5f * (float)FRAME_PERIOD_MS;
        }
        if (dizzy_acc_ms >= 6000.0f) {      /* spun for six seconds: it feels sick for a while */
            sick_until_ms = now_ms + 9000U;
            dizzy_acc_ms = 0.0f;
        }
        look_face_set_dizzy(dizzy_now);
        look_face_set_sick(!dizzy_now && (int32_t)(now_ms - sick_until_ms) < 0 && sick_until_ms != 0);
#if ROUND_CHARGE_ON_USB
        /* A computer on the USB port: show the charging face (reactions still win). */
        static bool usb_was_connected;
        const bool usb_now = usb_serial_jtag_is_connected();
        if (usb_now != usb_was_connected) {
            usb_was_connected = usb_now;
            ESP_LOGI(TAG, "USB host %s", usb_now ? "connected: charging face" : "gone");
        }
        /* The charging face is for a board that is lying still on its cable. Pick it up or
         * move it and everything else shows again. */
        const bool resting = !motion_live || round_reactions_still_ms(&gestures, now_ms) >= 6000U;
        if (usb_now && resting && base != PET_UPSIDE_DOWN && base != PET_SOOTHED) { base = PET_CHARGING; }
#endif
        const pet_behavior_id_t visible = reacting ? reaction : base;
        if (visible != shown || reaction_started) {
            shown = visible;
            shown_started_ms = now_ms;
            ESP_LOGI(TAG, "face=%u", (unsigned)visible);
        }
        /* Switched on: asleep for a moment, then it wakes up and looks around. */
        const uint32_t since_boot = now_ms - boot_ms;
        const pet_behavior_id_t face_id = since_boot < 700U ? PET_ASLEEP
                                        : (since_boot < 2500U ? PET_WAKE_UP : visible);
        const pet_view_t view = {
            .id = face_id,
            .priority = reacting ? PET_PRIORITY_P1 : PET_PRIORITY_P2,
            .source = reacting ? PET_SOURCE_MOTION : PET_SOURCE_NONE,
            .elapsed_ms = now_ms - shown_started_ms,
            .duration_ms = reacting ? reaction_duration_ms : 0,
            .battery_percent = PET_BATTERY_UNKNOWN,
            .tilt_x = motion_live ? tilt_percent(sample.x_g) : 0,
            .tilt_y = motion_live ? tilt_percent(sample.y_g) : 0,
        };
        /* Backlight: full when awake, dimmer when sleepy or asleep, off after a while
         * asleep. It fades down slowly and comes back quickly. */
        if (visible == PET_ASLEEP) {
            if (asleep_since_ms == 0) { asleep_since_ms = now_ms; }
        } else {
            asleep_since_ms = 0;
        }
        int wanted = 255;
        if (visible == PET_SLEEPY) { wanted = ROUND_BL_SLEEPY; }
        if (visible == PET_ASLEEP) {
            /* A lonely pet keeps its screen faintly on: it wants to be noticed. */
            wanted = lonely || (uint32_t)(now_ms - asleep_since_ms) < ROUND_BL_OFF_AFTER_MS ? ROUND_BL_ASLEEP : 0;
        }
        if (wanted != backlight) {
            const int step = wanted > backlight ? 24 : 3;
            backlight += wanted > backlight ? (wanted - backlight < step ? wanted - backlight : step)
                                            : -(backlight - wanted < step ? backlight - wanted : step);
            round_display_set_backlight((uint8_t)backlight);
        }

        look_face_set_motion(motion_live, sample.x_g, sample.y_g, sample.z_g);
        if (backlight == 0 && wanted == 0) {
            continue; /* the screen is dark: nothing to draw until the pet wakes */
        }
        const esp_err_t err = look_face_render(&view, now_ms);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Face render failed: %s", esp_err_to_name(err));
        }
    }
}
