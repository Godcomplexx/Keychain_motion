#include "figma_face.h"

#include <math.h>
#include <stdbool.h>
#include <string.h>

#include "board_config.h"
#include "oled_display.h"
#include "round_display.h"

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "esp_timer.h"
static const char *TAG = "figma_face";
#endif

/*
 * The face from the Figma file "pet" (Frame 4), animated the way it was
 * approved there:
 *
 *  - two equal, slightly tilted black eyes with a dark ring;
 *  - pink "bean" pupils that are soft bodies: an outline of points on springs
 *    that lags, stretches toward where it is going, keeps its volume (squashing
 *    it makes it bulge elsewhere) and slides along the inside of the eye;
 *  - a blink with level lids that meet in a straight line, pressing the pupil
 *    flat on the way down so it springs back when the eye opens.
 *
 * The physics is the model, with the constants, that generated the Figma
 * frames, run live so the pupils can also follow the tilt.
 *
 * The ESP32-C3 has no FPU: every float operation is a software call. So the
 * per-point work (physics and pixels) is integer fixed point, and floats are
 * only used for a handful of values per step and at start-up:
 *   positions  Q8   (1/256 Figma px)      velocities Q8 px/s
 *   unit vectors and ratios Q14 (1/16384)  screen coordinates 1/16 px
 */
#define FIG_HEAD_CX 773.5f
#define FIG_HEAD_CY 437.0f
#define FIG_SCALE (240.0f / 405.0f)

/* The GC9A01 glass is the circle inscribed in its 240x240 RAM, centred on
 * (119.5, 119.5); the 4 px offset pet_face uses belongs to the GC9107 panel.
 * X = 0 puts the eye pair symmetric (30 px to the rim on both sides).
 * Y puts the eyes on the horizontal midline of the glass: the eye centres
 * average Figma y = 402.97, which maps to 120 - 20.17 + Y on screen. */
#define FACE_OFFSET_X 0.0f
#define FACE_OFFSET_Y 20.17f

#define RGB565(r, g, b) \
    ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
/* The panel takes the high byte first; ESP32-C3 stores uint16_t low byte first. */
#define PANEL(c) ((uint16_t)((((c) << 8) | ((c) >> 8)) & 0xFFFF))

#define HEAD_R 253
#define HEAD_G 239
#define HEAD_B 217
#define RING_R 0x35
#define RING_G 0x33
#define RING_B 0x33
#define PINK_R 0xEA
#define PINK_G 0x9C
#define PINK_B 0x9C
#define PALE_R 0xE5
#define PALE_G 0xE5
#define PALE_B 0xE5
#define GRADIENT_HOLD 0.46f

#define HEAD_PANEL PANEL(RGB565(HEAD_R, HEAD_G, HEAD_B))
#define RING_PANEL PANEL(RGB565(RING_R, RING_G, RING_B))

/* ---- design ---- */
#define EYE_COUNT 2
#define EYE_A 60.0f      /* eye half width, Figma px */
#define EYE_B 67.5f      /* eye half height */
#define EYE_RING 5.0f    /* ring thickness, inside the eye */
#define LASH_WIDTH 5.0f

typedef struct {
    float cx, cy;   /* eye centre, Figma px */
    float c, s;     /* eye rotation: screen = centre + [c -s; s c] * local */
    bool mirror;    /* the right pupil is the left bean mirrored */
    float lag_s;    /* the right eye trails the left a little */
} eye_design_t;

/* The pair is centred on the head (x = 773.5) with the centres 186 px apart. */
static const eye_design_t DESIGN[EYE_COUNT] = {
    { 680.5f, 407.35f, 0.99120f, 0.13240f, false, 0.0f },
    { 866.5f, 398.59f, 0.99326f, -0.11593f, true, 0.3f },
};

#define DOT_FIG_X 895.88f  /* moves with the right eye */
#define DOT_FIG_Y 470.2f
#define DOT_FIG_RADIUS 5.0f

/* ---- physics (same constants as the Figma generator) ---- */
#define N_PTS 96
#define SUB_HZ 240
#define MAX_SUBSTEPS 24
#define OMEGA 2.6f          /* rad/s; lower = heavier */
#define SPREAD 0.9f         /* uneven edge response: stretch and shear */
#define ZETA 0.70f
#define COUPLING 120        /* neighbour stiffness along the outline, 1/s^2 */
#define VISCOSITY 80        /* neighbour velocity damping, 1/s: no wrinkles */
#define PRESSURE 9000.0f    /* keeps the volume */
#define PRESSURE_DAMP 600.0f
#define LEAD 0.75f          /* leading edge runs ahead, trailing edge drags */
#define RIPPLE 14.0f        /* faint idle ripple along the outline */
#define GAZE_RX 14.0f       /* how far the pupil travels, Figma px */
#define GAZE_RY 10.0f
#define LID_SQ_Y 0.4f       /* a closed lid flattens the pupil ... */
#define LID_SQ_X 0.2f       /* ... widens it ... */
#define LID_DROP 0.25f      /* ... and pushes it down (fraction of EYE_B) */
#define WALL_A (EYE_A - 6.5f)
#define WALL_B (EYE_B - 6.5f)

/* ---- blink ---- */
#define BLINK_CLOSE_S 0.10f
#define BLINK_HOLD_S 0.05f
#define BLINK_OPEN_S 0.16f
#define BLINK_MIN_MS 3500U
#define BLINK_SPAN_MS 2000U
#define LID_MEET 0.1f       /* lids meet this far below the eye centre (x EYE_B) */

#define MAX_BOX_W 84
#define MAX_BOX_H 92
#define FX 16               /* sub-pixel resolution of the pupil rasteriser */

typedef struct {
    /* screen box holding the whole eye, its static background, and which of
     * its pixels belong to the eye (the lids cover only those) */
    int x0, y0, w, h;
    uint16_t bg[MAX_BOX_W * MAX_BOX_H];
    uint8_t is_eye[MAX_BOX_W * MAX_BOX_H];
    /* level lids: Figma y where they start (just off the eye) and meet */
    float lid_top, lid_bottom, lid_meet;
    /* eye-local Q8 -> box-relative 1/16 px, as  base + (k * q8) >> 16 */
    int32_t sx_base, sx_kx, sx_ky, sy_base, sy_kx, sy_ky;

    /* soft body, eye-local */
    int32_t rest[N_PTS][2];  /* Q8 */
    int32_t pos[N_PTS][2];   /* Q8 */
    int32_t vel[N_PTS][2];   /* Q8 / s */
    int32_t acc[N_PTS][2];   /* Q8 / s^2 */
    int32_t omega[N_PTS];    /* Q8 rad/s */
    int32_t cos3a[N_PTS], sin3a[N_PTS]; /* Q14 */
    int32_t proj[N_PTS];
    int32_t lead[N_PTS];     /* Q14 */
    float area0, prev_area;  /* Figma px^2 */
} eye_t;

static eye_t s_eye[EYE_COUNT];
static bool s_ready;
static bool s_full_repaint = true;

static uint32_t s_last_ms;
static bool s_have_last_ms;
static uint32_t s_sub_carry;        /* in 1/1000 of a step */
static uint32_t s_sim_ms4;          /* simulation clock in 1/(SUB_HZ) s steps */

static uint32_t s_random = 0xA341316CU;
static uint32_t s_next_blink_ms;
static uint32_t s_blink_start_ms;
static bool s_blinking;
static bool s_blink_scheduled;

/* ---- small helpers ---- */

static float to_sx(float fig_x)
{
    return ROUND_LCD_WIDTH / 2.0f + FACE_OFFSET_X + (fig_x - FIG_HEAD_CX) * FIG_SCALE;
}

static float to_sy(float fig_y)
{
    return ROUND_LCD_HEIGHT / 2.0f + FACE_OFFSET_Y + (fig_y - FIG_HEAD_CY) * FIG_SCALE;
}

static float from_sx(float sx)
{
    return (sx - ROUND_LCD_WIDTH / 2.0f - FACE_OFFSET_X) / FIG_SCALE + FIG_HEAD_CX;
}

static float from_sy(float sy)
{
    return (sy - ROUND_LCD_HEIGHT / 2.0f - FACE_OFFSET_Y) / FIG_SCALE + FIG_HEAD_CY;
}

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static uint16_t pack_panel_f(float r, float g, float b)
{
    const int ri = (int)(clampf(r, 0, 255) + 0.5f);
    const int gi = (int)(clampf(g, 0, 255) + 0.5f);
    const int bi = (int)(clampf(b, 0, 255) + 0.5f);
    return PANEL(RGB565(ri, gi, bi));
}

static uint32_t next_random(void)
{
    s_random ^= s_random << 13;
    s_random ^= s_random >> 17;
    s_random ^= s_random << 5;
    return s_random;
}

static void vec_to_local(const eye_design_t *d, float x, float y, float *lx, float *ly)
{
    *lx = d->c * x + d->s * y;
    *ly = -d->s * x + d->c * y;
}

static uint32_t isqrt64(uint64_t v)
{
    uint64_t res = 0, bit = (uint64_t)1 << 62;
    while (bit > v) { bit >>= 2; }
    while (bit != 0) {
        if (v >= res + bit) { v -= res + bit; res = (res >> 1) + bit; }
        else { res >>= 1; }
        bit >>= 2;
    }
    return (uint32_t)res;
}

static uint32_t isqrt32(uint32_t v)
{
    uint32_t res = 0, bit = 1u << 30;
    while (bit > v) { bit >>= 2; }
    while (bit != 0) {
        if (v >= res + bit) { v -= res + bit; res = (res >> 1) + bit; }
        else { res >>= 1; }
        bit >>= 2;
    }
    return res;
}

/* ---- static parts (built once, floats are fine here) ---- */

static void build_eye_background(int index)
{
    const eye_design_t *d = &DESIGN[index];
    eye_t *eye = &s_eye[index];
    const float a = EYE_A, b = EYE_B, ai = EYE_A - EYE_RING, bi = EYE_B - EYE_RING;
    const float dot_x = to_sx(DOT_FIG_X), dot_y = to_sy(DOT_FIG_Y);
    const float dot_r = DOT_FIG_RADIUS * FIG_SCALE;

    for (int py = 0; py < eye->h; ++py) {
        for (int px = 0; px < eye->w; ++px) {
            float sr = 0, sg = 0, sb = 0;
            int eye_samples = 0;
            for (int sy = 0; sy < 3; ++sy) {
                for (int sx = 0; sx < 3; ++sx) {
                    const float scr_x = (float)(eye->x0 + px) + ((float)sx + 0.5f) / 3.0f;
                    const float scr_y = (float)(eye->y0 + py) + ((float)sy + 0.5f) / 3.0f;
                    float lx, ly;
                    vec_to_local(d, from_sx(scr_x) - d->cx, from_sy(scr_y) - d->cy, &lx, &ly);
                    const float e_out = (lx * lx) / (a * a) + (ly * ly) / (b * b);
                    const float e_in = (lx * lx) / (ai * ai) + (ly * ly) / (bi * bi);
                    if (e_in <= 1.0f) {
                        ++eye_samples; /* black */
                    } else if (e_out <= 1.0f) {
                        ++eye_samples;
                        sr += RING_R; sg += RING_G; sb += RING_B;
                    } else {
                        sr += HEAD_R; sg += HEAD_G; sb += HEAD_B;
                    }
                }
            }
            /* The dot sits in the corner of the right eye's box: bake it in. */
            const float ddx = (float)(eye->x0 + px) + 0.5f - dot_x;
            const float ddy = (float)(eye->y0 + py) + 0.5f - dot_y;
            const float dot_cover = clampf(dot_r + 0.5f - sqrtf(ddx * ddx + ddy * ddy), 0, 1);
            const float keep = 1.0f - dot_cover;
            eye->bg[py * eye->w + px] = pack_panel_f(sr / 9 * keep, sg / 9 * keep, sb / 9 * keep);
            eye->is_eye[py * eye->w + px] = (eye_samples > 0 && dot_cover <= 0.0f) ? 1 : 0;
        }
    }
}

static void blend_pixel(uint16_t *frame, int x, int y, float cover)
{
    if (x < 0 || x >= ROUND_LCD_WIDTH || y < 0 || y >= ROUND_LCD_HEIGHT || cover <= 0.0f) {
        return;
    }
    const float keep = 1.0f - clampf(cover, 0, 1); /* ink is black */
    frame[y * ROUND_LCD_WIDTH + x] = pack_panel_f(HEAD_R * keep, HEAD_G * keep, HEAD_B * keep);
}

static void draw_smile(uint16_t *frame)
{
    const float ox = 751.0f, oy = 482.0f;
    const float c[4][2] = { { 0, 24 }, { 18, 38 }, { 46, 38 }, { 71, 0 } };
    enum { STEPS = 48 };
    float px[STEPS + 1], py[STEPS + 1];
    for (int i = 0; i <= STEPS; ++i) {
        const float s = (float)i / STEPS, u = 1.0f - s;
        px[i] = to_sx(ox + u * u * u * c[0][0] + 3 * u * u * s * c[1][0] + 3 * u * s * s * c[2][0] + s * s * s * c[3][0]);
        py[i] = to_sy(oy + u * u * u * c[0][1] + 3 * u * u * s * c[1][1] + 3 * u * s * s * c[2][1] + s * s * s * c[3][1]);
    }
    const float radius = 13.0f * 0.5f * FIG_SCALE;
    float min_x = px[0], max_x = px[0], min_y = py[0], max_y = py[0];
    for (int i = 1; i <= STEPS; ++i) {
        min_x = fminf(min_x, px[i]); max_x = fmaxf(max_x, px[i]);
        min_y = fminf(min_y, py[i]); max_y = fmaxf(max_y, py[i]);
    }
    for (int y = (int)floorf(min_y - radius) - 1; y <= (int)ceilf(max_y + radius) + 1; ++y) {
        for (int x = (int)floorf(min_x - radius) - 1; x <= (int)ceilf(max_x + radius) + 1; ++x) {
            const float fx = (float)x + 0.5f, fy = (float)y + 0.5f;
            float best = 1.0e9f;
            for (int i = 0; i < STEPS; ++i) {
                const float vx = px[i + 1] - px[i], vy = py[i + 1] - py[i];
                const float wx = fx - px[i], wy = fy - py[i];
                const float len2 = vx * vx + vy * vy;
                const float t = len2 > 0.0f ? clampf((wx * vx + wy * vy) / len2, 0, 1) : 0.0f;
                const float dx = wx - t * vx, dy = wy - t * vy;
                best = fminf(best, dx * dx + dy * dy);
            }
            blend_pixel(frame, x, y, radius + 0.5f - sqrtf(best));
        }
    }
}

static void draw_dot(uint16_t *frame)
{
    const float cx = to_sx(DOT_FIG_X), cy = to_sy(DOT_FIG_Y), radius = DOT_FIG_RADIUS * FIG_SCALE;
    for (int y = (int)floorf(cy - radius) - 1; y <= (int)ceilf(cy + radius) + 1; ++y) {
        for (int x = (int)floorf(cx - radius) - 1; x <= (int)ceilf(cx + radius) + 1; ++x) {
            const float dx = (float)x + 0.5f - cx, dy = (float)y + 0.5f - cy;
            blend_pixel(frame, x, y, radius + 0.5f - sqrtf(dx * dx + dy * dy));
        }
    }
}

static void paint_static(void)
{
    uint16_t *frame = round_display_frame();
    for (int i = 0; i < ROUND_LCD_WIDTH * ROUND_LCD_HEIGHT; ++i) {
        frame[i] = HEAD_PANEL;
    }
    draw_smile(frame);
    draw_dot(frame);
    round_display_mark_rows(0, ROUND_LCD_HEIGHT - 1);
}

/* ---- soft body ---- */

/* twice the polygon area, in Q16 (Figma px^2 * 65536) */
static int64_t area2_q16(int32_t (*p)[2])
{
    int64_t s = 0;
    for (int i = 0; i < N_PTS; ++i) {
        const int j = (i + 1 == N_PTS) ? 0 : i + 1;
        s += (int64_t)p[i][0] * p[j][1] - (int64_t)p[j][0] * p[i][1];
    }
    return s;
}

static void build_body(int index)
{
    const eye_design_t *d = &DESIGN[index];
    eye_t *eye = &s_eye[index];

    /* The bean as drawn in Figma (a 75x100 box, notch on the right). */
    static const float path[5][4][2] = {
        { { 30, 3 }, { 46, 0 }, { 58, 8 }, { 56, 22 } },
        { { 56, 22 }, { 55, 32 }, { 62, 38 }, { 68, 48 } },
        { { 68, 48 }, { 76, 62 }, { 68, 90 }, { 40, 98 } },
        { { 40, 98 }, { 18, 104 }, { 0, 88 }, { 0, 62 } },
        { { 0, 62 }, { 0, 30 }, { 12, 6 }, { 30, 3 } },
    };
    enum { RAW = 200 };
    static float raw[RAW][2];
    static float cum[RAW + 1];
    static float rest[N_PTS][2];
    int n = 0;
    for (int seg = 0; seg < 5; ++seg) {
        for (int k = 0; k < 40; ++k) {
            const float s = (float)k / 40.0f, u = 1.0f - s;
            for (int axis = 0; axis < 2; ++axis) {
                raw[n][axis] = u * u * u * path[seg][0][axis] + 3 * u * u * s * path[seg][1][axis] +
                               3 * u * s * s * path[seg][2][axis] + s * s * s * path[seg][3][axis];
            }
            if (d->mirror) { raw[n][0] = 75.0f - raw[n][0]; }
            ++n;
        }
    }
    cum[0] = 0;
    for (int i = 0; i < RAW; ++i) {
        const int j = (i + 1) % RAW;
        cum[i + 1] = cum[i] + hypotf(raw[j][0] - raw[i][0], raw[j][1] - raw[i][1]);
    }
    float lo_x = 1e9f, lo_y = 1e9f, hi_x = -1e9f, hi_y = -1e9f;
    int j = 0;
    for (int i = 0; i < N_PTS; ++i) {
        const float want = cum[RAW] * (float)i / N_PTS;
        while (cum[j + 1] < want) { ++j; }
        const float f = (want - cum[j]) / (cum[j + 1] - cum[j]);
        const int k = (j + 1) % RAW;
        rest[i][0] = raw[j][0] + (raw[k][0] - raw[j][0]) * f;
        rest[i][1] = raw[j][1] + (raw[k][1] - raw[j][1]) * f;
        lo_x = fminf(lo_x, rest[i][0]); hi_x = fmaxf(hi_x, rest[i][0]);
        lo_y = fminf(lo_y, rest[i][1]); hi_y = fmaxf(hi_y, rest[i][1]);
    }
    /* centre it, and turn it so it stands upright on screen inside the tilted eye */
    float area2 = 0.0f;
    for (int i = 0; i < N_PTS; ++i) {
        const float x = rest[i][0] - 0.5f * (lo_x + hi_x);
        const float y = rest[i][1] - 0.5f * (lo_y + hi_y);
        vec_to_local(d, x, y, &rest[i][0], &rest[i][1]);
    }
    for (int i = 0; i < N_PTS; ++i) {
        const int k = (i + 1) % N_PTS;
        area2 += rest[i][0] * rest[k][1] - rest[k][0] * rest[i][1];
    }
    const bool reverse = area2 < 0.0f;
    for (int i = 0; i < N_PTS; ++i) {
        const float *r = rest[reverse ? N_PTS - 1 - i : i];
        const float ang = atan2f(r[1], r[0]);
        eye->rest[i][0] = (int32_t)lroundf(r[0] * 256.0f);
        eye->rest[i][1] = (int32_t)lroundf(r[1] * 256.0f);
        eye->pos[i][0] = eye->rest[i][0];
        eye->pos[i][1] = eye->rest[i][1];
        eye->vel[i][0] = eye->vel[i][1] = 0;
        eye->omega[i] = (int32_t)lroundf(
            (OMEGA + SPREAD * (0.6f * sinf(2 * ang + 0.7f) + 0.4f * cosf(ang + 1.9f))) * 256.0f);
        eye->cos3a[i] = (int32_t)lroundf(cosf(3 * ang) * 16384.0f);
        eye->sin3a[i] = (int32_t)lroundf(sinf(3 * ang) * 16384.0f);
    }
    eye->area0 = (float)area2_q16(eye->rest) / 131072.0f;
    eye->prev_area = eye->area0;

    /* eye-local Q8 -> box-relative 1/16 px:
     *   sx = to_sx(cx + c*x - s*y) - x0   (and likewise for y)          */
    const float k = FIG_SCALE * FX / 256.0f * 65536.0f;
    eye->sx_base = (int32_t)lroundf((to_sx(d->cx) - (float)eye->x0) * FX);
    eye->sy_base = (int32_t)lroundf((to_sy(d->cy) - (float)eye->y0) * FX);
    eye->sx_kx = (int32_t)lroundf(d->c * k);
    eye->sx_ky = (int32_t)lroundf(-d->s * k);
    eye->sy_kx = (int32_t)lroundf(d->s * k);
    eye->sy_ky = (int32_t)lroundf(d->c * k);
}

/* One physics step of 1/SUB_HZ s. (tx, ty) is where the body should sit,
 * eye-local Figma px; lid is how closed the eye is (0..1); t the clock in s. */
static void step_body(eye_t *eye, float tx, float ty, float lid, float t)
{
    /* per-step scalars (a few floats per step are cheap) */
    const float sxf = 1.0f + LID_SQ_X * lid, syf = 1.0f - LID_SQ_Y * lid;
    const int32_t sxq = (int32_t)(sxf * 16384.0f), syq = (int32_t)(syf * 16384.0f);
    const int32_t dropq = (int32_t)(LID_DROP * EYE_B * lid * 256.0f);
    const int32_t txq = (int32_t)(tx * 256.0f), tyq = (int32_t)(ty * 256.0f);

    int64_t sum_x = 0, sum_y = 0;
    for (int i = 0; i < N_PTS; ++i) {
        sum_x += eye->pos[i][0] - ((eye->rest[i][0] * sxq) >> 14);
        sum_y += eye->pos[i][1] - (((eye->rest[i][1] * syq) >> 14) + dropq);
    }
    const float ex = tx - (float)sum_x / (N_PTS * 256.0f);
    const float ey = ty - (float)sum_y / (N_PTS * 256.0f);
    const float dist = sqrtf(ex * ex + ey * ey);
    bool lead = false;
    if (dist > 0.4f) {
        const int32_t dxq = (int32_t)(ex / dist * 16384.0f), dyq = (int32_t)(ey / dist * 16384.0f);
        int32_t pmax = 1;
        for (int i = 0; i < N_PTS; ++i) {
            const int32_t p = (eye->rest[i][0] * dxq + eye->rest[i][1] * dyq) >> 14; /* Q8 */
            eye->proj[i] = p;
            const int32_t ap = p < 0 ? -p : p;
            if (ap > pmax) { pmax = ap; }
        }
        const float k = clampf(dist / 8.0f, 0, 1);
        const int32_t cf = (int32_t)(LEAD * k * 16384.0f * 65536.0f / (float)pmax);
        for (int i = 0; i < N_PTS; ++i) {
            eye->lead[i] = (int32_t)(((int64_t)eye->proj[i] * cf) >> 16); /* Q14 */
        }
        lead = true;
    }

    const float area_ref = eye->area0 * sxf * syf;
    const float area = (float)area2_q16(eye->pos) / 131072.0f;
    const float d_area = (area - eye->prev_area) * SUB_HZ;
    eye->prev_area = area;
    const float press = PRESSURE * clampf((area_ref - area) / area_ref, -0.5f, 0.5f) -
                        PRESSURE_DAMP * d_area / area_ref;
    const int32_t pressq = (int32_t)(press * 256.0f);
    const int32_t sw = (int32_t)(sinf(3.14159265f * t) * 16384.0f);
    const int32_t cw = (int32_t)(cosf(3.14159265f * t) * 16384.0f);
    const int32_t ripple_amp = (int32_t)(RIPPLE * 256.0f);
    const int32_t zeta2 = (int32_t)(2.0f * ZETA * 256.0f);

    for (int i = 0; i < N_PTS; ++i) {
        const int ip = (i == 0) ? N_PTS - 1 : i - 1, in = (i + 1 == N_PTS) ? 0 : i + 1;
        /* outward normal from the neighbours, Q14 */
        const int32_t tgx = eye->pos[in][0] - eye->pos[ip][0];
        const int32_t tgy = eye->pos[in][1] - eye->pos[ip][1];
        const uint64_t len2 = (uint64_t)((int64_t)tgx * tgx + (int64_t)tgy * tgy);
        const uint32_t len = len2 <= 0xFFFFFFFFu ? isqrt32((uint32_t)len2) : isqrt64(len2);
        int32_t nx = 0, ny = 0;
        if (len > 0) {
            /* neighbours are a few px apart (|tg| < 2^16 in Q8), so 32-bit
             * hardware division is enough; 64-bit division is a library call */
            nx = (tgy * 16384) / (int32_t)len;
            ny = (-tgx * 16384) / (int32_t)len;
        }
        int32_t o = eye->omega[i];
        if (lead) { o = (int32_t)(((int64_t)o * (16384 + eye->lead[i])) >> 14); }
        const int32_t o2 = (o * o) >> 8;          /* Q8 1/s^2 */
        const int32_t zo = (zeta2 * o) >> 8;      /* Q8 1/s   */
        const int32_t ripple = (int32_t)(((int64_t)ripple_amp *
            (((int64_t)sw * eye->cos3a[i] + (int64_t)cw * eye->sin3a[i]) >> 14)) >> 14);
        const int32_t normal_force = pressq + ripple;
        const int32_t gx = ((eye->rest[i][0] * sxq) >> 14) + txq;
        const int32_t gy = ((eye->rest[i][1] * syq) >> 14) + dropq + tyq;
        eye->acc[i][0] = (int32_t)(-(((int64_t)o2 * (eye->pos[i][0] - gx)) >> 8)
                                   - (((int64_t)zo * eye->vel[i][0]) >> 8)
                                   + COUPLING * (eye->pos[ip][0] + eye->pos[in][0] - 2 * eye->pos[i][0])
                                   + VISCOSITY * (eye->vel[ip][0] + eye->vel[in][0] - 2 * eye->vel[i][0])
                                   + (((int64_t)normal_force * nx) >> 14));
        eye->acc[i][1] = (int32_t)(-(((int64_t)o2 * (eye->pos[i][1] - gy)) >> 8)
                                   - (((int64_t)zo * eye->vel[i][1]) >> 8)
                                   + COUPLING * (eye->pos[ip][1] + eye->pos[in][1] - 2 * eye->pos[i][1])
                                   + VISCOSITY * (eye->vel[ip][1] + eye->vel[in][1] - 2 * eye->vel[i][1])
                                   + (((int64_t)normal_force * ny) >> 14));
    }

    /* integrate (x / 240 as x * 273 >> 16), then the eye wall */
    const int64_t wa2 = (int64_t)(WALL_A * 256.0f) * (int64_t)(WALL_A * 256.0f);
    const int64_t wb2 = (int64_t)(WALL_B * 256.0f) * (int64_t)(WALL_B * 256.0f);
    for (int i = 0; i < N_PTS; ++i) {
        eye->vel[i][0] += (int32_t)(((int64_t)eye->acc[i][0] * 273) >> 16);
        eye->vel[i][1] += (int32_t)(((int64_t)eye->acc[i][1] * 273) >> 16);
        eye->pos[i][0] += (int32_t)(((int64_t)eye->vel[i][0] * 273) >> 16);
        eye->pos[i][1] += (int32_t)(((int64_t)eye->vel[i][1] * 273) >> 16);
        const int64_t x = eye->pos[i][0], y = eye->pos[i][1];
        if ((x * x) / 1024 * (wb2 / 1024) + (y * y) / 1024 * (wa2 / 1024) > (wa2 / 1024) * (wb2 / 1024)) {
            /* rare: a point against the wall. Floats are fine here. */
            const float fx = (float)x / 256.0f, fy = (float)y / 256.0f;
            const float q = (fx / WALL_A) * (fx / WALL_A) + (fy / WALL_B) * (fy / WALL_B);
            const float kq = 1.0f / sqrtf(q);
            const float px = fx * kq, py = fy * kq;
            eye->pos[i][0] = (int32_t)(px * 256.0f);
            eye->pos[i][1] = (int32_t)(py * 256.0f);
            float wx = px / (WALL_A * WALL_A), wy = py / (WALL_B * WALL_B);
            const float wl = sqrtf(wx * wx + wy * wy);
            wx /= wl; wy /= wl;
            const float vn = ((float)eye->vel[i][0] * wx + (float)eye->vel[i][1] * wy);
            if (vn > 0.0f) {
                eye->vel[i][0] -= (int32_t)(vn * wx);
                eye->vel[i][1] -= (int32_t)(vn * wy);
            }
        }
    }
}

/* ---- per-frame drawing (integer only) ---- */

/* Fill the pupil polygon (box-relative, 1/16 px) with 4 sub-scanlines of
 * anti-aliasing and the pink-to-pale gradient, over the black eye. */
static void draw_pupil(eye_t *eye, uint16_t *frame, int32_t (*pt)[2], int32_t mean_y16)
{
    int32_t min_y = pt[0][1], max_y = pt[0][1];
    for (int i = 1; i < N_PTS; ++i) {
        if (pt[i][1] < min_y) { min_y = pt[i][1]; }
        if (pt[i][1] > max_y) { max_y = pt[i][1]; }
    }
    int row0 = min_y / FX, row1 = max_y / FX + 1;
    if (row0 < 0) { row0 = 0; }
    if (row1 > eye->h - 1) { row1 = eye->h - 1; }

    /* gradient: pink down to GRADIENT_HOLD of the pupil height, then to pale */
    const int32_t grad_h16 = (int32_t)(97.0f * FIG_SCALE * FX);
    const int32_t grad_top16 = mean_y16 - (int32_t)(48.0f * FIG_SCALE * FX);
    const int32_t hold16 = (int32_t)(GRADIENT_HOLD * (float)grad_h16);
    const int32_t fade16 = grad_h16 - hold16;

    static int32_t acc[MAX_BOX_W];
    for (int r = row0; r <= row1; ++r) {
        memset(acc, 0, sizeof(acc[0]) * (size_t)eye->w);
        bool any = false;
        for (int k = 0; k < 4; ++k) {
            const int32_t yy = r * FX + k * (FX / 4) + FX / 8;
            int32_t xs[16];
            int m = 0;
            for (int i = 0; i < N_PTS && m < 16; ++i) {
                const int j = (i + 1 == N_PTS) ? 0 : i + 1;
                const int32_t y0 = pt[i][1], y1 = pt[j][1];
                if ((y0 <= yy && y1 > yy) || (y1 <= yy && y0 > yy)) {
                    xs[m++] = pt[i][0] + (yy - y0) * (pt[j][0] - pt[i][0]) / (y1 - y0);
                }
            }
            for (int i = 1; i < m; ++i) {
                const int32_t v = xs[i];
                int q = i - 1;
                while (q >= 0 && xs[q] > v) { xs[q + 1] = xs[q]; --q; }
                xs[q + 1] = v;
            }
            for (int s = 0; s + 1 < m; s += 2) {
                int32_t xa = xs[s], xb = xs[s + 1];
                if (xa < 0) { xa = 0; }
                if (xb > eye->w * FX) { xb = eye->w * FX; }
                for (int c = xa / FX; c * FX < xb && c < eye->w; ++c) {
                    const int32_t lo = xa > c * FX ? xa : c * FX;
                    const int32_t hi = xb < (c + 1) * FX ? xb : (c + 1) * FX;
                    if (hi > lo) { acc[c] += hi - lo; any = true; }
                }
            }
        }
        if (!any) { continue; }
        const int32_t y16 = (eye->y0 + r) * FX + FX / 2;
        const int32_t into = y16 - grad_top16 - hold16;
        const int32_t u = into <= 0 ? 0 : (into >= fade16 ? 256 : (into * 256) / fade16);
        const int32_t cr = PINK_R + (((PALE_R - PINK_R) * u) >> 8);
        const int32_t cg = PINK_G + (((PALE_G - PINK_G) * u) >> 8);
        const int32_t cb = PINK_B + (((PALE_B - PINK_B) * u) >> 8);
        uint16_t *dst = &frame[(eye->y0 + r) * ROUND_LCD_WIDTH + eye->x0];
        for (int c = 0; c < eye->w; ++c) {
            if (acc[c] <= 0) { continue; }
            const int32_t cov = acc[c] > 4 * FX ? 4 * FX : acc[c]; /* 0..64 */
            dst[c] = PANEL(RGB565((cr * cov) >> 6, (cg * cov) >> 6, (cb * cov) >> 6));
        }
    }
}

static void draw_eye(int index, float lid)
{
    eye_t *eye = &s_eye[index];
    uint16_t *frame = round_display_frame();

    for (int r = 0; r < eye->h; ++r) {
        memcpy(&frame[(eye->y0 + r) * ROUND_LCD_WIDTH + eye->x0], &eye->bg[r * eye->w],
               (size_t)eye->w * sizeof(uint16_t));
    }

    static int32_t pt[N_PTS][2];
    int64_t sum_y = 0;
    for (int i = 0; i < N_PTS; ++i) {
        const int32_t x = eye->pos[i][0], y = eye->pos[i][1];
        pt[i][0] = eye->sx_base + (int32_t)(((int64_t)eye->sx_kx * x + (int64_t)eye->sx_ky * y) >> 16);
        pt[i][1] = eye->sy_base + (int32_t)(((int64_t)eye->sy_kx * x + (int64_t)eye->sy_ky * y) >> 16);
        sum_y += pt[i][1];
    }
    draw_pupil(eye, frame, pt, (int32_t)(sum_y / N_PTS) + eye->y0 * FX);

    /* lids: level edges in screen space that meet in a straight line */
    if (lid > 0.001f) {
        const float top = eye->lid_top + (eye->lid_meet - eye->lid_top) * lid;
        const float bottom = eye->lid_bottom + (eye->lid_meet - eye->lid_bottom) * lid;
        const int32_t top16 = (int32_t)(to_sy(top) * FX), bottom16 = (int32_t)(to_sy(bottom) * FX);
        const int32_t half_lash16 = (int32_t)(0.5f * LASH_WIDTH * FIG_SCALE * FX);
        for (int r = 0; r < eye->h; ++r) {
            const int32_t yc = (eye->y0 + r) * FX + FX / 2;
            const int32_t dl = yc - top16;
            uint16_t fill;
            if (dl >= -half_lash16 && dl <= half_lash16) { fill = RING_PANEL; }
            else if (yc < top16 || yc > bottom16) { fill = HEAD_PANEL; }
            else { continue; }
            uint16_t *dst = &frame[(eye->y0 + r) * ROUND_LCD_WIDTH + eye->x0];
            const uint8_t *mask = &eye->is_eye[r * eye->w];
            for (int c = 0; c < eye->w; ++c) {
                if (mask[c]) { dst[c] = fill; }
            }
        }
    }
    round_display_mark_rows(eye->y0, eye->y0 + eye->h - 1);
}

/* ---- public ---- */

esp_err_t figma_face_init(void)
{
    for (int i = 0; i < EYE_COUNT; ++i) {
        const eye_design_t *d = &DESIGN[i];
        eye_t *eye = &s_eye[i];
        /* screen box of the tilted ellipse */
        const float hx = sqrtf(EYE_A * d->c * EYE_A * d->c + EYE_B * d->s * EYE_B * d->s);
        const float hy = sqrtf(EYE_A * d->s * EYE_A * d->s + EYE_B * d->c * EYE_B * d->c);
        eye->x0 = (int)floorf(to_sx(d->cx - hx)) - 2;
        eye->y0 = (int)floorf(to_sy(d->cy - hy)) - 2;
        eye->w = (int)ceilf(to_sx(d->cx + hx)) + 3 - eye->x0;
        eye->h = (int)ceilf(to_sy(d->cy + hy)) + 3 - eye->y0;
        if (eye->w > MAX_BOX_W || eye->h > MAX_BOX_H || eye->x0 < 0 || eye->y0 < 0 ||
            eye->x0 + eye->w > ROUND_LCD_WIDTH || eye->y0 + eye->h > ROUND_LCD_HEIGHT) {
            return ESP_ERR_INVALID_SIZE;
        }
        eye->lid_top = d->cy - hy - 3.5f;
        eye->lid_bottom = d->cy + hy + 3.5f;
        eye->lid_meet = d->cy + LID_MEET * EYE_B;
        build_eye_background(i);
        build_body(i);
    }
    s_ready = true;
    s_full_repaint = true;
    return ESP_OK;
}

void figma_face_invalidate(void)
{
    s_full_repaint = true;
}

/* The look-around tour from the Figma loop (8.5 s). */
static void idle_gaze(float t, float *gx, float *gy)
{
    t = fmodf(t, 8.5f);
    if (t < 0) { t += 8.5f; }
    *gx = 0; *gy = 0;
    if (t >= 1.0f && t < 2.5f) { *gx = -1; }
    else if (t >= 2.5f && t < 4.0f) { *gx = 1; }
    else if (t >= 4.0f && t < 5.5f) { *gy = -1; }
    else if (t >= 5.5f && t < 7.0f) { *gy = 1; }
}

static float blink_amount(float e)
{
    if (e < 0.0f) { return 0.0f; }
    if (e < BLINK_CLOSE_S) { const float u = e / BLINK_CLOSE_S; return u * u; }
    if (e < BLINK_CLOSE_S + BLINK_HOLD_S) { return 1.0f; }
    if (e < BLINK_CLOSE_S + BLINK_HOLD_S + BLINK_OPEN_S) {
        const float u = (e - BLINK_CLOSE_S - BLINK_HOLD_S) / BLINK_OPEN_S;
        return (1 - u) * (1 - u);
    }
    return 0.0f;
}

esp_err_t figma_face_render(const pet_view_t *view, uint32_t now_ms)
{
    if (!s_ready) { return ESP_ERR_INVALID_STATE; }
#ifdef ESP_PLATFORM
    const int64_t t_start = esp_timer_get_time();
#endif
    if (s_full_repaint) {
        paint_static();
        s_full_repaint = false;
    }

    uint32_t elapsed_ms = 25;
    if (s_have_last_ms) {
        elapsed_ms = now_ms - s_last_ms;
        if (elapsed_ms > 100) { elapsed_ms = 100; }
    }
    s_last_ms = now_ms;
    s_have_last_ms = true;

    /* blink timing */
    if (!s_blink_scheduled) {
        s_next_blink_ms = now_ms + BLINK_MIN_MS + next_random() % BLINK_SPAN_MS;
        s_blink_scheduled = true;
    }
    if (!s_blinking && (int32_t)(now_ms - s_next_blink_ms) >= 0) {
        s_blinking = true;
        s_blink_start_ms = now_ms;
    }
    float hold_lid = 0.0f;
    bool tilted = false;
    float tilt_x = 0, tilt_y = 0;
    if (view != NULL) {
        if (view->id == PET_ASLEEP) { hold_lid = 1.0f; }
        else if (view->id == PET_BORED) { hold_lid = 0.45f; }
        tilted = view->tilt_x >= 10 || view->tilt_x <= -10 || view->tilt_y >= 10 || view->tilt_y <= -10;
        tilt_x = (float)view->tilt_x / 100.0f;
        tilt_y = (float)view->tilt_y / 100.0f;
    }

    /* physics at a fixed SUB_HZ */
    s_sub_carry += elapsed_ms * SUB_HZ;          /* in 1/1000 of a step */
    int steps = (int)(s_sub_carry / 1000U);
    s_sub_carry -= (uint32_t)steps * 1000U;
    if (steps > MAX_SUBSTEPS) { steps = MAX_SUBSTEPS; }
    float lid = hold_lid;
    for (int k = 0; k < steps; ++k) {
        ++s_sim_ms4;
        const float t = (float)s_sim_ms4 / SUB_HZ;
        float blink = 0.0f;
        if (s_blinking) {
            blink = blink_amount((float)(now_ms - s_blink_start_ms) / 1000.0f -
                                 (float)(steps - 1 - k) / SUB_HZ);
        }
        lid = fmaxf(hold_lid, blink);
        for (int i = 0; i < EYE_COUNT; ++i) {
            float gx, gy;
            if (tilted) { gx = tilt_x; gy = tilt_y; }
            else { idle_gaze(t - DESIGN[i].lag_s, &gx, &gy); }
            float lx, ly;
            vec_to_local(&DESIGN[i], gx * GAZE_RX, gy * GAZE_RY, &lx, &ly);
            step_body(&s_eye[i], lx, ly, lid, t);
        }
    }
    if (s_blinking && (float)(now_ms - s_blink_start_ms) / 1000.0f >=
                          BLINK_CLOSE_S + BLINK_HOLD_S + BLINK_OPEN_S) {
        s_blinking = false;
        s_blink_scheduled = false;
    }
#ifdef ESP_PLATFORM
    const int64_t t_physics = esp_timer_get_time();
#endif
    for (int i = 0; i < EYE_COUNT; ++i) {
        draw_eye(i, lid);
    }
#ifdef ESP_PLATFORM
    const int64_t t_draw = esp_timer_get_time();
#endif
    const esp_err_t err = oled_display_present();
#ifdef ESP_PLATFORM
    const int64_t t_end = esp_timer_get_time();
    static int64_t sum_phys, sum_draw, sum_send, last_log;
    static int frames;
    sum_phys += t_physics - t_start; sum_draw += t_draw - t_physics; sum_send += t_end - t_draw;
    ++frames;
    if (t_end - last_log > 5000000) {
        ESP_LOGI(TAG, "frame avg: physics %lld us, draw %lld us, send %lld us (%d frames)",
                 sum_phys / frames, sum_draw / frames, sum_send / frames, frames);
        sum_phys = sum_draw = sum_send = 0; frames = 0; last_log = t_end;
    }
#endif
    return err;
}
