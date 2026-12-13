#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 SiENcE
# SPDX-License-Identifier: Apache-2.0

"""Verify how the screen turns with the board.

The firmware turns the picture in `flush_display` and the touch points in
`turn_touch`, both in `firmware/main/app_main.c`. This check carries the same
formulas in Python, runs whole screens through them in every orientation, and
proves that a touch lands on the logical point that was drawn there. It also
pins the formulas in the C source, so the two cannot drift apart.
"""

from __future__ import annotations

from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FIRMWARE = ROOT / "firmware"
PANEL_WIDTH = 368
PANEL_HEIGHT = 448
TURN_BUFFER_PIXELS = 2048
# LVGL's partial buffer holds 368 x 50 pixels: 50 rows in portrait, and 41 in
# landscape, which the even-row rounding makes 40.
PORTRAIT_CHUNK_ROWS = 50
LANDSCAPE_CHUNK_ROWS = 40
UPRIGHT = "upright"
UPSIDE_DOWN = "upside down"
RIGHT_EDGE_UP = "right edge up"
LEFT_EDGE_UP = "left edge up"
ORIENTATIONS = (UPRIGHT, UPSIDE_DOWN, RIGHT_EDGE_UP, LEFT_EDGE_UP)


def read(relative: str) -> str:
    return (FIRMWARE / relative).read_text(encoding="utf-8")


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    end = source.index("\n}\n", start)
    return source[start:end]


def logical_size(orientation: str) -> tuple[int, int]:
    if orientation in (RIGHT_EDGE_UP, LEFT_EDGE_UP):
        return PANEL_HEIGHT, PANEL_WIDTH
    return PANEL_WIDTH, PANEL_HEIGHT


def flush(
    orientation: str,
    area: tuple[int, int, int, int],
    pixels: list[int],
    panel: list[list[int]],
) -> None:
    """Mirror `flush_display`, `turn_area_upside_down`, and `flush_sideways`."""
    x1, y1, x2, y2 = area
    width = x2 - x1 + 1
    height = y2 - y1 + 1
    assert len(pixels) == width * height
    if orientation == UPRIGHT:
        strips = [((x1, y1, x2, y2), pixels)]
    elif orientation == UPSIDE_DOWN:
        turned = (
            PANEL_WIDTH - 1 - x2,
            PANEL_HEIGHT - 1 - y2,
            PANEL_WIDTH - 1 - x1,
            PANEL_HEIGHT - 1 - y1,
        )
        strips = [(turned, list(reversed(pixels)))]
    else:
        right_edge_up = orientation == RIGHT_EDGE_UP
        if right_edge_up:
            px1, px2 = PANEL_WIDTH - 1 - y2, PANEL_WIDTH - 1 - y1
            py1, py2 = x1, x2
        else:
            px1, px2 = y1, y2
            py1, py2 = PANEL_HEIGHT - 1 - x2, PANEL_HEIGHT - 1 - x1
        strip_rows = (TURN_BUFFER_PIXELS // height) & ~1
        assert strip_rows >= 2
        strips = []
        for strip_top in range(py1, py2 + 1, strip_rows):
            strip_bottom = min(strip_top + strip_rows - 1, py2)
            out = []
            for row in range(strip_top - py1, strip_bottom - py1 + 1):
                for column in range(height):
                    if right_edge_up:
                        out.append(pixels[(height - 1 - column) * width + row])
                    else:
                        out.append(pixels[column * width + (width - 1 - row)])
            assert len(out) <= TURN_BUFFER_PIXELS
            strips.append(((px1, strip_top, px2, strip_bottom), out))
    for (sx1, sy1, sx2, sy2), data in strips:
        # The panel takes only even-aligned windows.
        assert sx1 % 2 == 0 and sy1 % 2 == 0, (orientation, area)
        assert sx2 % 2 == 1 and sy2 % 2 == 1, (orientation, area)
        assert 0 <= sx1 <= sx2 < PANEL_WIDTH and 0 <= sy1 <= sy2 < PANEL_HEIGHT
        strip_width = sx2 - sx1 + 1
        assert len(data) == strip_width * (sy2 - sy1 + 1)
        for index, value in enumerate(data):
            panel[sy1 + index // strip_width][sx1 + index % strip_width] = value


def touch(orientation: str, x: int, y: int) -> tuple[int, int]:
    """Mirror `turn_touch`: a panel point becomes a logical point."""
    if orientation == UPSIDE_DOWN:
        return PANEL_WIDTH - 1 - x, PANEL_HEIGHT - 1 - y
    if orientation == RIGHT_EDGE_UP:
        return y, PANEL_WIDTH - 1 - x
    if orientation == LEFT_EDGE_UP:
        return PANEL_HEIGHT - 1 - y, x
    return x, y


def test_picture_and_touch_agree() -> None:
    for orientation in ORIENTATIONS:
        width, height = logical_size(orientation)
        rows = LANDSCAPE_CHUNK_ROWS if width > height else PORTRAIT_CHUNK_ROWS
        panel = [[-1] * PANEL_WIDTH for _ in range(PANEL_HEIGHT)]
        # A full refresh, chunk by chunk, each logical pixel holding its index.
        for top in range(0, height, rows):
            bottom = min(top + rows, height) - 1
            pixels = [y * width + x for y in range(top, bottom + 1) for x in range(width)]
            flush(orientation, (0, top, width - 1, bottom), pixels, panel)
        for panel_y in range(PANEL_HEIGHT):
            for panel_x in range(PANEL_WIDTH):
                value = panel[panel_y][panel_x]
                assert value >= 0, (orientation, panel_x, panel_y)
                logical_x, logical_y = touch(orientation, panel_x, panel_y)
                assert 0 <= logical_x < width and 0 <= logical_y < height
                # A finger on this panel pixel touches the logical pixel drawn here.
                assert value == logical_y * width + logical_x, (orientation, panel_x, panel_y)
        # The top-left logical corner sits in the panel corner that now points
        # up and left.
        expected_corner = {
            UPRIGHT: (0, 0),
            UPSIDE_DOWN: (PANEL_WIDTH - 1, PANEL_HEIGHT - 1),
            RIGHT_EDGE_UP: (PANEL_WIDTH - 1, 0),
            LEFT_EDGE_UP: (0, PANEL_HEIGHT - 1),
        }[orientation]
        assert panel[expected_corner[1]][expected_corner[0]] == 0, orientation


def test_small_areas_stay_aligned() -> None:
    # A partial redraw, such as a label, is even-aligned by round_display_area
    # and must stay so in every orientation.
    for orientation in ORIENTATIONS:
        width, height = logical_size(orientation)
        panel = [[-1] * PANEL_WIDTH for _ in range(PANEL_HEIGHT)]
        for x1, y1, x2, y2 in (
            (0, 0, 1, 1),
            (10, 20, 171, 39),
            (width - 2, height - 40, width - 1, height - 1),
        ):
            size = (x2 - x1 + 1) * (y2 - y1 + 1)
            flush(orientation, (x1, y1, x2, y2), list(range(size)), panel)


def test_source_keeps_the_formulas() -> None:
    source = read("main/app_main.c")
    sideways = function_body(source, "static void flush_sideways(")
    for line in (
        "panel.x1 = BSP_LCD_H_RES - 1 - area->y2;",
        "panel.y1 = BSP_LCD_V_RES - 1 - area->x2;",
        "pixels[(height - 1 - column) * width + row]",
        "pixels[column * width + (width - 1 - row)]",
        "(TURN_BUFFER_PIXELS / height) & ~1",
    ):
        assert line in sideways, line
    assert f"#define TURN_BUFFER_PIXELS {TURN_BUFFER_PIXELS}" in source
    turn = function_body(source, "static void turn_touch(")
    for line in (
        "x[point] = BSP_LCD_H_RES - 1 - panel_x;",
        "y[point] = BSP_LCD_V_RES - 1 - panel_y;",
        "x[point] = panel_y;\n            y[point] = BSP_LCD_H_RES - 1 - panel_x;",
        "x[point] = BSP_LCD_V_RES - 1 - panel_y;\n            y[point] = panel_x;",
    ):
        assert line in turn, line


def test_flush_order() -> None:
    source = read("main/app_main.c")
    flush_body = function_body(
        source,
        "static void flush_display(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)",
    )
    # In portrait the screenshot copies the chunk before it turns, so it shows
    # the screen the way the child sees it. Landscape leaves first.
    order = (
        "lv_draw_sw_rgb565_swap(",
        "flush_sideways(area,",
        "bop_screenshot_mirror_area(area, pixels);",
        "turn_area_upside_down(&panel_area, pixels);",
        "draw_panel_area(&panel_area, pixels);",
    )
    positions = [flush_body.index(step) for step in order]
    assert positions == sorted(positions)
    # Both paths end the flush, the landscape one before its return.
    sideways_end = flush_body[flush_body.index("flush_sideways(area,") :]
    assert sideways_end.index("lv_display_flush_ready(display);") < sideways_end.index("return;")
    assert flush_body.rindex("lv_display_flush_ready(display);") > positions[-1]
    # Every transfer, in strips too, ends with the NOP that waits for its DMA.
    draw = function_body(source, "static void draw_panel_area(")
    assert draw.index("esp_lcd_panel_draw_bitmap(") < draw.index("CO5300_QSPI_NOP")
    assert source.count("esp_lcd_panel_draw_bitmap(") == 1
    sideways = function_body(source, "static void flush_sideways(")
    assert sideways.index("bop_screenshot_mirror_area(&strip,") < sideways.index(
        "draw_panel_area(&strip, turn_buffer);"
    )


def test_turn_waits_for_a_safe_moment() -> None:
    source = read("main/app_main.c")
    start = function_body(source, "static lv_display_t *start_display(void)")
    # The hook is set before LVGL reads the first point.
    hook = "touch->config.process_coordinates = turn_touch;"
    assert start.index(hook) < start.index("lvgl_port_add_touch(")
    assert "MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL" in start
    follow = function_body(source, "static void follow_board_orientation(")
    steps = (
        "if (landscape && !landscape_ready)",
        "LV_INDEV_STATE_PRESSED",
        "lv_display_set_resolution(",
        "bop_ui_set_landscape(landscape);",
        "screen_orientation = orientation;",
        "lv_obj_invalidate(",
    )
    positions = [follow.index(step) for step in steps]
    assert positions == sorted(positions)
    # Only the player and the grid have a landscape layout, and the strips need
    # their buffer.
    main = function_body(source, "void app_main(void)")
    assert "landscape_ready = ui_error == ESP_OK && turn_buffer != NULL;" in main
    assert main.index("ui_error = bop_ui_start();") < main.index("landscape_ready =")
    # LVGL rotation would make esp_lvgl_port send MADCTL mirror commands.
    assert "lv_display_set_rotation" not in source
    assert ".sw_rotate = false," in source


def test_layouts_follow_the_turn() -> None:
    ui = read("main/ui/ui.c")
    hook = function_body(ui, "void bop_ui_set_landscape(bool landscape)")
    assert hook.index("apply_layout();") < hook.index("bop_library_view_set_landscape(landscape);")
    start = function_body(ui, "esp_err_t bop_ui_start(void)")
    assert start.index("create_screensaver();") < start.index("apply_layout();")
    layout = function_body(ui, "static void apply_layout(void)")
    for part in ("ui.band", "ui.title", "ui.progress", "ui.home_button", "ui.gesture_layer"):
        assert part in layout, part
    library = read("main/ui/library_view.c")
    turn = function_body(library, "void bop_library_view_set_landscape(bool landscape)")
    assert "place_in_bar(view.back, BACK_LEFT, BUTTON_TOP);" in turn
    assert "place_in_bar(view.resume, RESUME_LEFT, BUTTON_TOP);" in turn


def test_motion_task_writes_no_flash() -> None:
    motion = read("main/motion.c")
    # Its stack lies in PSRAM, which a flash write makes unreachable.
    assert "MALLOC_CAP_SPIRAM" in motion
    for call in ("esp_partition_", "nvs_", "bop_cache_", "bop_credentials_"):
        assert call not in motion, call
    assert "static atomic_int orientation" in motion


def main() -> int:
    test_picture_and_touch_agree()
    test_small_areas_stay_aligned()
    test_source_keeps_the_formulas()
    test_flush_order()
    test_turn_waits_for_a_safe_moment()
    test_layouts_follow_the_turn()
    test_motion_task_writes_no_flash()
    print("Screen rotation checks passed.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        raise SystemExit(130) from None
