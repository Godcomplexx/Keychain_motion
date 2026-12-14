#ifndef FIGMA_FACE_H
#define FIGMA_FACE_H

#include <stdint.h>

#include "esp_err.h"
#include "pet_face.h"

/*
 * The round-board face from the Figma design: a cream head that fills the
 * glass, two black eyes with a dark ring, pink bean-shaped pupils that drift
 * like blobs in a lava lamp, a lopsided smile and a small dot.
 *
 * Unlike pet_face, which redraws every frame from black, this keeps a
 * persistent picture in the display frame buffer and repaints only the eye
 * boxes that changed, so a still face costs no SPI traffic at all.
 */

/* Builds the sprites. Call once, after round_display_init(). */
esp_err_t figma_face_init(void);

/* Forces a full repaint on the next render, e.g. after another screen used the
 * frame buffer (the orientation check). */
void figma_face_invalidate(void);

/*
 * One frame. Uses view->tilt_x / tilt_y (-100..100) to aim the pupils when the
 * keychain is tilted, and otherwise looks around by itself. PET_ASLEEP closes
 * the eyes and PET_BORED half closes them.
 */
esp_err_t figma_face_render(const pet_view_t *view, uint32_t now_ms);

#endif
