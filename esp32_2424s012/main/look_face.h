#ifndef LOOK_FACE_H
#define LOOK_FACE_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "pet_face.h"

/*
 * The round-board face from the Figma file "pet" (Frame 4), version 2:
 * a cream head, one white peanut-shaped pair of eyes with a smooth waist,
 * two black pupils with a highlight and two pink cheeks.
 *
 * It plays the loop that was built as a Smart Animate prototype in Figma:
 * centre -> right -> centre -> left -> centre -> up -> centre -> down -> centre.
 * Pupils travel and grow, the white part and the cheeks slide a little the same
 * way, and every second return to the centre "breathes" a bit.
 *
 * Like figma_face it keeps a persistent picture in the display frame buffer and
 * repaints only the band of rows the face lives in, and only when something
 * moved, so a still face costs no SPI traffic.
 */

/* Builds the lookup table of the white shape. Call once, after round_display_init(). */
esp_err_t look_face_init(void);

/* Forces a full repaint on the next render, e.g. after another screen used the
 * frame buffer (the orientation check). */
void look_face_invalidate(void);

/*
 * Feeds the accelerometer (screen axes, in g: x right, y up, z out of the glass).
 * While `live` is true the eyes follow the tilt: turn the board to the right and
 * they look right. Lying on a table or hanging straight keeps them centred; they
 * look up when the board is turned past level and down when the glass faces the floor.
 * When the sensor is not answering the face plays the timed look-around loop.
 */
void look_face_set_motion(bool live, float x_g, float y_g, float z_g);

/* While the board is being spun the eyes show turning spirals (set from the gesture code). */
void look_face_set_dizzy(bool on);

/* Nobody has picked the board up for a long time: the sad face replaces sleep and the idle face. */
void look_face_set_lonely(bool on);

/* It was spun for too long: a green, queasy face for a while. */
void look_face_set_sick(bool on);

/* One frame. `view` is accepted so main.c can stay unchanged. */
esp_err_t look_face_render(const pet_view_t *view, uint32_t now_ms);

#endif
