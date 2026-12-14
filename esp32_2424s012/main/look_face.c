#include "look_face.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "board_config.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "oled_display.h"
#include "round_display.h"

/*
 * Geometry comes straight from the Figma file "pet" (head = 405 x 404 at
 * 571,235). One Figma pixel is FIG_SCALE screen pixels and the head centre lands
 * on the centre of the 240 x 240 glass.
 *
 * Every emotion is one expr_t: the numbers measured from its Figma frame (how
 * tall the white eyes are, how big the pupils, where the cheeks sit, which brows
 * show). The face eases from one expr_t to the next, so every change is a morph,
 * not a cut. The neutral face is the one that follows the tilt of the board.
 *
 * The ESP32-C3 has no FPU, so floats are used per element (a few dozen per
 * frame) and per screen column of the white shape; per-pixel work is integer
 * fixed point.
 */
#define FIG_HEAD_CX 773.5f
#define FIG_HEAD_CY 437.0f
#define FIG_SCALE (240.0f / 405.0f)
#define GLASS_C 119.5f

#define RGB565(r, g, b) \
    ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
/* The panel takes the high byte first; ESP32-C3 stores uint16_t low byte first. */
#define PANEL(c) ((uint16_t)((((c) << 8) | ((c) >> 8)) & 0xFFFF))

#define COL_HEAD  RGB565(0xEF, 0xE7, 0xDC)
#define COL_BLACK RGB565(0x00, 0x00, 0x00)
#define COL_SHINE RGB565(0xFF, 0xFF, 0xFF)
#define COL_ZZ    RGB565(0x4A, 0x4A, 0x4A)
#define COL_DROP  RGB565(0x7F, 0xD6, 0xFF)
#define COL_HEART RGB565(0xFF, 0x4D, 0x6D)

/* ---- the white shape (Figma "Eyes" vector, 262 x 147) ---- */
#define W_WIDTH 262
#define W_HEIGHT 147.0f
#define W_CX 131.0f           /* shape centre, local */
#define W_CY 73.5f
#define W_CY_Q4 1176          /* W_CY in 1/16 px, the units of the table */
#define W_K 2                 /* table entries per local pixel */
#define W_N (W_WIDTH * W_K + 1)

/* Two 143 x 147 ellipses overlapping by 24 px, joined by a rounded waist. */
#define W_RX 71.5f
#define W_RY 73.5f
#define W_LEFT_CX 71.5f
#define W_RIGHT_CX 190.5f
#define W_FIL_AX 115.5f       /* where the waist curve leaves the left ellipse */
#define W_FIL_BX 146.5f       /* where it joins the right ellipse */
#define W_FIL_Y 15.6f

static int16_t s_top_q4[W_N]; /* top edge, local y in 1/16 px; bottom is mirrored */

/* Pupil centres at rest, Figma px. The highlight sits at (-1, -11) * size / 44. */
static const float PUPIL_REST_X[2] = {748.0f, 800.0f};
#define PUPIL_REST_Y 402.0f

/* ---- one emotion ---- */
typedef struct {
    float eye_cx, eye_cy, eye_sx, eye_h;   /* white part: centre, x scale, height */
    float eye_r, eye_g, eye_b;             /* its colour */
    float pd, pdx, pdy;                    /* pupils: diameter and shift from rest */
    float cw, ch, cxl, cxr, cyl, cyr;      /* cheeks: size and centres */
    float ck_r, ck_g, ck_b;                /* their colour */
    float lid_h;                           /* bored lids: height at the ends, 0 = none */
    float brow_arc, brow_v, brow_cur, zz;  /* what is drawn on top, 0..1 */
    float breath;                          /* how strongly the face breathes, 0..1 */
    float batt;                            /* battery icon, 0..1 (charging) */
    float blink;                           /* lid closing, 0..1: set per frame, never in the table */
    float brow_hi;                         /* the high brow of a startled face, 0..1 */
    float drop;                            /* sweat drop, 0..1 */
    float hearts;                          /* floating hearts, 0..1 */
    float dizzy;                           /* spinning spirals in the eyes, 0..1 */
    float flip;                            /* 1 = the whole face turned over (upside down) */
    float mouth;                           /* the open mouth of a yawn, 0..1: per frame only */
    float brow_sad;                        /* sad brows, raised at the inner ends, 0..1 */
    float wink_side;                       /* per frame: -1 left eye only, +1 right eye only, 0 both */
    float mouth_scale;                     /* per frame: 0 = normal, else a factor on the mouth size */
    float head_tint;                       /* 0..1, how green the face has gone (feeling sick) */
} expr_t;
#define EXPR_FIELDS (sizeof(expr_t) / sizeof(float))

enum {
    EM_NEUTRAL, EM_HAPPY, EM_SURPRISED, EM_ANGRY, EM_CURIOUS,
    EM_BORED, EM_SLEEPY, EM_ASLEEP, EM_CHARGING,
    EM_STARTLED, EM_WAKING, EM_UPSIDE, EM_SOOTHED, EM_DIZZY, EM_LONELY, EM_SICK, EM_COUNT
};

#define WHITE 251.0f, 251.0f, 251.0f
#define PINK 244.0f, 160.0f, 176.0f

/* Numbers read from the frames in the Figma "Emotions" section. */
static const expr_t EXPR[EM_COUNT] = {
    [EM_NEUTRAL]   = {774, 412.5f, 1, 147, WHITE, 44.0f, 0, 0,    67, 49, 630.5f, 916.5f, 471.5f, 471.5f, PINK, 0,  0, 0, 0, 0},
    [EM_HAPPY]     = {774, 420.0f, 1, 84,  WHITE, 44.0f, 0, 8,    84, 80, 630.5f, 916.5f, 458.0f, 458.0f, PINK, 0,  0, 0, 0, 0},
    [EM_SURPRISED] = {774, 410.0f, 1, 178, WHITE, 25.5f, 0, -4,   56, 44, 630.5f, 916.5f, 478.0f, 478.0f, PINK, 0,  1, 0, 0, 0},
    [EM_ANGRY]     = {774, 412.5f, 1, 67,  WHITE, 35.2f, 0, 6,    77, 76, 621.5f, 922.5f, 437.0f, 446.0f, 255.0f, 1.0f, 50.0f, 0,  0, 1, 0, 0},
    [EM_CURIOUS]   = {774, 408.0f, 1, 160, WHITE, 37.4f, 24, -18, 67, 49, 630.5f, 916.5f, 471.5f, 471.5f, PINK, 0,  0, 0, 1, 0},
    [EM_BORED]     = {774, 412.5f, 1, 147, WHITE, 41.8f, -10, 22, 63.7f, 46.5f, 630.5f, 916.5f, 471.45f, 471.45f, PINK, 94, 0, 0, 0, 0},
    [EM_SLEEPY]    = {774, 412.5f, 1, 147, WHITE, 34.0f, -6, 44,  64, 46, 630.5f, 916.5f, 474.0f, 474.0f, PINK, 116, 0, 0, 0, 0, 0.5f},
    [EM_ASLEEP]    = {774, 420.0f, 1, 16,  43.0f, 43.0f, 43.0f, 0, 0, 0, 67, 49, 630.5f, 916.5f, 474.0f, 474.0f, PINK, 0,  0, 0, 0, 1, 1.0f},
    /* Plugged in: the new sleepy face (half shut, calm) with the battery filling up below. */
    [EM_CHARGING]  = {774, 412.5f, 1, 147, WHITE, 34.0f, -6, 44,  64, 46, 630.5f, 916.5f, 474.0f, 474.0f, PINK, 116, 0, 0, 0, 0, 0.0f, 1.0f},
    /* Fields after PINK: lid, brow arc, brow V, curious brows, zz, breath, battery, blink,
     * high brow, drop, hearts, dizzy, flip. */
    /* Falling: huge eyes, tiny pupils, a high brow and a sweat drop. */
    [EM_STARTLED]  = {774, 405.0f, 1, 196, WHITE, 16.0f, 0, -2,   50, 40, 630.5f, 916.5f, 484.0f, 484.0f, PINK, 0,  0, 0, 0, 0, 0, 0, 0, 1.0f, 1.0f},
    /* Waking up: half-open lids, soft pupils. */
    [EM_WAKING]    = {774, 412.5f, 1, 147, WHITE, 38.0f, 0, 22,   67, 49, 630.5f, 916.5f, 473.0f, 473.0f, PINK, 74},
    /* Upside down: the whole face turned over, pupils sunk toward the "floor". */
    [EM_UPSIDE]    = {774, 412.5f, 1, 147, WHITE, 44.0f, 0, 26,   67, 49, 630.5f, 916.5f, 471.5f, 471.5f, PINK, 0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1.0f},
    /* Soothed: half-shut lids, big warm cheeks, little hearts. */
    [EM_SOOTHED]   = {774, 412.5f, 1, 147, WHITE, 40.0f, 0, 20,   90, 84, 630.5f, 916.5f, 470.0f, 470.0f, 242.0f, 124.0f, 152.0f, 64, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1.0f},
    /* Dizzy: spirals instead of pupils. */
    /* Lonely: not picked up for an hour. Flatter eyes, pupils looking down, sad brows. */
    [EM_LONELY]    = {774, 426.0f, 1, 120, WHITE, 44.0f, 0, 26, 56, 44, 630.5f, 916.5f, 480.0f, 480.0f, 242.0f, 180.0f, 190.0f, 0, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0, 1.0f},
    /* Sick, after too much spinning: a green face, half-shut eyes, small pupils. */
    [EM_SICK]      = {774, 418.0f, 1, 130, WHITE, 30.0f, 0, 20,   56, 44, 630.5f, 916.5f, 478.0f, 478.0f, 186.0f, 210.0f, 170.0f, 70, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1.0f},
    [EM_DIZZY]     = {774, 412.5f, 1, 147, WHITE, 0.0f, 0, 0,     67, 49, 630.5f, 916.5f, 471.5f, 471.5f, PINK, 0,  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1.0f},
};

/* ---- the neutral face: look-around poses ---- */
typedef struct {
    float pdx, pdy, ps;   /* pupils: shift (Figma px) and scale */
    float wdx, wdy, ws;   /* white part */
    float cdx, cdy, cs;   /* cheeks */
} pose_t;

enum { P_CENTRE, P_BREATH, P_RIGHT, P_LEFT, P_UP, P_DOWN };
static const pose_t POSES[] = {
    [P_CENTRE] = {0, 0, 1.00f,   0, 0, 1.00f,   0, 0, 1.00f},
    [P_BREATH] = {0, 0, 1.00f,   0, 0, 1.03f,   0, -1, 1.07f},
    [P_RIGHT]  = {40, 0, 1.10f,  12, 0, 1.04f,  7, 0, 1.10f},
    [P_LEFT]   = {-40, 0, 1.10f, -12, 0, 1.04f, -7, 0, 1.10f},
    [P_UP]     = {0, -28, 1.10f, 0, -9, 1.04f,  0, -5, 1.10f},
    [P_DOWN]   = {0, 30, 1.10f,  0, 9, 1.04f,   0, 5, 1.10f},
};

typedef struct {
    uint8_t pose;
    uint16_t hold_ms;     /* stay on this pose ... */
} step_t;

#define MOVE_MS 450U      /* ... then glide to the next one */
static const step_t STEPS[] = {
    {P_CENTRE, 600}, {P_RIGHT, 800},
    {P_BREATH, 600}, {P_LEFT, 800},
    {P_CENTRE, 600}, {P_UP, 800},
    {P_BREATH, 600}, {P_DOWN, 800},
};
#define STEP_COUNT (sizeof(STEPS) / sizeof(STEPS[0]))

/* ---- tilt control ---- */
/* Flip a sign if the eyes look the wrong way on the finished keychain. */
#define LOOK_SIGN_X (-1.0f)   /* x_g is negative when the right side goes down (display now un-mirrored) */
#define LOOK_FULL_G 0.60f     /* sideways: this much tilt sends the eyes all the way */
#define LOOK_DEAD_G 0.06f     /* sideways: ignore the last few degrees of wobble */
/* Up and down. Lying on the table (glass up, z_g = +1) and hanging straight
 * (y_g = +1) are both "level": the eyes stay centred anywhere in between.
 *  - up:   the top edge dips below the horizon (y_g < 0), past lying flat;
 *  - down: the glass tips toward the floor (z_g < 0). */
#define LOOK_UP_START_G 0.15f    /* y_g must fall this far below zero ... */
#define LOOK_UP_FULL_G 0.75f     /* ... and this far for the eyes to go all the way up */
#define LOOK_DOWN_START_G 0.30f  /* z_g must fall this far below zero ... */
#define LOOK_DOWN_FULL_G 0.90f   /* ... and this far for all the way down */
#define LOOK_REST_Y 0.10f        /* the eyes sit a little low when level */
#define LOOK_SMOOTH_MS 80.0f     /* the eyes ease toward the target in about this time */

/* Sleep: one breath every 3.6 s; a z floats up on each one. */
#define BREATH_MS 3600.0f
#define ZZ_RISE 34.0f             /* how far a z climbs, Figma px */

#define EASE_GAZE_MS 25.0f       /* the face follows a moving gaze almost at once */
#define TRANSITION_MS 700U       /* a change of emotion is one eased move this long */

static const char *TAG = "look_face";

static bool s_full_repaint = true;
static bool s_started;
static uint32_t s_t0_ms;
static uint32_t s_cycle_ms;
static uint32_t s_last_ms;
static uint32_t s_anim_ms;           /* time since start, for the breathing and the z's */
static uint32_t s_last_draw_ms;

/* Blinking, in every emotion: a slow, sleepy blink - close in 260 ms, stay shut 120 ms, open in
 * 380 ms (about 0.76 s in all); every 2.8 to 6.3 s after the previous one, and now and then twice in
 * a row. It used to be a quick 80 / 30 / 120 ms blink. */
/* How far the lid comes down when it is fully shut: below the shadow of the eyes. */
#define BLINK_LID 178.0f
#define BLINK_CLOSE_MS 260U
#define BLINK_HOLD_MS 120U
#define BLINK_OPEN_MS 380U
static bool s_blinking;
static uint32_t s_blink_start_ms;
static uint32_t s_next_blink_ms;

static bool s_motion_live;
static bool s_dizzy;                   /* the board is being spun: spirals in the eyes */
static bool s_lonely;                  /* nobody has picked it up for a long time */
static bool s_sick;                    /* it was spun too long */

/* Little things that make it feel alive, each on its own random clock. */
#define SNEEZE_MS 1300U
static bool s_sneezing;
static uint32_t s_sneeze_start_ms, s_next_sneeze_ms;
static bool s_hiccuping;
static uint32_t s_hiccup_start_ms, s_next_hiccup_ms;
static int s_wink_side;                /* which eye is winking in the blink that is running */
static bool s_force_wink;              /* a happy or curious face winks soon after it appears */

/* A bump from outside (a table knocked, a step nearby): the pupils glance that way. */
static float s_prev_ax, s_prev_ay, s_prev_az;
static bool s_prev_acc_valid;
static float s_nudge_x;
static uint32_t s_nudge_until_ms;

/* Springy pupils: they chase the gaze on a spring, so they lag a little, overshoot and
 * settle with a wobble. The white part and the cheeks keep the plain smoothed gaze. */
#define SPRING_W 15.0f          /* stiffness, rad/s */
#define SPRING_ZETA 0.38f       /* below 1, so it overshoots */
#define SPRING_MAX 1.12f        /* how far past the Figma extremes a wobble may go */
static float s_pup_x, s_pup_y, s_pup_vx, s_pup_vy;

/* Looking around while the board is still: a short glance somewhere, then back. */
#define GLANCE_AFTER_STILL_MS 2500U
static float s_prev_tx, s_prev_ty;
static uint32_t s_last_move_ms;
static uint32_t s_next_glance_ms;
static uint32_t s_glance_until_ms;
static float s_glance_x, s_glance_y;

/* A yawn now and then while bored: the lids drop, the face stretches, a mouth opens. */
#define YAWN_MS 2400U
static bool s_yawning;
static uint32_t s_yawn_start_ms;
static uint32_t s_next_yawn_ms;
static float s_target_x, s_target_y;   /* -1..1, from the accelerometer */
static float s_gaze_x, s_gaze_y;       /* smoothed */

static expr_t s_cur;                   /* what is on the way to the target */
static expr_t s_from;                  /* where the running transition started */
static int s_emotion = -1;             /* the emotion the transition is heading to */
static bool s_in_transition;
static uint32_t s_trans_start_ms;
static expr_t s_drawn;                 /* what the glass shows */
static bool s_have_cur;
static bool s_have_drawn;

/* Rows the primitives may write; the caller keeps these around the face. */
static int g_top = 0;
static int g_bot = ROUND_LCD_HEIGHT - 1;
/* The whole face is drawn turned over, by mapping Figma coordinates through a half turn
 * about the centre of the glass. The eye shape is symmetric, so only the things that
 * have a direction (shadows, lids) need to know. */
static bool g_flip;
/* The colour of the head: cream, or greenish when the pet feels sick. Everything painted
 * "in the colour of the head" (the lids, the battery's inside) uses these. */
static uint16_t g_head_plain = RGB565(0xEF, 0xE7, 0xDC);
static uint16_t g_head_px = PANEL(RGB565(0xEF, 0xE7, 0xDC));

/* ---------------------------------------------------------------------- */
/* pixels                                                                  */
/* ---------------------------------------------------------------------- */

/* Mixes `src` (plain RGB565) into a frame-buffer pixel (byte-swapped RGB565).
 * `a` is 0..256. */
static inline uint16_t blend_px(uint16_t dst_swapped, uint16_t src, int a)
{
    if (a >= 256) { return PANEL(src); }
    const uint16_t d = (uint16_t)((dst_swapped << 8) | (dst_swapped >> 8));
    const int dr = d >> 11, dg = (d >> 5) & 63, db = d & 31;
    const int sr = src >> 11, sg = (src >> 5) & 63, sb = src & 31;
    const int ia = 256 - a;
    const int r = (dr * ia + sr * a) >> 8;
    const int g = (dg * ia + sg * a) >> 8;
    const int b = (db * ia + sb * a) >> 8;
    return PANEL((uint16_t)((r << 11) | (g << 5) | b));
}

static uint16_t rgb565f(float r, float g, float b)
{
    const int ri = r < 0 ? 0 : (r > 255 ? 255 : (int)(r + 0.5f));
    const int gi = g < 0 ? 0 : (g > 255 ? 255 : (int)(g + 0.5f));
    const int bi = b < 0 ? 0 : (b > 255 ? 255 : (int)(b + 0.5f));
    return RGB565(ri, gi, bi);
}

static inline float to_screen_x(float fx)
{
    const float x = GLASS_C + (fx - FIG_HEAD_CX) * FIG_SCALE;
    return g_flip ? 2.0f * GLASS_C - x : x;
}
static inline float to_screen_y(float fy)
{
    const float y = GLASS_C + (fy - FIG_HEAD_CY) * FIG_SCALE;
    return g_flip ? 2.0f * GLASS_C - y : y;
}

/*
 * An anti-aliased ellipse. For each pixel in its bounding box the implicit
 * value f = (dx/rx)^2 + (dy/ry)^2 is computed in fixed point (1.0 = 2^24); the
 * distance to the edge is about (1 - f) * r / 2 pixels, which becomes coverage.
 * `soft` is the half width of the blurred edge in pixels (0.5 is a plain edge);
 * `max_alpha` (0..256) scales the whole ellipse.
 */
static void draw_ellipse(uint16_t *frame, float cx, float cy, float rx, float ry,
                         uint16_t colour, int max_alpha, float soft)
{
    if (rx < 0.3f || ry < 0.3f) { return; }
    if (soft < 0.5f) { soft = 0.5f; }
    const float reff = 0.5f * (rx + ry);
    const float grow = soft + 2.0f;
    int x0 = (int)floorf(cx - rx - grow), x1 = (int)ceilf(cx + rx + grow);
    int y0 = (int)floorf(cy - ry - grow), y1 = (int)ceilf(cy + ry + grow);
    if (x0 < 0) { x0 = 0; }
    if (x1 > ROUND_LCD_WIDTH - 1) { x1 = ROUND_LCD_WIDTH - 1; }
    if (y0 < g_top) { y0 = g_top; }
    if (y1 > g_bot) { y1 = g_bot; }

    const int cxq = (int)(cx * 16.0f + 0.5f);
    const int cyq = (int)(cy * 16.0f + 0.5f);
    const int irx = (int)(4096.0f / rx);
    const int iry = (int)(4096.0f / ry);
    const int ka = (int)(reff * 64.0f / soft);
    const float edge = 1.0f + (soft + 1.0f) / reff;
    const int f_max = (int)(edge * edge * 16777216.0f);

    for (int y = y0; y <= y1; ++y) {
        const int v = ((y * 16 + 8 - cyq) * iry) >> 4; /* Q12 */
        const int fv = v * v;
        uint16_t *row = &frame[y * ROUND_LCD_WIDTH];
        for (int x = x0; x <= x1; ++x) {
            const int u = ((x * 16 + 8 - cxq) * irx) >> 4; /* Q12 */
            const int f = u * u + fv;
            if (f >= f_max) { continue; }
            const int g = (16777216 - f) >> 8;            /* Q16 */
            int a = 128 + ((g * ka) >> 16);
            if (a <= 0) { continue; }
            if (a > 255) { a = 256; }
            a = (a * max_alpha) >> 8;
            if (a <= 0) { continue; }
            row[x] = blend_px(row[x], colour, a);
        }
    }
}

/*
 * Paints the eye shape in one colour, column by column. The shape has one
 * vertical span per x, so each screen column looks up its top edge (the bottom
 * mirrors it); two sub-columns per pixel give horizontal anti-aliasing and the
 * fractional edge rows give vertical anti-aliasing. `kx` and `ky` are screen px
 * per local px, so the same table gives every height the Figma frames use.
 *
 * With soft > 0 the top and bottom edges are blurred over +-soft pixels: that is
 * the drop shadow. The blur is a box ramp, which is what a Gaussian looks like at
 * this size. `max_alpha` (0..256) scales the whole thing, so 64 is 25 % opacity.
 */
static void draw_shape(uint16_t *frame, float kx, float ky, float cxs, float cys,
                       uint16_t colour, int max_alpha, float soft)
{
    const float inv_kx = 1.0f / kx;
    const float reach_rows = soft + 2.0f;
    if (cys + W_CY * ky + reach_rows < (float)g_top ||
        cys - W_CY * ky - reach_rows > (float)(g_bot + 1)) {
        return; /* nothing of this shape lands in the rows being redrawn */
    }
    const int margin = soft > 0.0f ? 4 : 1;
    int xa = (int)floorf(cxs - W_CX * kx) - margin;
    int xb = (int)ceilf(cxs + W_CX * kx) + margin;
    if (xa < 0) { xa = 0; }
    if (xb > ROUND_LCD_WIDTH - 1) { xb = ROUND_LCD_WIDTH - 1; }
    const int softq = (int)(soft * 256.0f + 0.5f);
    const int ksoft = softq > 0 ? (int)(128.0f * 65536.0f / (2.0f * (float)softq)) : 0;
    const int lo_q = g_top * 256, hi_q = (g_bot + 1) * 256;
    const int kyq = (int)(ky * 65536.0f + 0.5f);   /* screen px per local px, Q16 */
    const int cy_q = (int)(cys * 256.0f);          /* centre row, 1/256 px */
    /* Table index of the first sub-column, Q16, then one step per half pixel. */
    int iq = (int)(((W_CX + ((float)xa + 0.25f - cxs) * inv_kx) * (float)W_K) * 65536.0f);
    const int istep = (int)(inv_kx * 65536.0f);

    /* Everything per sub-column below is integer maths: the C3 does float maths in
     * software, and this loop runs hundreds of times per shape. */
    uint16_t cov[ROUND_LCD_HEIGHT + 2];
    memset(cov, 0, sizeof(cov));
    for (int x = xa; x <= xb; ++x) {
        int rmin = ROUND_LCD_HEIGHT, rmax = -1;
        for (int sub = 0; sub < 2; ++sub, iq += istep) {
            int i = (iq + 32768) >> 16;
            if (soft > 0.0f) {
                /* Past the ends the shape has no height; the blur still reaches. */
                if (i < 0) { i = 0; }
                if (i >= W_N) { i = W_N - 1; }
            } else if (i < 0 || i >= W_N) {
                continue;
            }
            const int dy_q = (((int)s_top_q4[i] - W_CY_Q4) * kyq) >> 12;
            const int yt = cy_q + dy_q;               /* top edge, 1/256 px */
            const int yb = cy_q - dy_q;               /* bottom edge */

            if (soft <= 0.0f) {
                const int t = yt < lo_q ? lo_q : yt;
                const int b = yb > hi_q ? hi_q : yb;
                if (b <= t) { continue; }
                const int r0 = t >> 8, r1 = b >> 8;
                if (r0 < rmin) { rmin = r0; }
                if (r1 > rmax) { rmax = r1; }
                if (r0 == r1) {
                    cov[r0] = (uint16_t)(cov[r0] + ((b - t) >> 1));
                } else {
                    cov[r0] = (uint16_t)(cov[r0] + ((256 - (t & 255)) >> 1));
                    for (int r = r0 + 1; r < r1; ++r) { cov[r] = (uint16_t)(cov[r] + 128); }
                    cov[r1] = (uint16_t)(cov[r1] + ((b & 255) >> 1));
                }
                continue;
            }

            /* Soft edges (the shadow): coverage of a row is (top ramp) + (bottom ramp) - 1. */
            int r0 = (yt - softq) >> 8, r1 = (yb + softq + 255) >> 8;
            if (r0 < g_top) { r0 = g_top; }
            if (r1 > g_bot) { r1 = g_bot; }
            if (r1 < r0) { continue; }
            if (r0 < rmin) { rmin = r0; }
            if (r1 > rmax) { rmax = r1; }
            const int top_lo = yt - softq, top_hi = yt + softq;
            const int bot_lo = yb - softq, bot_hi = yb + softq;
            for (int r = r0; r <= r1; ++r) {
                const int ycq = r * 256 + 128;
                int c128;
                if (ycq >= top_hi && ycq <= bot_lo) {
                    c128 = 128;                          /* inside, away from edges */
                } else {
                    int ct = ((ycq - top_lo) * ksoft) >> 16;
                    int cb = ((bot_hi - ycq) * ksoft) >> 16;
                    ct = ct < 0 ? 0 : (ct > 128 ? 128 : ct);
                    cb = cb < 0 ? 0 : (cb > 128 ? 128 : cb);
                    c128 = ct + cb - 128;
                    if (c128 < 0) { c128 = 0; }
                }
                cov[r] = (uint16_t)(cov[r] + c128);
            }
        }
        for (int r = rmin; r <= rmax && r <= g_bot; ++r) {
            int a = (cov[r] * max_alpha) >> 8;
            if (a <= 0) { continue; }
            uint16_t *px = &frame[r * ROUND_LCD_WIDTH + x];
            *px = blend_px(*px, colour, a > 256 ? 256 : a);
        }
        if (rmax >= 0) {
            for (int r = rmin; r <= rmax + 1 && r < ROUND_LCD_HEIGHT + 2; ++r) { cov[r] = 0; }
        }
    }
}

/*
 * A thick line with round ends. Strokes are built in two steps so that a
 * see-through stroke has no dark dots where its pieces overlap: every piece
 * writes its coverage into a small buffer (keeping the larger value), and only
 * then is the whole buffer blended into the picture once, with the stroke's
 * alpha. Distance to a segment is computed in 1/16 px; the edge uses
 * (r^2 - d^2) / (2r) as the signed distance, which needs no square root.
 */
#define STROKE_MAX_W 190
#define STROKE_MAX_H 72
static uint8_t s_stroke_cov[STROKE_MAX_W * STROKE_MAX_H];

static void stroke_piece(int ox, int oy, int bw, int bh, float ax, float ay,
                         float bx, float by, float radius)
{
    const int ax4 = (int)(ax * 16.0f + 0.5f), ay4 = (int)(ay * 16.0f + 0.5f);
    const int bx4 = (int)(bx * 16.0f + 0.5f), by4 = (int)(by * 16.0f + 0.5f);
    const int r4 = (int)(radius * 16.0f + 0.5f);
    if (r4 < 4) { return; }
    int x0 = (int)floorf((float)(ax4 < bx4 ? ax4 : bx4) / 16.0f - radius - 1.0f);
    int x1 = (int)ceilf((float)(ax4 > bx4 ? ax4 : bx4) / 16.0f + radius + 1.0f);
    int y0 = (int)floorf((float)(ay4 < by4 ? ay4 : by4) / 16.0f - radius - 1.0f);
    int y1 = (int)ceilf((float)(ay4 > by4 ? ay4 : by4) / 16.0f + radius + 1.0f);
    if (x0 < ox) { x0 = ox; }
    if (x1 > ox + bw - 1) { x1 = ox + bw - 1; }
    if (y0 < oy) { y0 = oy; }
    if (y1 > oy + bh - 1) { y1 = oy + bh - 1; }

    const int abx = bx4 - ax4, aby = by4 - ay4;
    const int len2 = abx * abx + aby * aby;
    const int r2 = r4 * r4;
    const int reach = r4 + 16;
    const int inv = (int)(8.0f * 65536.0f / (float)r4);
    for (int y = y0; y <= y1; ++y) {
        const int py = y * 16 + 8;
        uint8_t *row = &s_stroke_cov[(y - oy) * bw - ox];
        for (int x = x0; x <= x1; ++x) {
            const int px = x * 16 + 8;
            int t = 0;
            if (len2 > 0) {
                const int dot = (px - ax4) * abx + (py - ay4) * aby;
                if (dot > 0) { t = dot >= len2 ? 256 : (dot << 8) / len2; }
            }
            const int dx = px - (ax4 + ((t * abx) >> 8));
            const int dy = py - (ay4 + ((t * aby) >> 8));
            const int d2 = dx * dx + dy * dy;
            if (d2 > reach * reach) { continue; }
            int a = 128 + (((r2 - d2) * inv) >> 16);
            if (a <= 0) { continue; }
            if (a > 255) { a = 255; }
            if (a > row[x]) { row[x] = (uint8_t)a; }
        }
    }
}

/* A polyline of Figma-px points as one stroke, blended once with `alpha` (0..256). */
static void stroke_figma(uint16_t *frame, const float *pts, int n, float radius_fig,
                         uint16_t colour, int alpha)
{
    if (n < 2 || alpha <= 0) { return; }
    const float radius = radius_fig * FIG_SCALE;
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    for (int i = 0; i < n; ++i) {
        const float x = to_screen_x(pts[2 * i]), y = to_screen_y(pts[2 * i + 1]);
        if (x < minx) { minx = x; }
        if (x > maxx) { maxx = x; }
        if (y < miny) { miny = y; }
        if (y > maxy) { maxy = y; }
    }
    const int ox = (int)floorf(minx - radius - 2.0f), oy = (int)floorf(miny - radius - 2.0f);
    const int bw = (int)ceilf(maxx + radius + 2.0f) - ox + 1;
    const int bh = (int)ceilf(maxy + radius + 2.0f) - oy + 1;
    if (bw > STROKE_MAX_W || bh > STROKE_MAX_H || bw <= 0 || bh <= 0) { return; }
    if (oy + bh - 1 < g_top || oy > g_bot) { return; } /* outside the rows being redrawn */
    memset(s_stroke_cov, 0, (size_t)bw * (size_t)bh);

    for (int i = 0; i + 1 < n; ++i) {
        const float ax = to_screen_x(pts[2 * i]), ay = to_screen_y(pts[2 * i + 1]);
        const float bx = to_screen_x(pts[2 * i + 2]), by = to_screen_y(pts[2 * i + 3]);
        const float len = sqrtf((bx - ax) * (bx - ax) + (by - ay) * (by - ay));
        const int steps = len > 12.0f ? (int)ceilf(len / 12.0f) : 1;
        for (int s = 0; s < steps; ++s) {
            const float t0 = (float)s / (float)steps, t1 = (float)(s + 1) / (float)steps;
            stroke_piece(ox, oy, bw, bh, ax + (bx - ax) * t0, ay + (by - ay) * t0,
                         ax + (bx - ax) * t1, ay + (by - ay) * t1, radius);
        }
    }

    int y0 = oy < g_top ? g_top : oy, y1 = oy + bh - 1 > g_bot ? g_bot : oy + bh - 1;
    int x0 = ox < 0 ? 0 : ox, x1 = ox + bw - 1 > ROUND_LCD_WIDTH - 1 ? ROUND_LCD_WIDTH - 1 : ox + bw - 1;
    for (int y = y0; y <= y1; ++y) {
        const uint8_t *cov = &s_stroke_cov[(y - oy) * bw - ox];
        uint16_t *row = &frame[y * ROUND_LCD_WIDTH];
        for (int x = x0; x <= x1; ++x) {
            const int c = cov[x];
            if (c == 0) { continue; }
            int a = (c * alpha) >> 8;
            if (c >= 254 && alpha >= 256) { a = 256; }
            if (a > 0) { row[x] = blend_px(row[x], colour, a); }
        }
    }
}

/* Samples a cubic Bezier (Figma px) into `out`, appending after `n` points. */
static int bezier_figma(float *out, int n, const float p[8], int segments)
{
    for (int i = (n == 0 ? 0 : 1); i <= segments; ++i) {
        const float t = (float)i / (float)segments, m = 1.0f - t;
        out[2 * n] = m * m * m * p[0] + 3 * m * m * t * p[2] + 3 * m * t * t * p[4] + t * t * t * p[6];
        out[2 * n + 1] = m * m * m * p[1] + 3 * m * m * t * p[3] + 3 * m * t * t * p[5] + t * t * t * p[7];
        ++n;
    }
    return n;
}

/* ---------------------------------------------------------------------- */
/* one picture                                                             */
/* ---------------------------------------------------------------------- */

static void fill_head(uint16_t *frame, int top, int bottom)
{
    const uint16_t head = g_head_px;
    for (int i = top * ROUND_LCD_WIDTH; i < (bottom + 1) * ROUND_LCD_WIDTH; ++i) {
        frame[i] = head;
    }
}

static float smooth(float u);
static float lerp(float a, float b, float t);

static int alpha_of(float amount)
{
    const int a = (int)(amount * 256.0f + 0.5f);
    return a < 0 ? 0 : (a > 256 ? 256 : a);
}

/*
 * The picture is redrawn only where something changed. Its parts are four groups,
 * each with its own rows: the face (eyes, pupils, cheeks, lids), the brows, the
 * z's and the battery. A group that moves on its own clock (z's, battery bars)
 * counts as changed whenever it is visible.
 */
enum { G_FACE, G_BROWS, G_ZZ, G_BATT, G_FX, G_COUNT };

static void extend_band(float *lo, float *hi, float y, float margin)
{
    if (y - margin < *lo) { *lo = y - margin; }
    if (y + margin > *hi) { *hi = y + margin; }
}

/* The screen rows a group can touch, with room for shadows; false if it is not shown.
 * Margins are the same on both sides so the answer is right for a turned-over face too. */
static bool group_rows(const expr_t *e, int group, int *top, int *bottom)
{
    const bool saved_flip = g_flip;
    g_flip = e->flip > 0.5f;
    float lo = 1e9f, hi = -1e9f;
    switch (group) {
    case G_FACE: {
        extend_band(&lo, &hi, to_screen_y(e->eye_cy - e->eye_h * 0.5f), 9.0f);
        extend_band(&lo, &hi, to_screen_y(e->eye_cy + e->eye_h * 0.5f), 9.0f);
        if (e->pd > 0.5f) {
            const float r = e->pd * 0.5f * FIG_SCALE + 3.0f;
            extend_band(&lo, &hi, to_screen_y(PUPIL_REST_Y + e->pdy), r);
        }
        for (int i = 0; i < 2; ++i) {
            const float cy = i == 0 ? e->cyl : e->cyr;
            extend_band(&lo, &hi, to_screen_y(cy - e->ch * 0.5f), 8.0f);
            extend_band(&lo, &hi, to_screen_y(cy + e->ch * 0.5f), 8.0f);
        }
        const float lid_now = e->lid_h + e->blink * (BLINK_LID - e->lid_h);
        if (lid_now > 0.05f) {
            extend_band(&lo, &hi, to_screen_y(318.0f), 3.0f);
            extend_band(&lo, &hi, to_screen_y(318.0f + lid_now + 14.0f), 3.0f);
        }
        break;
    }
    case G_BROWS:
        if (e->brow_arc > 0.01f) { extend_band(&lo, &hi, to_screen_y(256.0f), 1.0f); extend_band(&lo, &hi, to_screen_y(330.0f), 1.0f); }
        if (e->brow_v > 0.01f) { extend_band(&lo, &hi, to_screen_y(310.0f), 1.0f); extend_band(&lo, &hi, to_screen_y(402.0f), 1.0f); }
        if (e->brow_cur > 0.01f) { extend_band(&lo, &hi, to_screen_y(248.0f), 1.0f); extend_band(&lo, &hi, to_screen_y(372.0f), 1.0f); }
        if (e->brow_hi > 0.01f) { extend_band(&lo, &hi, to_screen_y(236.0f), 1.0f); extend_band(&lo, &hi, to_screen_y(318.0f), 1.0f); }
        if (e->brow_sad > 0.01f) { extend_band(&lo, &hi, to_screen_y(306.0f), 1.0f); extend_band(&lo, &hi, to_screen_y(378.0f), 1.0f); }
        break;
    case G_ZZ:
        if (e->zz > 0.01f) { extend_band(&lo, &hi, to_screen_y(232.0f), 1.0f); extend_band(&lo, &hi, to_screen_y(372.0f), 1.0f); }
        break;
    case G_BATT:
        if (e->batt > 0.01f) { extend_band(&lo, &hi, to_screen_y(236.0f), 1.0f); extend_band(&lo, &hi, to_screen_y(342.0f), 1.0f); }
        break;
    default: /* G_FX: sweat drop, hearts, spirals */
        if (e->drop > 0.01f) { extend_band(&lo, &hi, to_screen_y(332.0f), 1.0f); extend_band(&lo, &hi, to_screen_y(422.0f), 1.0f); }
        if (e->hearts > 0.01f) { extend_band(&lo, &hi, to_screen_y(226.0f), 1.0f); extend_band(&lo, &hi, to_screen_y(336.0f), 1.0f); }
        if (e->dizzy > 0.01f) { extend_band(&lo, &hi, to_screen_y(364.0f), 1.0f); extend_band(&lo, &hi, to_screen_y(462.0f), 1.0f); }
        if (e->mouth > 0.01f) { extend_band(&lo, &hi, to_screen_y(512.0f), 2.0f); extend_band(&lo, &hi, to_screen_y(572.0f), 2.0f); }
        break;
    }
    g_flip = saved_flip;
    if (hi < lo) { return false; }
    *top = lo < 0.0f ? 0 : (int)floorf(lo);
    *bottom = hi > (float)(ROUND_LCD_HEIGHT - 1) ? ROUND_LCD_HEIGHT - 1 : (int)ceilf(hi);
    return true;
}

/* Whether the numbers behind a group differ between two states. */
static bool group_differs(const expr_t *a, const expr_t *b, int group)
{
    const float *fa = (const float *)a, *fb = (const float *)b;
    const size_t brow0 = offsetof(expr_t, brow_arc) / sizeof(float);
    const size_t zz0 = offsetof(expr_t, zz) / sizeof(float);
    size_t from, to;
    switch (group) {
    case G_FACE:
        if (a->blink != b->blink || a->flip != b->flip || a->wink_side != b->wink_side ||
            a->mouth_scale != b->mouth_scale) { return true; }
        from = 0;
        to = brow0;
        break;
    case G_BROWS:
        if (a->brow_hi != b->brow_hi || a->brow_sad != b->brow_sad) { return true; }
        from = brow0;
        to = zz0;
        break;
    default: return false; /* z's, battery and effects are timed, not compared */
    }
    for (size_t i = from; i < to; ++i) {
        if (fa[i] != fb[i]) { return true; }
    }
    return false;
}

/* Bored lids: head-coloured, curved at the bottom, sliding down from the top (from the
 * bottom when the face is turned over). The left and right eye can have different lids,
 * which is what a wink is. */
static void draw_lids(uint16_t *frame, float lid_l, float lid_r)
{
    const float lid_max = lid_l > lid_r ? lid_l : lid_r;
    const float y_fixed = to_screen_y(318.0f);
    const float y_far = to_screen_y(318.0f + lid_max + 12.0f);
    if (fmaxf(y_fixed, y_far) < (float)g_top || fminf(y_fixed, y_far) > (float)g_bot) { return; }
    const float xa = to_screen_x(636.0f), xb = to_screen_x(912.0f);
    int x0 = (int)floorf(fminf(xa, xb)), x1 = (int)ceilf(fmaxf(xa, xb));
    if (x0 < 0) { x0 = 0; }
    if (x1 > ROUND_LCD_WIDTH - 1) { x1 = ROUND_LCD_WIDTH - 1; }
    for (int x = x0; x <= x1; ++x) {
        const float xs = g_flip ? 2.0f * GLASS_C - ((float)x + 0.5f) : (float)x + 0.5f;
        const float fx = (xs - GLASS_C) / FIG_SCALE + FIG_HEAD_CX;
        float bottom = -1.0f;
        if (lid_l > 0.5f && fx >= 636.0f && fx <= 774.0f) {
            const float t = (fx - 636.0f) / 150.0f;
            bottom = lid_l + 40.0f * t * (1.0f - t);
        }
        if (lid_r > 0.5f && fx >= 774.0f && fx <= 912.0f) {
            const float t = (fx - 762.0f) / 150.0f;
            const float b = lid_r + 40.0f * t * (1.0f - t);
            if (b > bottom) { bottom = b; }
        }
        if (bottom < 0.0f) { continue; }
        const float yb = to_screen_y(318.0f + bottom);   /* the moving edge of the lid */
        if (!g_flip) {
            int r_top = (int)ceilf(y_fixed);
            if (r_top < g_top) { r_top = g_top; }
            int r_full = (int)floorf(yb);
            if (r_full > g_bot) { r_full = g_bot; }
            for (int r = r_top; r < r_full; ++r) {
                frame[r * ROUND_LCD_WIDTH + x] = g_head_px;
            }
            if (r_full >= r_top && r_full <= g_bot) {
                const int a = (int)((yb - (float)r_full) * 256.0f);
                if (a > 0) {
                    uint16_t *px = &frame[r_full * ROUND_LCD_WIDTH + x];
                    *px = blend_px(*px, g_head_plain, a > 256 ? 256 : a);
                }
            }
        } else {
            int r_first = (int)ceilf(yb);
            if (r_first < g_top) { r_first = g_top; }
            int r_last = (int)floorf(y_fixed) - 1;
            if (r_last > g_bot) { r_last = g_bot; }
            for (int r = r_first; r <= r_last; ++r) {
                frame[r * ROUND_LCD_WIDTH + x] = g_head_px;
            }
            const int r_aa = (int)floorf(yb);
            if (r_aa >= g_top && r_aa <= g_bot) {
                const int a = (int)(((float)(r_aa + 1) - yb) * 256.0f);
                if (a > 0) {
                    uint16_t *px = &frame[r_aa * ROUND_LCD_WIDTH + x];
                    *px = blend_px(*px, g_head_plain, a > 256 ? 256 : a);
                }
            }
        }
    }
}

/* A rounded rectangle (Figma px), anti-aliased like the strokes: the corner
 * distance is (r^2 - d^2) / (2r), no square roots. `alpha` is 0..256. */
static void draw_round_rect(uint16_t *frame, float fx, float fy, float fw, float fh,
                            float fr, uint16_t colour, int alpha)
{
    if (alpha <= 0) { return; }
    const float x = to_screen_x(fx), y = to_screen_y(fy);
    const float w = fw * FIG_SCALE, h = fh * FIG_SCALE;
    float r = fr * FIG_SCALE;
    if (r > w * 0.5f) { r = w * 0.5f; }
    if (r > h * 0.5f) { r = h * 0.5f; }
    const int rq = (int)(r * 16.0f + 0.5f);
    if (rq < 4) { return; }
    const int cxq = (int)((x + w * 0.5f) * 16.0f), cyq = (int)((y + h * 0.5f) * 16.0f);
    const int ex = (int)(w * 8.0f) - rq, ey = (int)(h * 8.0f) - rq;
    int x0 = (int)floorf(x - 2.0f), x1 = (int)ceilf(x + w + 2.0f);
    int y0 = (int)floorf(y - 2.0f), y1 = (int)ceilf(y + h + 2.0f);
    if (x0 < 0) { x0 = 0; }
    if (x1 > ROUND_LCD_WIDTH - 1) { x1 = ROUND_LCD_WIDTH - 1; }
    if (y0 < g_top) { y0 = g_top; }
    if (y1 > g_bot) { y1 = g_bot; }
    const int r2 = rq * rq, reach = rq + 16;
    const int inv = (int)(8.0f * 65536.0f / (float)rq);
    for (int py = y0; py <= y1; ++py) {
        int qy = (py * 16 + 8 > cyq ? py * 16 + 8 - cyq : cyq - (py * 16 + 8)) - ey;
        if (qy < 0) { qy = 0; }
        uint16_t *row = &frame[py * ROUND_LCD_WIDTH];
        for (int px = x0; px <= x1; ++px) {
            int qx = (px * 16 + 8 > cxq ? px * 16 + 8 - cxq : cxq - (px * 16 + 8)) - ex;
            if (qx < 0) { qx = 0; }
            const int d2 = qx * qx + qy * qy;
            if (d2 > reach * reach) { continue; }
            int a = 128 + (((r2 - d2) * inv) >> 16);
            if (a <= 0) { continue; }
            if (a > 255) { a = 256; }
            a = (a * alpha) >> 8;
            if (a > 0) { row[px] = blend_px(row[px], colour, a); }
        }
    }
}

/* The battery from the Figma "Charging" frames, above the eyes: three bars that fill
 * one after another, then empty and start again. It drops into place as it appears. */
static void draw_battery(uint16_t *frame, float amount)
{
    const int alpha = alpha_of(amount);
    const float cy = 296.0f - (1.0f - amount) * 18.0f, x0 = 692.0f;  /* above the eyes, dropping in */
    draw_round_rect(frame, x0, cy - 38.0f, 150.0f, 76.0f, 16.0f, COL_BLACK, alpha);
    draw_round_rect(frame, x0 + 12.0f, cy - 26.0f, 126.0f, 52.0f, 4.0f, g_head_plain, alpha);
    draw_round_rect(frame, x0 + 152.0f, cy - 17.0f, 14.0f, 34.0f, 5.0f, COL_BLACK, alpha);
    const float level = (float)(s_anim_ms % 2800U) / 700.0f;          /* 0..4 */
    const float fade = level > 3.6f ? 1.0f - (level - 3.6f) / 0.4f : 1.0f;
    for (int i = 0; i < 3; ++i) {
        float fill = level - (float)i;
        fill = (fill < 0.0f ? 0.0f : (fill > 1.0f ? 1.0f : fill));
        fill = smooth(fill) * fade;
        const uint16_t c = rgb565f(lerp(220.0f, 61.0f, fill), lerp(217.0f, 220.0f, fill),
                                   lerp(204.0f, 132.0f, fill));
        draw_round_rect(frame, x0 + 14.0f + 42.0f * (float)i, cy - 22.0f, 34.0f, 44.0f, 7.0f, c, alpha);
    }
}

/*
 * Brows and the "z z" do not just fade: as `amount` goes 0 -> 1 they grow from
 * their own centre while sliding into place (brows drop in from above, the z's
 * float up from below). `slide` is how far they travel, Figma px, upward if positive.
 */
static void pop_points(float *pts, int n, float cx, float cy, float amount, float slide)
{
    const float scale = 0.7f + 0.3f * amount;
    const float dy = (amount - 1.0f) * slide;
    for (int i = 0; i < n; ++i) {
        pts[2 * i] = cx + (pts[2 * i] - cx) * scale;
        pts[2 * i + 1] = cy + (pts[2 * i + 1] - cy) * scale + dy;
    }
}

/* ---- polygons: the sweat drop and the hearts ---- */
#define POLY_MAX 80

/* Fills a polygon given in Figma px. Integer scan conversion, four sub-scanlines per
 * row with exact horizontal edges, so edges are smooth without any float maths per pixel. */
static void fill_polygon(uint16_t *frame, const float *pts, int n, uint16_t colour, int alpha)
{
    if (n < 3 || n > POLY_MAX || alpha <= 0) { return; }
    int px[POLY_MAX], py[POLY_MAX];
    int minx = 1 << 30, maxx = -(1 << 30), miny = 1 << 30, maxy = -(1 << 30);
    for (int i = 0; i < n; ++i) {
        px[i] = (int)(to_screen_x(pts[2 * i]) * 256.0f);
        py[i] = (int)(to_screen_y(pts[2 * i + 1]) * 256.0f);
        if (px[i] < minx) { minx = px[i]; }
        if (px[i] > maxx) { maxx = px[i]; }
        if (py[i] < miny) { miny = py[i]; }
        if (py[i] > maxy) { maxy = py[i]; }
    }
    int y0 = miny >> 8, y1 = maxy >> 8, x0 = minx >> 8, x1 = maxx >> 8;
    if (y0 < g_top) { y0 = g_top; }
    if (y1 > g_bot) { y1 = g_bot; }
    if (x0 < 0) { x0 = 0; }
    if (x1 > ROUND_LCD_WIDTH - 1) { x1 = ROUND_LCD_WIDTH - 1; }
    if (y0 > y1 || x0 > x1) { return; }

    uint16_t cov[ROUND_LCD_WIDTH];
    for (int y = y0; y <= y1; ++y) {
        memset(&cov[x0], 0, (size_t)(x1 - x0 + 1) * sizeof(cov[0]));
        for (int sub = 0; sub < 4; ++sub) {
            const int yy = y * 256 + sub * 64 + 32;
            int xs[24];
            int m = 0;
            for (int i = 0; i < n; ++i) {
                const int j = i + 1 == n ? 0 : i + 1;
                const int ya = py[i], yb = py[j];
                if (((ya <= yy && yb > yy) || (yb <= yy && ya > yy)) && m < 24) {
                    xs[m++] = px[i] + (yy - ya) * (px[j] - px[i]) / (yb - ya);
                }
            }
            for (int i = 1; i < m; ++i) {           /* insertion sort, m is tiny */
                const int v = xs[i];
                int k = i - 1;
                while (k >= 0 && xs[k] > v) { xs[k + 1] = xs[k]; --k; }
                xs[k + 1] = v;
            }
            for (int k = 0; k + 1 < m; k += 2) {
                const int a = xs[k], b = xs[k + 1];
                int xa = a >> 8, xb = b >> 8;
                if (xa < x0) { xa = x0; }
                if (xb > x1) { xb = x1; }
                for (int x = xa; x <= xb; ++x) {
                    const int lo = a > x * 256 ? a : x * 256;
                    const int hi = b < x * 256 + 256 ? b : x * 256 + 256;
                    if (hi > lo) { cov[x] = (uint16_t)(cov[x] + (((hi - lo) * 64) >> 8)); }
                }
            }
        }
        uint16_t *row = &frame[y * ROUND_LCD_WIDTH];
        for (int x = x0; x <= x1; ++x) {
            if (cov[x] == 0) { continue; }
            int a = cov[x] > 256 ? 256 : cov[x];
            a = (a * alpha) >> 8;
            if (a > 0) { row[x] = blend_px(row[x], colour, a); }
        }
    }
}

/* Outlines of the heart and the drop, scaled to a unit box once at start-up. */
#define HEART_PTS 40
#define DROP_PTS 40
static float s_heart[2 * HEART_PTS], s_drop[2 * DROP_PTS];
static int s_heart_n, s_drop_n;

static void cubic_point(const float p[8], float t, float *x, float *y)
{
    const float m = 1.0f - t;
    *x = m * m * m * p[0] + 3 * m * m * t * p[2] + 3 * m * t * t * p[4] + t * t * t * p[6];
    *y = m * m * m * p[1] + 3 * m * m * t * p[3] + 3 * m * t * t * p[5] + t * t * t * p[7];
}

static void unit_box(float *pts, int n)
{
    float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
    for (int i = 0; i < n; ++i) {
        minx = fminf(minx, pts[2 * i]); maxx = fmaxf(maxx, pts[2 * i]);
        miny = fminf(miny, pts[2 * i + 1]); maxy = fmaxf(maxy, pts[2 * i + 1]);
    }
    for (int i = 0; i < n; ++i) {
        pts[2 * i] = (pts[2 * i] - minx) / (maxx - minx);
        pts[2 * i + 1] = (pts[2 * i + 1] - miny) / (maxy - miny);
    }
}

static void build_outlines(void)
{
    /* The heart of the Figma frame: M28 48 C-12 22 10 -4 28 14 C46 -4 68 22 28 48 Z */
    static const float h1[8] = {28, 48, -12, 22, 10, -4, 28, 14};
    static const float h2[8] = {28, 14, 46, -4, 68, 22, 28, 48};
    int n = 0;
    for (int i = 0; i < 20; ++i) { cubic_point(h1, (float)i / 20.0f, &s_heart[2 * n], &s_heart[2 * n + 1]); ++n; }
    for (int i = 0; i < 20; ++i) { cubic_point(h2, (float)i / 20.0f, &s_heart[2 * n], &s_heart[2 * n + 1]); ++n; }
    s_heart_n = n;
    unit_box(s_heart, n);

    /* The drop: a tip, a round bottom and back: M22 2 C30 18 42 30 42 42 A20 20 ... C2 30 14 18 22 2 */
    static const float d1[8] = {22, 2, 30, 18, 42, 30, 42, 42};
    static const float d2[8] = {2, 42, 2, 30, 14, 18, 22, 2};
    n = 0;
    for (int i = 0; i < 9; ++i) { cubic_point(d1, (float)i / 9.0f, &s_drop[2 * n], &s_drop[2 * n + 1]); ++n; }
    for (int i = 0; i < 16; ++i) {
        const float a = 3.14159265f * (float)i / 16.0f;
        s_drop[2 * n] = 22.0f + 20.0f * cosf(a);
        s_drop[2 * n + 1] = 42.0f + 20.0f * sinf(a);
        ++n;
    }
    for (int i = 0; i < 9; ++i) { cubic_point(d2, (float)i / 9.0f, &s_drop[2 * n], &s_drop[2 * n + 1]); ++n; }
    s_drop_n = n;
    unit_box(s_drop, n);
}

/* A unit-box outline placed at x, y with size w, h (Figma px). */
static void draw_outline(uint16_t *frame, const float *unit, int n, float x, float y, float w, float h,
                         uint16_t colour, int alpha)
{
    float pts[2 * POLY_MAX];
    for (int i = 0; i < n; ++i) {
        pts[2 * i] = x + unit[2 * i] * w;
        pts[2 * i + 1] = y + unit[2 * i + 1] * h;
    }
    fill_polygon(frame, pts, n, colour, alpha);
}

/* The extras of the new emotions: a sweat drop that trickles, hearts that float up like
 * the z's do, and spirals that turn in the eyes. */
/* The yawning mouth: a dark oval that opens, with a little tongue at the bottom. */
static void draw_mouth(uint16_t *frame, float amount, float scale)
{
    const float a = smooth(amount);
    const float rx = (6.0f + 16.0f * a) * FIG_SCALE * scale, ry = (4.0f + 25.0f * a) * FIG_SCALE * scale;
    const float cx = to_screen_x(774.0f), cy = to_screen_y(542.0f);
    const int alpha = alpha_of(amount < 0.15f ? amount / 0.15f : 1.0f);
    draw_ellipse(frame, cx, cy, rx, ry, RGB565(0x4A, 0x2A, 0x2A), alpha, 0.5f);
    const float ty = to_screen_y(542.0f + 11.0f * a);
    draw_ellipse(frame, cx, ty, rx * 0.6f, ry * 0.42f, RGB565(0xE5, 0x8C, 0x8C), alpha, 0.5f);
}

static void draw_fx(uint16_t *frame, const expr_t *e)
{
    if (e->drop > 0.01f) {
        const float p = (float)(s_anim_ms % 1600U) / 1600.0f;
        const float env = fminf(smooth(p / 0.15f), 1.0f - smooth((p - 0.7f) / 0.3f));
        const float sc = 0.6f + 0.4f * e->drop;
        const float w = 40.0f * sc, h = 60.0f * sc;
        draw_outline(frame, s_drop, s_drop_n, 912.0f - w * 0.5f, 340.0f + (60.0f - h) * 0.5f + p * 14.0f,
                     w, h, COL_DROP, alpha_of(e->drop * env));
    }
    if (e->hearts > 0.01f) {
        /* Moved inward from the Figma spot: on the round glass the edge of the head is the edge of the screen. */
        static const float HEART[2][4] = {{804.0f, 272.0f, 46.6f, 41.4f}, {862.0f, 308.0f, 30.5f, 27.1f}};
        for (int k = 0; k < 2; ++k) {
            float p = (float)(s_anim_ms % 3000U) / 3000.0f + (k == 0 ? 0.0f : 0.5f);
            if (p >= 1.0f) { p -= 1.0f; }
            const float env = fminf(smooth(p / 0.25f), smooth((1.0f - p) / 0.4f));
            const float sc = (0.7f + 0.3f * e->hearts) * (0.85f + 0.25f * p);
            const float w = HEART[k][2] * sc, h = HEART[k][3] * sc;
            draw_outline(frame, s_heart, s_heart_n, HEART[k][0] + (HEART[k][2] - w) * 0.5f,
                         HEART[k][1] + (HEART[k][3] - h) * 0.5f - p * 10.0f, w, h, COL_HEART,
                         alpha_of(e->hearts * env));
        }
    }
    if (e->dizzy > 0.01f) {
        const float phase = -(float)(s_anim_ms % 900U) / 900.0f * 6.2831853f;
        for (int k = 0; k < 2; ++k) {
            float pts[2 * 64];
            const float cx = k == 0 ? 714.5f : 833.5f, cy = 412.5f;
            for (int i = 0; i < 64; ++i) {
                const float t = (float)i / 63.0f;
                const float a = t * 2.6f * 6.2831853f + phase;
                pts[2 * i] = cx + 38.0f * t * cosf(a);
                pts[2 * i + 1] = cy + 38.0f * t * sinf(a);
            }
            stroke_figma(frame, pts, 64, 4.0f, COL_BLACK, alpha_of(e->dizzy));
        }
    }
}

/* Per-stage time in microseconds, summed over the frames since the last log. */
enum { ST_FILL, ST_SHADOW, ST_WHITE, ST_PUPILS, ST_LIDS, ST_BROWS, ST_CHEEKS, ST_BATT, ST_COUNT };
static int64_t s_stage_us[ST_COUNT];
static int64_t s_stage_mark;
#define STAGE(i) do { const int64_t now_us = esp_timer_get_time();     s_stage_us[i] += now_us - s_stage_mark; s_stage_mark = now_us; } while (0)

/* Returns false when nothing needs redrawing. */
static bool draw_scene(const expr_t *e)
{
    {
        const float tint = e->head_tint < 0.0f ? 0.0f : (e->head_tint > 1.0f ? 1.0f : e->head_tint);
        g_head_plain = rgb565f(lerp(239.0f, 197.0f, tint), lerp(231.0f, 221.0f, tint), lerp(220.0f, 178.0f, tint));
        g_head_px = PANEL(g_head_plain);
        if (s_have_drawn && fabsf(e->head_tint - s_drawn.head_tint) > 0.004f) { s_full_repaint = true; }
    }
    const bool flip_now = e->flip > 0.5f;
    if (s_have_drawn && flip_now != (s_drawn.flip > 0.5f)) { s_full_repaint = true; }
    int rt = ROUND_LCD_HEIGHT, rb = -1;
    if (s_full_repaint || !s_have_drawn) {
        rt = 0;
        rb = ROUND_LCD_HEIGHT - 1;
    } else {
        for (int g = 0; g < G_COUNT; ++g) {
            int ct, cb, pt, pb;
            const bool now_shown = group_rows(e, g, &ct, &cb);
            const bool was_shown = group_rows(&s_drawn, g, &pt, &pb);
            const bool timed = (g == G_ZZ || g == G_BATT || g == G_FX) && (now_shown || was_shown);
            if (!timed && !group_differs(e, &s_drawn, g)) { continue; }
            if (now_shown) { rt = ct < rt ? ct : rt; rb = cb > rb ? cb : rb; }
            if (was_shown) { rt = pt < rt ? pt : rt; rb = pb > rb ? pb : rb; }
        }
        if (rb < rt) { return false; }
    }
    s_stage_mark = esp_timer_get_time();
    uint16_t *frame = round_display_frame();
    g_top = rt;
    g_bot = rb;
    g_flip = flip_now;
    fill_head(frame, g_top, g_bot);
    round_display_mark_rows(g_top, g_bot);
    STAGE(ST_FILL);
    s_full_repaint = false;

    /* Shadows fall away from the top of the glass; turned over, that is the other way. */
    const float down = g_flip ? -1.0f : 1.0f;

    /* The white part with its Figma drop shadow: black, 25 %, 3 px down, blur 4. */
    const float kx = e->eye_sx * FIG_SCALE;
    const float ky = e->eye_h / W_HEIGHT * FIG_SCALE;
    const float cxs = to_screen_x(e->eye_cx), cys = to_screen_y(e->eye_cy);
    draw_shape(frame, kx, ky, cxs, cys + down * 3.0f * FIG_SCALE, COL_BLACK, 64, 2.5f * FIG_SCALE);
    STAGE(ST_SHADOW);
    draw_shape(frame, kx, ky, cxs, cys, rgb565f(e->eye_r, e->eye_g, e->eye_b), 256, 0.0f);
    STAGE(ST_WHITE);

    /* Pupils, each with its highlight. */
    if (e->pd > 0.8f) {
        const float s = e->pd / 44.0f;
        for (int i = 0; i < 2; ++i) {
            const float px = PUPIL_REST_X[i] + e->pdx, py = PUPIL_REST_Y + e->pdy;
            const float r = e->pd * 0.5f * FIG_SCALE;
            draw_ellipse(frame, to_screen_x(px), to_screen_y(py), r, r, COL_BLACK, 256, 0.5f);
            const float sr = e->pd * 0.25f * FIG_SCALE;
            draw_ellipse(frame, to_screen_x(px - 1.0f * s), to_screen_y(py - 11.0f * s),
                         sr, sr, COL_SHINE, 256, 0.5f);
        }
    }

    STAGE(ST_PUPILS);
    const float blink_l = e->wink_side <= 0.0f ? e->blink : 0.0f;
    const float blink_r = e->wink_side >= 0.0f ? e->blink : 0.0f;
    const float lid_l = e->lid_h + blink_l * (BLINK_LID - e->lid_h);
    const float lid_r = e->lid_h + blink_r * (BLINK_LID - e->lid_h);
    if (lid_l > 0.5f || lid_r > 0.5f) { draw_lids(frame, lid_l, lid_r); }
    STAGE(ST_LIDS);

    /* Brows, from the Figma strokes (18 px, round ends), growing in and out. */
    float pts[64];
    if (e->brow_arc > 0.01f) {
        const float c[8] = {647, 319, 731, 288.33f, 815, 288.33f, 899, 319};
        const int n = bezier_figma(pts, 0, c, 14);
        pop_points(pts, n, 773.0f, 309.0f, e->brow_arc, 16.0f);
        stroke_figma(frame, pts, n, 9.0f, COL_BLACK, alpha_of(e->brow_arc));
    }
    if (e->brow_hi > 0.01f) {
        /* the startled brow: higher than the surprised one */
        const float c[8] = {647, 303, 731, 267, 815, 267, 899, 303};
        const int n = bezier_figma(pts, 0, c, 14);
        pop_points(pts, n, 773.0f, 288.0f, e->brow_hi, 16.0f);
        stroke_figma(frame, pts, n, 9.0f, COL_BLACK, alpha_of(e->brow_hi));
    }
    if (e->brow_sad > 0.01f) {
        /* sad brows: low at the outer ends, up toward the middle */
        float l[4] = {652, 356, 762, 330};
        float r[4] = {896, 356, 786, 330};
        pop_points(l, 2, 707.0f, 343.0f, e->brow_sad, 16.0f);
        pop_points(r, 2, 841.0f, 343.0f, e->brow_sad, 16.0f);
        stroke_figma(frame, l, 2, 9.0f, COL_BLACK, alpha_of(e->brow_sad));
        stroke_figma(frame, r, 2, 9.0f, COL_BLACK, alpha_of(e->brow_sad));
    }
    if (e->brow_v > 0.01f) {
        float v[6] = {652, 352, 776.28f, 390, 905, 352};
        pop_points(v, 3, 778.0f, 371.0f, e->brow_v, 16.0f);
        stroke_figma(frame, v, 3, 9.0f, COL_BLACK, alpha_of(e->brow_v));
    }
    if (e->brow_cur > 0.01f) {
        /* an arch over the right eye ... */
        const float c1[8] = {786, 352, 786, 352, 795.7f, 312.2f, 808, 299.5f};
        const float c2[8] = {808, 299.5f, 818.6f, 288.6f, 824.6f, 283, 839.5f, 283};
        const float c3[8] = {839.5f, 283, 857, 283, 868, 287, 881, 306};
        const float c4[8] = {881, 306, 890.8f, 320.4f, 897.5f, 362, 897.5f, 362};
        int n = bezier_figma(pts, 0, c1, 4);
        n = bezier_figma(pts, n, c2, 5);
        n = bezier_figma(pts, n, c3, 5);
        n = bezier_figma(pts, n, c4, 5);
        pop_points(pts, n, 842.0f, 322.0f, e->brow_cur, 16.0f);
        stroke_figma(frame, pts, n, 9.0f, COL_BLACK, alpha_of(e->brow_cur));
        /* ... and a slanted line over the left one. */
        float l[4] = {661.6f, 312.6f, 767.0f, 350.5f};
        pop_points(l, 2, 714.0f, 331.0f, e->brow_cur, 16.0f);
        stroke_figma(frame, l, 2, 9.0f, COL_BLACK, alpha_of(e->brow_cur));
    }

    STAGE(ST_BROWS);
    /* Cheeks, with the same shadow as the eyes. */
    const uint16_t cheek = rgb565f(e->ck_r, e->ck_g, e->ck_b);
    for (int i = 0; i < 2; ++i) {
        const float cx = to_screen_x(i == 0 ? e->cxl : e->cxr);
        const float cy = to_screen_y(i == 0 ? e->cyl : e->cyr);
        const float rx = e->cw * 0.5f * FIG_SCALE, ry = e->ch * 0.5f * FIG_SCALE;
        draw_ellipse(frame, cx, cy + down * 3.0f * FIG_SCALE, rx, ry, COL_BLACK, 64, 2.5f * FIG_SCALE);
        draw_ellipse(frame, cx, cy, rx, ry, cheek, 256, 0.5f);
    }

    if (e->mouth > 0.01f) { draw_mouth(frame, e->mouth, e->mouth_scale > 0.0f ? e->mouth_scale : 1.0f); }
    STAGE(ST_CHEEKS);
    if (e->batt > 0.01f) { draw_battery(frame, e->batt); }
    draw_fx(frame, e);
    STAGE(ST_BATT);

    /* "z z" for sleep. Each z floats up on every breath: it fades in, grows a little
     * as it climbs, and melts away at the top. The second one follows the first. */
    if (e->zz > 0.01f) {
        static const float BASE_SMALL[8] = {857, 339, 882, 339, 857, 366.5f, 882, 366.5f};
        static const float BASE_LARGE[8] = {886, 298, 916, 298, 886, 331, 916, 331};
        for (int k = 0; k < 2; ++k) {
            const float cycle = (float)(s_anim_ms % (uint32_t)BREATH_MS) / BREATH_MS;
            float p = cycle + (k == 0 ? 0.0f : 0.45f);
            if (p >= 1.0f) { p -= 1.0f; }
            const float env = fminf(smooth(p / 0.25f), smooth((1.0f - p) / 0.4f));
            const float cx = k == 0 ? 870.0f : 901.0f, cy = k == 0 ? 352.0f : 314.0f;
            const float scale = 0.75f + 0.35f * p;
            float z[8];
            for (int i = 0; i < 4; ++i) {
                const float bx = k == 0 ? BASE_SMALL[2 * i] : BASE_LARGE[2 * i];
                const float by = k == 0 ? BASE_SMALL[2 * i + 1] : BASE_LARGE[2 * i + 1];
                z[2 * i] = cx + (bx - cx) * scale + p * 8.0f;
                z[2 * i + 1] = cy + (by - cy) * scale - p * ZZ_RISE;
            }
            stroke_figma(frame, z, 4, k == 0 ? 3.5f : 4.2f, COL_ZZ, alpha_of(e->zz * env));
        }
    }
    return true;
}

/* ---------------------------------------------------------------------- */
/* the neutral face                                                        */
/* ---------------------------------------------------------------------- */

static float lerp(float a, float b, float t) { return a + (b - a) * t; }

/* Ease in and out, clamped. */
static float smooth(float u)
{
    if (u <= 0.0f) { return 0.0f; }
    if (u >= 1.0f) { return 1.0f; }
    return u * u * u * (u * (u * 6.0f - 15.0f) + 10.0f); /* smootherstep: no kink at either end */
}

static pose_t mix(const pose_t *a, const pose_t *b, float t)
{
    pose_t m;
    m.pdx = lerp(a->pdx, b->pdx, t); m.pdy = lerp(a->pdy, b->pdy, t); m.ps = lerp(a->ps, b->ps, t);
    m.wdx = lerp(a->wdx, b->wdx, t); m.wdy = lerp(a->wdy, b->wdy, t); m.ws = lerp(a->ws, b->ws, t);
    m.cdx = lerp(a->cdx, b->cdx, t); m.cdy = lerp(a->cdy, b->cdy, t); m.cs = lerp(a->cs, b->cs, t);
    return m;
}

/* The Figma look frames are the extremes: a gaze of 1 reaches exactly "Look Right"
 * (and so on); anything between is the same pose, partly there. */
static pose_t pose_from_gaze(float gx, float gy)
{
    const float m = fminf(1.0f, sqrtf(gx * gx + gy * gy));
    pose_t p;
    p.pdx = 40.0f * gx;
    p.pdy = (gy < 0.0f ? 28.0f : 30.0f) * gy;
    p.ps = 1.0f + 0.10f * m;
    p.wdx = 12.0f * gx;
    p.wdy = 9.0f * gy;
    p.ws = 1.0f + 0.04f * m;
    p.cdx = 7.0f * gx;
    p.cdy = 5.0f * gy;
    p.cs = 1.0f + 0.10f * m;
    return p;
}

/* The neutral emotion with a look-around pose applied. */
static void expr_from_pose(expr_t *e, const pose_t *p)
{
    *e = EXPR[EM_NEUTRAL];
    e->pd *= p->ps;
    e->pdx = p->pdx;
    e->pdy = p->pdy;
    e->eye_cx += p->wdx;
    e->eye_cy += p->wdy;
    e->eye_sx = p->ws;
    e->eye_h *= p->ws;
    e->cw *= p->cs;
    e->ch *= p->cs;
    e->cxl += p->cdx;
    e->cxr += p->cdx;
    e->cyl += p->cdy;
    e->cyr += p->cdy;
}

static pose_t pose_at(uint32_t t_ms)
{
    uint32_t t = t_ms % s_cycle_ms;
    for (size_t i = 0; i < STEP_COUNT; ++i) {
        const uint32_t len = STEPS[i].hold_ms + MOVE_MS;
        if (t >= len) {
            t -= len;
            continue;
        }
        const pose_t *from = &POSES[STEPS[i].pose];
        if (t < STEPS[i].hold_ms) {
            return *from;
        }
        const pose_t *to = &POSES[STEPS[(i + 1) % STEP_COUNT].pose];
        const float u = (float)(t - STEPS[i].hold_ms) / (float)MOVE_MS;
        const float e = u * u * (3.0f - 2.0f * u); /* ease in and out */
        return mix(from, to, e);
    }
    return POSES[P_CENTRE];
}

static float tilt_axis(float g, float sign, float dead, float full)
{
    float v = g * sign;
    const float mag = fabsf(v);
    if (mag <= dead) { return 0.0f; }
    v = (v > 0.0f ? 1.0f : -1.0f) * (mag - dead) / (full - dead);
    return fmaxf(-1.0f, fminf(1.0f, v));
}

/* ---------------------------------------------------------------------- */
/* public                                                                  */
/* ---------------------------------------------------------------------- */

/* Top edge of the white shape at local x, in local px; negative if outside. */
static float shape_top(float x)
{
    if (x < 0.0f || x > (float)W_WIDTH) { return -1.0f; }
    if (x <= W_FIL_AX) {
        const float t = (x - W_LEFT_CX) / W_RX;
        const float s = 1.0f - t * t;
        return W_CY - W_RY * sqrtf(s > 0.0f ? s : 0.0f);
    }
    if (x >= W_FIL_BX) {
        const float t = (x - W_RIGHT_CX) / W_RX;
        const float s = 1.0f - t * t;
        return W_CY - W_RY * sqrtf(s > 0.0f ? s : 0.0f);
    }
    /* The waist: a cubic Bezier from A to B, found by walking along t. */
    const float x0 = W_FIL_AX, x1 = 125.6f, x2 = 136.4f, x3 = W_FIL_BX;
    const float y0 = W_FIL_Y, y1 = 23.8f, y2 = 23.8f, y3 = W_FIL_Y;
    float best_t = 0.0f, best_d = 1e9f;
    for (int i = 0; i <= 200; ++i) {
        const float t = (float)i / 200.0f, m = 1.0f - t;
        const float bx = m * m * m * x0 + 3 * m * m * t * x1 + 3 * m * t * t * x2 + t * t * t * x3;
        const float d = fabsf(bx - x);
        if (d < best_d) { best_d = d; best_t = t; }
    }
    const float m = 1.0f - best_t;
    return m * m * m * y0 + 3 * m * m * best_t * y1 + 3 * m * best_t * best_t * y2 +
           best_t * best_t * best_t * y3;
}

esp_err_t look_face_init(void)
{
    for (int i = 0; i < W_N; ++i) {
        const float top = shape_top((float)i / (float)W_K);
        s_top_q4[i] = (int16_t)(top < 0.0f ? (int)(W_CY * 16.0f) : (int)(top * 16.0f + 0.5f));
    }
    build_outlines();
    uint32_t total = 0;
    for (size_t i = 0; i < STEP_COUNT; ++i) { total += STEPS[i].hold_ms + MOVE_MS; }
    s_cycle_ms = total;
    s_full_repaint = true;
    s_have_cur = false;
    s_have_drawn = false;
    s_started = false;
    return ESP_OK;
}

void look_face_invalidate(void)
{
    s_full_repaint = true;
}

void look_face_set_dizzy(bool on)
{
    s_dizzy = on;
}

void look_face_set_lonely(bool on)
{
    s_lonely = on;
}

void look_face_set_sick(bool on)
{
    s_sick = on;
}

void look_face_set_motion(bool live, float x_g, float y_g, float z_g)
{
    const float change = fabsf(x_g - s_prev_ax) + fabsf(y_g - s_prev_ay) + fabsf(z_g - s_prev_az);
    if (live && s_prev_acc_valid && change >= 0.06f && change <= 0.40f && fabsf(x_g - s_prev_ax) >= 0.03f) {
        s_nudge_x = ((x_g - s_prev_ax) > 0.0f ? 1.0f : -1.0f) * LOOK_SIGN_X * 0.8f;
        s_nudge_until_ms = s_last_ms + 450U;
    }
    s_prev_ax = x_g;
    s_prev_ay = y_g;
    s_prev_az = z_g;
    s_prev_acc_valid = live;
    s_motion_live = live;
    s_target_x = tilt_axis(x_g, LOOK_SIGN_X, LOOK_DEAD_G, LOOK_FULL_G);
    const float up = fmaxf(0.0f, fminf(1.0f,
        (-y_g - LOOK_UP_START_G) / (LOOK_UP_FULL_G - LOOK_UP_START_G)));
    const float down = fmaxf(0.0f, fminf(1.0f,
        (-z_g - LOOK_DOWN_START_G) / (LOOK_DOWN_FULL_G - LOOK_DOWN_START_G)));
    /* Positive is down on the screen. */
    s_target_y = fmaxf(-1.0f, fminf(1.0f, down - up + LOOK_REST_Y));
}

/* Which Figma emotion a pet behaviour shows. Anything unknown is the neutral face. */
static int emotion_for(const pet_view_t *view)
{
    if (view != NULL && view->id == PET_STARTLED) { return EM_STARTLED; }  /* a fall beats everything */
    if (view != NULL && (view->id == PET_SURPRISED || view->id == PET_ANGRY)) {
        return view->id == PET_ANGRY ? EM_ANGRY : EM_SURPRISED;           /* then a knock or a shake */
    }
    if (s_dizzy) { return EM_DIZZY; }                                      /* then spinning */
    if (s_sick) { return EM_SICK; }                                        /* and the queasiness after it */
    if (view == NULL) { return EM_NEUTRAL; }
    switch (view->id) {
    case PET_HAPPY: return EM_HAPPY;
    case PET_SURPRISED: return EM_SURPRISED;
    case PET_ANGRY: return EM_ANGRY;
    case PET_CURIOUS: return EM_CURIOUS;
    case PET_BORED: return EM_BORED;
    case PET_SLEEPY: return EM_SLEEPY;
    case PET_ASLEEP: return s_lonely ? EM_LONELY : EM_ASLEEP;
    case PET_CHARGING: return EM_CHARGING;
    case PET_STARTLED: return EM_STARTLED;
    case PET_WAKE_UP: return EM_WAKING;
    case PET_UPSIDE_DOWN: return EM_UPSIDE;
    case PET_SOOTHED: return EM_SOOTHED;
    default: return s_lonely ? EM_LONELY : EM_NEUTRAL;
    }
}

/* Moves the face as one piece, up or down. */
static void face_shift(expr_t *e, float dy)
{
    e->eye_cy += dy;
    e->cyl += dy;
    e->cyr += dy;
    e->pdy += dy;
}

esp_err_t look_face_render(const pet_view_t *view, uint32_t now_ms)
{
    if (!s_started) {
        s_started = true;
        s_t0_ms = now_ms;
        s_last_ms = now_ms;
    }
    const float dt = (float)(now_ms - s_last_ms);
    s_last_ms = now_ms;

    const int emotion = emotion_for(view);
    expr_t target;
    if (emotion != EM_NEUTRAL) {
        target = EXPR[emotion];
    } else if (s_motion_live) {
        /* While the board is still, glance somewhere now and then. Any real tilt cancels it. */
        if (fabsf(s_target_x - s_prev_tx) > 0.04f || fabsf(s_target_y - s_prev_ty) > 0.04f) {
            s_prev_tx = s_target_x;
            s_prev_ty = s_target_y;
            s_last_move_ms = now_ms;
            s_glance_until_ms = 0;
            s_next_glance_ms = now_ms + GLANCE_AFTER_STILL_MS;
        }
        float tx = s_target_x, ty = s_target_y;
        if (s_nudge_until_ms != 0 && (int32_t)(now_ms - s_nudge_until_ms) < 0) { tx += s_nudge_x; }
        if ((uint32_t)(now_ms - s_last_move_ms) >= GLANCE_AFTER_STILL_MS) {
            if (s_glance_until_ms != 0 && (int32_t)(now_ms - s_glance_until_ms) < 0) {
                tx += s_glance_x;
                ty += s_glance_y;
            } else if (s_glance_until_ms != 0) {
                s_glance_until_ms = 0;
                s_next_glance_ms = now_ms + 3500U + esp_random() % 5000U;
            } else if ((int32_t)(now_ms - s_next_glance_ms) >= 0) {
                static const float GX[] = {-0.7f, 0.7f, -0.45f, 0.45f, 0.0f, 0.3f};
                static const float GY[] = {-0.35f, 0.0f, 0.25f, 0.0f, -0.3f, 0.2f};
                const uint32_t r = esp_random();
                s_glance_x = GX[r % 6U];
                s_glance_y = GY[(r >> 8) % 6U];
                if (s_glance_x == 0.0f && s_glance_y == 0.0f) { s_glance_x = 0.6f; }
                s_glance_until_ms = now_ms + 700U + (r >> 16) % 900U;
            }
        }
        tx = fmaxf(-1.0f, fminf(1.0f, tx));
        ty = fmaxf(-1.0f, fminf(1.0f, ty));

        /* Ease toward the gaze so a jittery sensor does not shake the face. */
        const float k = dt / (dt + LOOK_SMOOTH_MS);
        s_gaze_x += (tx - s_gaze_x) * k;
        s_gaze_y += (ty - s_gaze_y) * k;
        /* The pupils ride a damped spring toward the same target, in 5 ms steps. */
        const int steps = dt > 0.0f ? (int)ceilf(dt / 5.0f) : 0;
        const float h = steps > 0 ? dt / 1000.0f / (float)steps : 0.0f;
        for (int i = 0; i < steps && i < 20; ++i) {
            s_pup_vx += (SPRING_W * SPRING_W * (tx - s_pup_x) - 2.0f * SPRING_ZETA * SPRING_W * s_pup_vx) * h;
            s_pup_vy += (SPRING_W * SPRING_W * (ty - s_pup_y) - 2.0f * SPRING_ZETA * SPRING_W * s_pup_vy) * h;
            s_pup_x += s_pup_vx * h;
            s_pup_y += s_pup_vy * h;
        }
        s_pup_x = fmaxf(-SPRING_MAX, fminf(SPRING_MAX, s_pup_x));
        s_pup_y = fmaxf(-SPRING_MAX, fminf(SPRING_MAX, s_pup_y));
        /* Steps of 1/64 keep a resting face from being redrawn for sensor noise. */
        pose_t pose = pose_from_gaze(roundf(s_gaze_x * 64.0f) / 64.0f,
                                     roundf(s_gaze_y * 64.0f) / 64.0f);
        const float px = roundf(s_pup_x * 64.0f) / 64.0f, py = roundf(s_pup_y * 64.0f) / 64.0f;
        pose.pdx = 40.0f * px;
        pose.pdy = (py < 0.0f ? 28.0f : 30.0f) * py;
        expr_from_pose(&target, &pose);
    } else {
        const pose_t pose = pose_at(now_ms - s_t0_ms);
        expr_from_pose(&target, &pose);
    }

    if (!s_have_cur) {
        s_cur = target;
        s_have_cur = true;
        s_emotion = emotion;
        s_in_transition = false;
    } else {
        if (emotion != s_emotion) {
            /* A new emotion: start one eased move from wherever the face is now. */
            s_from = s_cur;
            s_emotion = emotion;
            if (emotion == EM_HAPPY || emotion == EM_CURIOUS) {
                s_next_blink_ms = now_ms + 500U;
                s_force_wink = true;
            }
            s_trans_start_ms = now_ms;
            s_in_transition = true;
        }
        if (s_in_transition) {
            float u = (float)(now_ms - s_trans_start_ms) / (float)TRANSITION_MS;
            if (u >= 1.0f) {
                u = 1.0f;
                s_in_transition = false;
            }
            const float e = smooth(u);
            /* Brows and "z z" lag behind the eyes when they appear and leave first
             * when they go, so the face reshapes before it decorates itself. */
            const float *from = (const float *)&s_from;
            const float *to = (const float *)&target;
            float *c = (float *)&s_cur;
            for (size_t i = 0; i < EXPR_FIELDS; ++i) { c[i] = lerp(from[i], to[i], e); }
            const size_t first_deco = offsetof(expr_t, brow_arc) / sizeof(float);
            for (size_t i = first_deco; i < EXPR_FIELDS; ++i) {
                const bool appearing = to[i] > from[i];
                const float v = appearing ? (u - 0.25f) / 0.75f : u / 0.75f;
                c[i] = lerp(from[i], to[i], smooth(v));
            }
        } else {
            /* Settled on an emotion: only a moving gaze changes anything. */
            const float k = dt / (dt + EASE_GAZE_MS);
            float *c = (float *)&s_cur;
            const float *t = (const float *)&target;
            for (size_t i = 0; i < EXPR_FIELDS; ++i) {
                const float d = t[i] - c[i];
                c[i] = fabsf(d) < 0.04f ? t[i] : c[i] + d * k;
            }
        }
    }

    /* Breathing and blinking are laid over the settled emotion each frame, not
     * folded into it. */
    expr_t shown = s_cur;
    s_anim_ms = now_ms - s_t0_ms;

    if (emotion == EM_BORED && !s_in_transition) {
        if (s_next_yawn_ms == 0) { s_next_yawn_ms = now_ms + 5000U + esp_random() % 6000U; }
        if (!s_yawning && (int32_t)(now_ms - s_next_yawn_ms) >= 0) {
            s_yawning = true;
            s_yawn_start_ms = now_ms;
        }
    } else if (emotion != EM_BORED) {
        s_next_yawn_ms = 0;
        s_yawning = false;
    }
    if (s_yawning) {
        const float u = (float)(now_ms - s_yawn_start_ms) / (float)YAWN_MS;
        float a;
        if (u < 0.35f) { a = smooth(u / 0.35f); }
        else if (u < 0.6f) { a = 1.0f; }
        else if (u < 1.0f) { a = 1.0f - smooth((u - 0.6f) / 0.4f); }
        else {
            a = 0.0f;
            s_yawning = false;
            s_next_yawn_ms = now_ms + 9000U + esp_random() % 8000U;
        }
        shown.lid_h = lerp(shown.lid_h, 150.0f, a);
        shown.eye_h *= 1.0f + 0.12f * a;
        shown.eye_cy -= 4.0f * a;
        shown.cw *= 1.0f + 0.1f * a;
        shown.ch *= 1.0f + 0.1f * a;
        shown.cyl -= 7.0f * a;
        shown.cyr -= 7.0f * a;
        shown.mouth = a;
    }

    /* Hiccups, now and then while bored: the whole face hops twice. */
    if (emotion == EM_BORED && !s_in_transition && !s_yawning) {
        if (s_next_hiccup_ms == 0) { s_next_hiccup_ms = now_ms + 15000U + esp_random() % 20000U; }
        if (!s_hiccuping && (int32_t)(now_ms - s_next_hiccup_ms) >= 0) {
            s_hiccuping = true;
            s_hiccup_start_ms = now_ms;
        }
    } else if (emotion != EM_BORED) {
        s_hiccuping = false;
        s_next_hiccup_ms = 0;
    }
    if (s_hiccuping) {
        const uint32_t t = now_ms - s_hiccup_start_ms;
        float hop = 0.0f;
        if (t < 220U) { hop = -7.0f * sinf(3.14159265f * (float)t / 220.0f); }
        else if (t >= 320U && t < 540U) { hop = -7.0f * sinf(3.14159265f * (float)(t - 320U) / 220.0f); }
        else if (t >= 700U) {
            s_hiccuping = false;
            s_next_hiccup_ms = now_ms + 18000U + esp_random() % 25000U;
        }
        face_shift(&shown, hop);
    }

    /* A sneeze, once in a few minutes while the face is calm: it squints, gives a jolt, and
     * a small mouth opens ("pff"). */
    const bool calm_neutral = emotion == EM_NEUTRAL && !s_in_transition && fabsf(s_gaze_x) < 0.15f &&
                              fabsf(s_gaze_y) < 0.25f;
    if (calm_neutral) {
        if (s_next_sneeze_ms == 0) { s_next_sneeze_ms = now_ms + 90000U + esp_random() % 120000U; }
        if (!s_sneezing && (int32_t)(now_ms - s_next_sneeze_ms) >= 0) {
            s_sneezing = true;
            s_sneeze_start_ms = now_ms;
        }
    } else if (emotion != EM_NEUTRAL) {
        s_sneezing = false;
        s_next_sneeze_ms = 0;
    }
    if (s_sneezing) {
        const float u = (float)(now_ms - s_sneeze_start_ms) / (float)SNEEZE_MS;
        float squint = 0.0f, mouth = 0.0f, hop = 0.0f;
        if (u < 0.45f) {
            squint = smooth(u / 0.45f);
        } else if (u < 0.65f) {
            squint = 1.0f;
            mouth = 1.0f;
            hop = -9.0f * sinf(3.14159265f * (u - 0.45f) / 0.2f);
        } else if (u < 1.0f) {
            squint = 1.0f - smooth((u - 0.65f) / 0.35f);
            mouth = 1.0f - smooth((u - 0.65f) / 0.2f);
        } else {
            s_sneezing = false;
            s_next_sneeze_ms = now_ms + 90000U + esp_random() % 150000U;
        }
        if (s_sneezing) {
            shown.blink = fmaxf(shown.blink, squint);
            shown.mouth = mouth;
            shown.mouth_scale = 0.5f;
            face_shift(&shown, hop);
        }
    }

    if (s_next_blink_ms == 0) { s_next_blink_ms = now_ms + 2200U; }
    if (!s_blinking && !s_sneezing && (int32_t)(now_ms - s_next_blink_ms) >= 0) {
        s_blinking = true;
        s_blink_start_ms = now_ms;
        /* Sometimes only one eye: usually when the face is happy or curious, rarely otherwise. */
        const uint32_t r = esp_random();
        const bool playful = emotion == EM_HAPPY || emotion == EM_CURIOUS;
        s_wink_side = 0;
        if ((playful && (s_force_wink || r % 100U < 40U)) || (emotion == EM_NEUTRAL && r % 100U < 5U)) {
            s_wink_side = (r & 0x100U) ? 1 : -1;
        }
        s_force_wink = false;
    }
    if (s_blinking) {
        const uint32_t hold = s_wink_side != 0 ? 180U : BLINK_HOLD_MS;
        const uint32_t t = now_ms - s_blink_start_ms;
        float amount;
        if (t < BLINK_CLOSE_MS) {
            amount = smooth((float)t / (float)BLINK_CLOSE_MS);
        } else if (t < BLINK_CLOSE_MS + hold) {
            amount = 1.0f;
        } else if (t < BLINK_CLOSE_MS + hold + BLINK_OPEN_MS) {
            amount = 1.0f - smooth((float)(t - BLINK_CLOSE_MS - hold) / (float)BLINK_OPEN_MS);
        } else {
            amount = 0.0f;
            s_blinking = false;
            const uint32_t r = esp_random();
            /* One time in seven the eye blinks again right away. */
            s_next_blink_ms = now_ms + ((r % 7U) == 0U ? 260U : 2800U + (r >> 8) % 3500U);
        }
        shown.blink = fmaxf(shown.blink, amount);
        shown.wink_side = (float)s_wink_side;
    }
    if (s_cur.breath > 0.01f) {
        const float b = 0.5f - 0.5f * cosf(6.2831853f * (float)(s_anim_ms % (uint32_t)BREATH_MS) / BREATH_MS);
        const float a = s_cur.breath * b;
        shown.eye_h *= 1.0f + 0.22f * a;
        shown.eye_sx *= 1.0f + 0.025f * a;
        shown.eye_cy -= 2.5f * a;
        shown.pdy -= 2.0f * a;
        shown.cw *= 1.0f + 0.09f * a;
        shown.ch *= 1.0f + 0.09f * a;
        shown.cyl -= 1.5f * a;
        shown.cyr -= 1.5f * a;
        /* Animated idle: 30 frames a second is plenty for a slow breath. */
        if (!s_in_transition && !s_full_repaint && (now_ms - s_last_draw_ms) < 33U) {
            return ESP_OK;
        }
    }

    const int64_t t_start = esp_timer_get_time();
    if (!draw_scene(&shown)) {
        return ESP_OK; /* nothing changed since the last picture */
    }
    const int64_t t_drawn = esp_timer_get_time();
    s_drawn = shown;
    s_have_drawn = true;
    s_last_draw_ms = now_ms;
    const esp_err_t err = oled_display_present();
    const int64_t t_sent = esp_timer_get_time();

    /* How long a frame takes decides how smooth the motion looks: at 40 frames per
     * second it must stay under 25 ms. */
    static int64_t sum_draw, sum_send, max_total;
    static int frames;
    sum_draw += t_drawn - t_start;
    sum_send += t_sent - t_drawn;
    if (t_sent - t_start > max_total) { max_total = t_sent - t_start; }
    if (++frames >= 24) {
        ESP_LOGI(TAG, "frame avg: draw %lld us, send %lld us, worst %lld us (%d frames)",
                 (long long)(sum_draw / frames), (long long)(sum_send / frames),
                 (long long)max_total, frames);
        ESP_LOGI(TAG, "stages (us/frame): fill %lld shadow %lld white %lld pupils %lld lids %lld brows %lld cheeks %lld battery %lld",
                 (long long)(s_stage_us[ST_FILL] / frames), (long long)(s_stage_us[ST_SHADOW] / frames),
                 (long long)(s_stage_us[ST_WHITE] / frames), (long long)(s_stage_us[ST_PUPILS] / frames),
                 (long long)(s_stage_us[ST_LIDS] / frames), (long long)(s_stage_us[ST_BROWS] / frames),
                 (long long)(s_stage_us[ST_CHEEKS] / frames), (long long)(s_stage_us[ST_BATT] / frames));
        memset(s_stage_us, 0, sizeof(s_stage_us));
        sum_draw = sum_send = max_total = 0;
        frames = 0;
    }
    return err;
}
