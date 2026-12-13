// SPDX-FileCopyrightText: 2026 SiENcE
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

// The QMI8658 motion sensor tells when someone picks up or tilts the board, so
// the screen wakes without a touch. Without the sensor, only a touch wakes it.

// Needs the board I2C bus, which the display start opens.
esp_err_t bop_motion_start(void);
// Counts the moves since start. A changed value means the board moved.
uint32_t bop_motion_count(void);
// Named by the edge of the screen that points up.
typedef enum {
    BOP_ORIENTATION_UPRIGHT,
    BOP_ORIENTATION_UPSIDE_DOWN,
    // The right edge points up: the board lies on its left edge.
    BOP_ORIENTATION_RIGHT_EDGE_UP,
    BOP_ORIENTATION_LEFT_EDGE_UP,
} bop_orientation_t;

// Stays upright without the sensor and when CONFIG_BOP_SCREEN_ROTATION is off.
// The two edge orientations come only with CONFIG_BOP_SCREEN_LANDSCAPE.
bop_orientation_t bop_motion_orientation(void);

static inline bool bop_orientation_is_landscape(bop_orientation_t orientation)
{
    return orientation == BOP_ORIENTATION_RIGHT_EDGE_UP
        || orientation == BOP_ORIENTATION_LEFT_EDGE_UP;
}
