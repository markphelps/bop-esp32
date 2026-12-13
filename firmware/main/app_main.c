// SPDX-FileCopyrightText: 2026 Mark Phelps
// SPDX-License-Identifier: Apache-2.0

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch.h"
#include "bsp/esp32_s3_touch_amoled_1_8.h"
#include "bsp/display.h"
#include "bsp/touch.h"
#include "cache.h"
#include "credentials.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_lvgl_port_touch.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "motion.h"
#include "power.h"
#include "provisioning/portal.h"
#include "screenshot.h"
#include "sdcard.h"
#include "spotify/spotify.h"
#include "ui/ui.h"
#include "wifi.h"

#define LVGL_TASK_CORE 1
#define SPOTIFY_TASK_CORE 0
// The draw buffer must sit in internal RAM for the display DMA. At 100 rows it
// took 73.6 KB, and with WiFi and the TLS sessions running internal RAM fell
// to 4 KB, where hardware AES failed to allocate. 50 rows give back 36.8 KB.
// A full screen then flushes in 9 chunks instead of 5; each flush waits for
// its DMA anyway, so only the small per-chunk cost grows.
#define DISPLAY_BUFFER_ROWS 50
// The BSP defines a zero display-lock timeout as an indefinite wait.
#define DISPLAY_LOCK_FOREVER_MS 0
#define CO5300_QSPI_NOP 0x02000000
// The motion task already waits half a second before it reports a turn.
#define ORIENTATION_CHECK_MS 250
// A quarter turn changes the shape of a chunk, so it cannot turn in place. It
// goes to the panel in strips through this DMA buffer of 4 KB, which internal
// RAM can spare, where a second full chunk of 36.8 KB would starve TLS.
#define TURN_BUFFER_PIXELS 2048

static const char *TAG = "bop";
static bop_credentials_t credentials;
static bop_provision_state_t provision_state = BOP_PROVISION_NONE;
static bop_portal_config_t portal_configuration;
static esp_lcd_panel_handle_t display_panel;
static esp_lcd_panel_io_handle_t display_panel_io;
// Only the LVGL task reads or writes these: the flush, the touch read, and the
// orientation timer all run there, and app_main sets landscape_ready under the
// display lock.
static bop_orientation_t screen_orientation = BOP_ORIENTATION_UPRIGHT;
static bool landscape_ready;
static uint16_t *turn_buffer;
static lv_indev_t *touch_input;

static lv_obj_t *prepare_setup_screen(void)
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_clean(screen);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x080808), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);
    return screen;
}

static void create_placeholder(const char *text)
{
    lv_obj_t *screen = prepare_setup_screen();
    lv_obj_t *label = lv_label_create(screen);
    lv_label_set_text(label, text);
    lv_obj_set_width(label, BSP_LCD_H_RES - 32);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_style_text_color(label, lv_color_hex(0x1DB954), LV_PART_MAIN);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_center(label);
}

static void create_portal_screen(const bop_portal_config_t *configuration)
{
    lv_obj_t *screen = prepare_setup_screen();

    lv_obj_t *heading = lv_label_create(screen);
    lv_label_set_text(heading, "Bop WiFi setup");
    lv_obj_set_width(heading, BSP_LCD_H_RES - 32);
    lv_obj_set_pos(heading, 16, 18);
    lv_obj_set_style_text_align(heading, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(heading, lv_color_hex(0x1DB954), 0);
    lv_obj_set_style_text_font(heading, &lv_font_montserrat_24, 0);

    lv_obj_t *credentials_label = lv_label_create(screen);
    lv_label_set_text_fmt(
        credentials_label,
        "Network: %s\nPassword: %s",
        configuration->ap_name,
        configuration->ap_password);
    lv_obj_set_width(credentials_label, BSP_LCD_H_RES - 32);
    lv_obj_set_pos(credentials_label, 16, 60);
    lv_obj_set_style_text_align(credentials_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(credentials_label, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(credentials_label, &lv_font_montserrat_14, 0);

    lv_obj_t *qr_code = lv_qrcode_create(screen);
    lv_qrcode_set_size(qr_code, 210);
    lv_qrcode_set_dark_color(qr_code, lv_color_hex(0x000000));
    lv_qrcode_set_light_color(qr_code, lv_color_hex(0xFFFFFF));
    lv_obj_align(qr_code, LV_ALIGN_TOP_MID, 0, 116);
    if (lv_qrcode_update(
            qr_code,
            configuration->qr_payload,
            strlen(configuration->qr_payload))
        != LV_RESULT_OK) {
        ESP_LOGE(TAG, "Setup QR code creation failed");
    }

    lv_obj_t *caption = lv_label_create(screen);
    lv_label_set_text(caption, "Scan to connect, then follow the setup page");
    lv_obj_set_width(caption, BSP_LCD_H_RES - 40);
    lv_obj_set_pos(caption, 20, 352);
    lv_obj_set_style_text_align(caption, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(caption, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(caption, &lv_font_montserrat_14, 0);
}

static esp_err_t show_placeholder(const char *text)
{
    if (!bsp_display_lock(DISPLAY_LOCK_FOREVER_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    create_placeholder(text);
    bsp_display_unlock();
    return ESP_OK;
}

static esp_err_t show_portal_screen(void)
{
    if (!bsp_display_lock(DISPLAY_LOCK_FOREVER_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    create_portal_screen(&portal_configuration);
    bsp_display_unlock();
    return ESP_OK;
}

static void log_free_memory(void)
{
    ESP_LOGI(
        TAG,
        "Free memory: internal %u KB (largest block %u KB, lowest %u KB), PSRAM %u KB",
        (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
        (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
        (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
        (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

static void startup_task(void *argument)
{
    bop_credentials_t *configured_credentials = argument;
    esp_err_t error = bop_wifi_init();
    if (provision_state == BOP_PROVISION_COMPLETE) {
        if (error == ESP_OK) {
            error = bop_wifi_connect(configured_credentials);
        }
        if (error == ESP_OK) {
            error = bop_time_sync();
            // An NTP server can miss one round of attempts. Giving up here left
            // Bop without Spotify, its library grid loading forever, until a
            // restart. The sync therefore repeats until it succeeds.
            while (error == ESP_ERR_TIMEOUT) {
                ESP_LOGW(TAG, "Time sync timed out; trying again");
                error = bop_time_sync();
            }
        }
        if (error == ESP_OK) {
            error = bop_spotify_start(configured_credentials);
        }
        if (error != ESP_OK) {
            ESP_LOGE(TAG, "Startup failed: %s", esp_err_to_name(error));
        }
        // WiFi, TLS, the display buffer, and the CPU caches share internal RAM.
        // The first line shows the room at start. The second, once the first
        // HTTPS connections run, also shows the lowest point so far: hardware
        // AES fails when too little internal RAM is left.
        log_free_memory();
        vTaskDelay(pdMS_TO_TICKS(30000));
        log_free_memory();
        vTaskDelete(NULL);
        return;
    }

    // Without full credentials, the kid-mode cache may still hold the library
    // IDs and pictures of an account that was removed, for example by
    // `mise run deprovision`. They go before anything else runs. The SD card
    // loses the same pictures and the logs of earlier runs, which name the
    // tracks that played.
    bop_cache_clear();
    bop_sdcard_erase_private_data();

    if (error == ESP_OK) {
        error = bop_wifi_connect_bounded(configured_credentials);
    }
    if (error == ESP_ERR_TIMEOUT) {
        error = bop_portal_start(&portal_configuration);
        if (error != ESP_OK) {
            ESP_LOGE(TAG, "Portal start failed: %s", esp_err_to_name(error));
            show_placeholder("WiFi setup failed.\nRestart Bop.");
        } else {
            esp_err_t display_error = show_portal_screen();
            if (display_error != ESP_OK) {
                ESP_LOGE(
                    TAG,
                    "Startup screen update failed: %s",
                    esp_err_to_name(display_error));
            }
        }
        vTaskDelete(NULL);
        return;
    }
    if (error != ESP_OK) {
        ESP_LOGE(TAG, "WiFi startup failed: %s", esp_err_to_name(error));
        show_placeholder("WiFi connection failed.\nRestart Bop.");
        vTaskDelete(NULL);
        return;
    }

    error = bop_time_sync();
    esp_err_t display_error;
    if (error == ESP_OK) {
        display_error = show_placeholder("WiFi ready.\nFinish setup:\nmise run provision");
    } else {
        ESP_LOGE(TAG, "Time synchronization failed: %s", esp_err_to_name(error));
        display_error = show_placeholder(
            "WiFi ready.\nTime sync failed.\nFinish setup:\nmise run provision");
    }
    if (display_error != ESP_OK) {
        ESP_LOGE(TAG, "Startup screen update failed: %s", esp_err_to_name(display_error));
    }
    vTaskDelete(NULL);
}

static void round_display_area(lv_event_t *event)
{
    lv_area_t *area = lv_event_get_param(event);
    area->x1 &= ~1;
    area->y1 &= ~1;
    area->x2 |= 1;
    area->y2 |= 1;
}

// A rectangle turned by 180 degrees is the same pixels in reverse order, so
// the chunk turns in place without a second buffer. Both panel sides have an
// even length, so the even-aligned area stays even-aligned.
static void turn_area_upside_down(lv_area_t *area, uint8_t *pixels)
{
    uint16_t *first = (uint16_t *)pixels;
    uint16_t *last = first + lv_area_get_size(area) - 1;
    while (first < last) {
        const uint16_t pixel = *first;
        *first++ = *last;
        *last-- = pixel;
    }
    const lv_area_t upright = *area;
    area->x1 = BSP_LCD_H_RES - 1 - upright.x2;
    area->x2 = BSP_LCD_H_RES - 1 - upright.x1;
    area->y1 = BSP_LCD_V_RES - 1 - upright.y2;
    area->y2 = BSP_LCD_V_RES - 1 - upright.y1;
}

static void draw_panel_area(const lv_area_t *area, const void *pixels)
{
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(
        display_panel,
        area->x1,
        area->y1,
        area->x2 + 1,
        area->y2 + 1,
        pixels));

    /* Send an encoded QSPI NOP after the color transfer. The parameter
       transfer waits until DMA is complete before LVGL reuses its buffer. */
    ESP_ERROR_CHECK(
        esp_lcd_panel_io_tx_param(display_panel_io, CO5300_QSPI_NOP, NULL, 0));
}

// In landscape the logical screen is 448 x 368. With the right edge up, a
// logical point (x, y) lies at panel column 367 - y and panel row x; with the
// left edge up, at panel column y and panel row 447 - x. A chunk of logical
// rows becomes a band of panel columns, sent in strips of whole panel rows.
// The chunk starts on an even row and column and ends on odd ones, and so does
// every strip, because the strip height is even and both panel sides are even.
static void flush_sideways(const lv_area_t *area, const uint16_t *pixels)
{
    const int32_t width = lv_area_get_width(area);
    const int32_t height = lv_area_get_height(area);
    const bool right_edge_up = screen_orientation == BOP_ORIENTATION_RIGHT_EDGE_UP;
    lv_area_t panel;
    if (right_edge_up) {
        panel.x1 = BSP_LCD_H_RES - 1 - area->y2;
        panel.x2 = BSP_LCD_H_RES - 1 - area->y1;
        panel.y1 = area->x1;
        panel.y2 = area->x2;
    } else {
        panel.x1 = area->y1;
        panel.x2 = area->y2;
        panel.y1 = BSP_LCD_V_RES - 1 - area->x2;
        panel.y2 = BSP_LCD_V_RES - 1 - area->x1;
    }
    const int32_t strip_rows = (TURN_BUFFER_PIXELS / height) & ~1;
    for (int32_t strip_top = panel.y1; strip_top <= panel.y2; strip_top += strip_rows) {
        lv_area_t strip = panel;
        strip.y1 = strip_top;
        if (strip_top + strip_rows - 1 < panel.y2) {
            strip.y2 = strip_top + strip_rows - 1;
        }
        uint16_t *out = turn_buffer;
        for (int32_t row = strip.y1 - panel.y1; row <= strip.y2 - panel.y1; ++row) {
            for (int32_t column = 0; column < height; ++column) {
                *out++ = right_edge_up
                    ? pixels[(height - 1 - column) * width + row]
                    : pixels[column * width + (width - 1 - row)];
            }
        }
        // The screenshot keeps the panel's own shape, so in landscape it
        // shows the picture lying on its side.
        bop_screenshot_mirror_area(&strip, (const uint8_t *)turn_buffer);
        draw_panel_area(&strip, turn_buffer);
    }
}

static void flush_display(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    lv_draw_sw_rgb565_swap(pixels, lv_area_get_size(area));
    if (bop_orientation_is_landscape(screen_orientation)) {
        flush_sideways(area, (const uint16_t *)pixels);
        lv_display_flush_ready(display);
        return;
    }
    // The screenshot shows the screen the way the child sees it, so the
    // mirror copies the chunk before it turns.
    bop_screenshot_mirror_area(area, pixels);
    lv_area_t panel_area = *area;
    if (screen_orientation == BOP_ORIENTATION_UPSIDE_DOWN) {
        turn_area_upside_down(&panel_area, pixels);
    }
    draw_panel_area(&panel_area, pixels);
    lv_display_flush_ready(display);
}

// The inverse of the flush: a panel point becomes a logical point.
static void turn_touch(
    esp_lcd_touch_handle_t touch,
    uint16_t *x,
    uint16_t *y,
    uint16_t *strength,
    uint8_t *point_count,
    uint8_t max_point_count)
{
    (void)touch;
    (void)strength;
    if (screen_orientation == BOP_ORIENTATION_UPRIGHT) {
        return;
    }
    for (uint8_t point = 0; point < *point_count && point < max_point_count; ++point) {
        // A controller can report the edge itself, which would wrap below zero.
        const uint16_t panel_x = x[point] < BSP_LCD_H_RES ? x[point] : BSP_LCD_H_RES - 1;
        const uint16_t panel_y = y[point] < BSP_LCD_V_RES ? y[point] : BSP_LCD_V_RES - 1;
        switch (screen_orientation) {
        case BOP_ORIENTATION_UPSIDE_DOWN:
            x[point] = BSP_LCD_H_RES - 1 - panel_x;
            y[point] = BSP_LCD_V_RES - 1 - panel_y;
            break;
        case BOP_ORIENTATION_RIGHT_EDGE_UP:
            x[point] = panel_y;
            y[point] = BSP_LCD_H_RES - 1 - panel_x;
            break;
        case BOP_ORIENTATION_LEFT_EDGE_UP:
            x[point] = BSP_LCD_V_RES - 1 - panel_y;
            y[point] = panel_x;
            break;
        default:
            break;
        }
    }
}

// LVGL itself never learns of the turn. Its own rotation would make
// esp_lvgl_port mirror the panel through MADCTL, and its software rotation
// needs a third DMA buffer in internal RAM that WiFi and TLS need. The flush
// and the touch read turn instead. Both run in the LVGL task, like this timer,
// so all three agree on screen_orientation without a lock.
static void follow_board_orientation(lv_timer_t *timer)
{
    const bop_orientation_t orientation = bop_motion_orientation();
    if (orientation == screen_orientation) {
        return;
    }
    // The setup screens have no landscape layout, and without the strip buffer
    // no quarter turn reaches the panel. The screen then keeps its orientation.
    const bool landscape = bop_orientation_is_landscape(orientation);
    if (landscape && !landscape_ready) {
        return;
    }
    // A finger on the screen would jump to another place, which LVGL reads as
    // a long swipe, so the turn waits for the release.
    if (touch_input != NULL && lv_indev_get_state(touch_input) == LV_INDEV_STATE_PRESSED) {
        return;
    }
    lv_display_t *display = lv_timer_get_user_data(timer);
    if (landscape != bop_orientation_is_landscape(screen_orientation)) {
        // The new resolution resizes the screens and layers and invalidates
        // the whole display. esp_lvgl_port answers it by sending the panel
        // its unchanged MADCTL value again, because rotation stays 0.
        lv_display_set_resolution(
            display,
            landscape ? BSP_LCD_V_RES : BSP_LCD_H_RES,
            landscape ? BSP_LCD_H_RES : BSP_LCD_V_RES);
        bop_ui_set_landscape(landscape);
    }
    screen_orientation = orientation;
    // Every pixel on the panel now sits in the wrong place. The system layer
    // covers the whole display, so this draws every layer again.
    lv_obj_invalidate(lv_display_get_layer_sys(display));
}

static esp_err_t recover_display_panel(void)
{
    esp_err_t error = esp_lcd_panel_disp_on_off(display_panel, false);
    if (error != ESP_OK) {
        return error;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    error = esp_lcd_panel_reset(display_panel);
    if (error != ESP_OK) {
        return error;
    }
    error = esp_lcd_panel_init(display_panel);
    if (error != ESP_OK) {
        return error;
    }
    return esp_lcd_panel_disp_on_off(display_panel, true);
}

static lv_display_t *start_display(void)
{
    lvgl_port_cfg_t lvgl_configuration = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_configuration.task_affinity = LVGL_TASK_CORE;
    if (lvgl_port_init(&lvgl_configuration) != ESP_OK) {
        return NULL;
    }

    bsp_display_config_t panel_configuration = {0};
    if (bsp_display_new(&panel_configuration, &display_panel, &display_panel_io) != ESP_OK) {
        return NULL;
    }
    esp_err_t recovery_error = recover_display_panel();
    if (recovery_error != ESP_OK) {
        ESP_LOGE(TAG, "Display panel recovery failed: %s", esp_err_to_name(recovery_error));
        return NULL;
    }

    const lvgl_port_display_cfg_t display_configuration = {
        .io_handle = display_panel_io,
        .panel_handle = display_panel,
        .buffer_size = BSP_LCD_H_RES * DISPLAY_BUFFER_ROWS,
        .double_buffer = false,
        .hres = BSP_LCD_H_RES,
        .vres = BSP_LCD_V_RES,
        .monochrome = false,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .rotation = {
            .swap_xy = false,
            .mirror_x = false,
            .mirror_y = false,
        },
        .flags = {
            .sw_rotate = false,
            .buff_dma = true,
            .buff_spiram = false,
            .swap_bytes = false,
        },
    };
    if (!lvgl_port_lock(0)) {
        return NULL;
    }
    lv_display_t *display = lvgl_port_add_disp(&display_configuration);
    if (display == NULL) {
        lvgl_port_unlock();
        return NULL;
    }
    lv_display_set_flush_cb(display, flush_display);
    const esp_lcd_panel_io_callbacks_t no_callbacks = {0};
    esp_err_t callback_error = esp_lcd_panel_io_register_event_callbacks(
        display_panel_io, &no_callbacks, NULL);
    if (callback_error != ESP_OK) {
        lvgl_port_unlock();
        return NULL;
    }
    lv_display_add_event_cb(display, round_display_area, LV_EVENT_INVALIDATE_AREA, NULL);
    lvgl_port_unlock();

    esp_lcd_touch_handle_t touch = NULL;
    if (bsp_touch_new(NULL, &touch) != ESP_OK) {
        return NULL;
    }
    // Set before LVGL reads the first point. The BSP leaves this hook empty.
    touch->config.process_coordinates = turn_touch;
    const lvgl_port_touch_cfg_t touch_configuration = {
        .disp = display,
        .handle = touch,
    };
    touch_input = lvgl_port_add_touch(&touch_configuration);
    if (touch_input == NULL) {
        return NULL;
    }
    // Without the timer the screen only stays upright, so Bop starts anyway.
    if (!lvgl_port_lock(0)) {
        return NULL;
    }
    lv_timer_t *orientation_timer =
        lv_timer_create(follow_board_orientation, ORIENTATION_CHECK_MS, display);
    lvgl_port_unlock();
    if (orientation_timer == NULL) {
        ESP_LOGW(TAG, "Screen rotation is unavailable: no room for its timer");
    }
#if CONFIG_BOP_SCREEN_LANDSCAPE
    turn_buffer = heap_caps_malloc(
        TURN_BUFFER_PIXELS * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (turn_buffer == NULL) {
        ESP_LOGW(TAG, "Landscape is unavailable: no room for its strip buffer");
    }
#endif
    if (bsp_display_brightness_init() != ESP_OK) {
        return NULL;
    }
    return display;
}

void app_main(void)
{
    // First, so the SD card log holds the whole start. Without a card Bop runs
    // the same, and the log stays on the serial port.
    // The screensaver clock and the SD card log show local time.
    setenv("TZ", CONFIG_BOP_TIMEZONE, 1);
    tzset();
    esp_err_t sdcard_error = bop_sdcard_start();
    if (sdcard_error != ESP_OK) {
        ESP_LOGW(TAG, "SD card log is unavailable: %s", esp_err_to_name(sdcard_error));
    }
    ESP_LOGI(TAG, "Starting the display");
    lv_display_t *display = start_display();
    if (display == NULL) {
        ESP_LOGE(TAG, "Display start failed");
        return;
    }
    esp_err_t screenshot_error = bop_screenshot_init();
    if (screenshot_error != ESP_OK) {
        ESP_LOGW(TAG, "Screenshot initialization failed: %s", esp_err_to_name(screenshot_error));
    }
    ESP_ERROR_CHECK(bsp_display_brightness_set(85));
    esp_err_t power_error = bop_power_start();
    if (power_error != ESP_OK) {
        ESP_LOGW(TAG, "Battery monitor is unavailable: %s", esp_err_to_name(power_error));
    }
    esp_err_t motion_error = bop_motion_start();
    if (motion_error != ESP_OK) {
        ESP_LOGW(
            TAG,
            "Motion sensor is unavailable (%s); only a touch wakes the screen",
            esp_err_to_name(motion_error));
    }
    // The cache opens before the UI and the Spotify task, which read it first.
    // Without it, both load from the network only.
    esp_err_t cache_error = bop_cache_init();
    if (cache_error != ESP_OK && cache_error != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "Library cache is unavailable: %s", esp_err_to_name(cache_error));
    }

    esp_err_t credentials_error = bop_credentials_init();
    if (credentials_error == ESP_OK) {
        credentials_error = bop_credentials_load(&credentials);
    }
    if (credentials_error == ESP_OK) {
        credentials_error = bop_credentials_state(&credentials, &provision_state);
    }
    if (credentials_error == ESP_OK && provision_state != BOP_PROVISION_COMPLETE) {
        credentials_error = bop_portal_prepare(&portal_configuration);
    }
    const bool provisioned = credentials_error == ESP_OK
        && provision_state == BOP_PROVISION_COMPLETE;

    if (!bsp_display_lock(0)) {
        ESP_LOGE(TAG, "LVGL lock failed");
        return;
    }
    esp_err_t ui_error = ESP_OK;
    if (provisioned) {
        ui_error = bop_ui_start();
        // Only the player and the grid have a landscape layout.
        landscape_ready = ui_error == ESP_OK && turn_buffer != NULL;
    } else if (credentials_error != ESP_OK) {
        create_placeholder("Credential error.\nRun:\nmise run deprovision");
    } else if (provision_state == BOP_PROVISION_NONE) {
        create_portal_screen(&portal_configuration);
    } else if (provision_state == BOP_PROVISION_WIFI_ONLY) {
        create_placeholder("Connecting to WiFi...");
    } else {
        create_placeholder("Credential error.\nRun:\nmise run deprovision");
    }
    // The start runs after an initialization error too, because the serial task
    // answers the host with or without the mirror. bop_screenshot_start refuses
    // on its own when the serial path never came up.
    if (ui_error == ESP_OK) {
        screenshot_error = bop_screenshot_start(display);
        if (screenshot_error != ESP_OK) {
            ESP_LOGW(TAG, "Screenshot task start failed: %s", esp_err_to_name(screenshot_error));
        }
    }
    bsp_display_unlock();

    if (ui_error != ESP_OK) {
        ESP_LOGE(TAG, "UI start failed: %s", esp_err_to_name(ui_error));
        return;
    }
    if (!provisioned) {
        if (credentials_error != ESP_OK) {
            ESP_LOGE(TAG, "Credential state failed: %s", esp_err_to_name(credentials_error));
            return;
        }
        if (provision_state == BOP_PROVISION_NONE) {
            esp_err_t portal_error = bop_portal_start(&portal_configuration);
            if (portal_error != ESP_OK) {
                ESP_LOGE(TAG, "Portal start failed: %s", esp_err_to_name(portal_error));
                show_placeholder("WiFi setup failed.\nRestart Bop.");
            }
            return;
        }
    }
    if (xTaskCreatePinnedToCore(
            startup_task, "bop_startup", 16384, &credentials, 5, NULL, SPOTIFY_TASK_CORE)
        != pdPASS) {
        ESP_LOGE(TAG, "Startup task creation failed");
    }
}
