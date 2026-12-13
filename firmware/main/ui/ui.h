// SPDX-FileCopyrightText: 2026 Mark Phelps
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdbool.h>

#include "esp_err.h"

esp_err_t bop_ui_start(void);
// Moves the player and the album grid to the layout of the new screen shape.
// The caller has already set the LVGL resolution: 368 x 448 in portrait,
// 448 x 368 in landscape. Runs in the LVGL task, before the next refresh.
void bop_ui_set_landscape(bool landscape);
