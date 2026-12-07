/*
 * lvgl_10153_hwtest — ESP-IDF firmware that reproduces LVGL issue #10153
 * on real hardware (WKS-ESP32-P4-CB + 7" 1024x600 MIPI-DSI panel).
 *
 * Issue #10153: if properties are added to an lv_style_t *after* the style
 * has been added to a widget, the widget does not react to them. The cause is
 * LV_OBJ_STYLE_CACHE: the per-object property bitmaps are only built when a
 * style is added, so properties added later are never looked up.
 *
 * The screen shows three identical white moon images:
 *   1) props set BEFORE add_style            -> works on stock and fixed LVGL
 *   2) props set AFTER add_style (same
 *      LV_STATE_USER_1 snippet as #10153) +
 *      lv_obj_refresh_style(..., PROP_ANY)   -> stock: stays WHITE
 *                                               fixed: recolored, follows button
 *   3) props set AFTER add_style +
 *      lv_obj_report_style_change()          -> documented workaround, works
 *
 * Build twice:
 *   1. stock LVGL 9.3.0 (CONFIG_LV_OBJ_STYLE_CACHE=y) -> card 2 stays white.
 *   2. with patch/lv_obj_style.c.fixed applied      -> card 2 is recolored.
 */

#include <stdio.h>
#include <string.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/i2c_master.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_ldo_regulator.h"

#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_mipi_dsi.h"

#include "esp_lvgl_port.h"
#include "lvgl.h"

#include "board_config.h"

static const char *TAG = "lvgl_10153";

/* ------------------------------------------------------------------ */
/* Backlight: full on (the reference board drives it at 100% PWM).     */
/* ------------------------------------------------------------------ */
static void panel_power_init(void)
{
    /* Panel power enable, copied from the reference board constructor. */
    gpio_config_t pwr = {
        .pin_bit_mask = (1ULL << BOARD_POWER_ENABLE_PIN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&pwr);
    gpio_set_level(BOARD_POWER_ENABLE_PIN, 1);
}

static void backlight_init(void)
{
    /*
     * The backlight boost converter on this panel needs a real switching (PWM)
     * signal: a steady DC high level (GPIO high, or LEDC at 100% duty) leaves it
     * off. 25 kHz at ~88% duty is visually steady and bright enough.
     */
    ledc_timer_config_t bl_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 25000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&bl_timer));

    ledc_channel_config_t bl_channel = {
        .gpio_num = DISPLAY_BACKLIGHT_PIN,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 900, /* ~88% of 10-bit */
        .hpoint = 0,
        .flags = {
            .output_invert = 0,
        },
    };
    ESP_ERROR_CHECK(ledc_channel_config(&bl_channel));
    ESP_LOGI(TAG, "Backlight on: GPIO%d, 25kHz PWM duty=%d/1023",
             DISPLAY_BACKLIGHT_PIN, (int)ledc_get_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0));
}

/* ------------------------------------------------------------------ */
/* MIPI-DSI display bring-up (WKS-P4-CB, 7" EK79007 via ili9881c).     */
/* ------------------------------------------------------------------ */
static esp_lcd_panel_handle_t s_panel;
static esp_lcd_panel_io_handle_t s_panel_io;

static void mipi_display_init(void)
{
    /* LDO power for the MIPI DSI PHY. */
    ESP_LOGI(TAG, "Enable MIPI DSI PHY power (LDO ch%d, %dmV)",
             MIPI_DSI_PHY_PWR_LDO_CHAN, MIPI_DSI_PHY_PWR_LDO_VOLTAGE_MV);
    static esp_ldo_channel_handle_t phy_pwr_chan = NULL;
    esp_ldo_channel_config_t ldo_cfg = {
        .chan_id = MIPI_DSI_PHY_PWR_LDO_CHAN,
        .voltage_mv = MIPI_DSI_PHY_PWR_LDO_VOLTAGE_MV,
    };
    ESP_ERROR_CHECK(esp_ldo_acquire_channel(&ldo_cfg, &phy_pwr_chan));

    /* DSI bus. */
    esp_lcd_dsi_bus_handle_t mipi_dsi_bus = NULL;
    esp_lcd_dsi_bus_config_t bus_config = {
        .bus_id = 0,
        .num_data_lanes = LCD_MIPI_DSI_LANE_NUM,
        .phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT,
        .lane_bit_rate_mbps = MIPI_DSI_LANE_BITRATE_MBPS,
    };
    ESP_ERROR_CHECK(esp_lcd_new_dsi_bus(&bus_config, &mipi_dsi_bus));

    /* Panel IO (DBI). */
    esp_lcd_dbi_io_config_t dbi_config = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_dbi(mipi_dsi_bus, &dbi_config, &s_panel_io));

    /* DPI (video mode) timing. */
    esp_lcd_dpi_panel_config_t dpi_config = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = LCD_DPI_CLK_MHZ,
        .pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB565,
        .num_fbs = 1,
        .video_timing = {
            .h_size = LCD_H_SIZE,
            .v_size = LCD_V_SIZE,
            .hsync_pulse_width = LCD_HSYNC_PULSE_WIDTH,
            .hsync_back_porch = LCD_HSYNC_BACK_PORCH,
            .hsync_front_porch = LCD_HSYNC_FRONT_PORCH,
            .vsync_pulse_width = LCD_VSYNC_PULSE_WIDTH,
            .vsync_back_porch = LCD_VSYNC_BACK_PORCH,
            .vsync_front_porch = LCD_VSYNC_FRONT_PORCH,
        },
        .flags = {
            .use_dma2d = false,
        },
    };

    /*
     * Create the DPI panel directly instead of going through esp_lcd_new_panel_ili9881c().
     * The ILI9881C vendor driver unconditionally reads the panel ID over DCS
     * (esp_lcd_panel_io_rx_param of 0x00/0x01/0x02). The EK79007 controller used on
     * this 7" panel does not answer that read, and the DSI HAL polls the read FIFO
     * without a timeout, which hangs the CPU until the task watchdog fires.
     * Sending the documented init sequence by hand avoids that dead end.
     */
    ESP_LOGI(TAG, "Create MIPI DPI panel (EK79007, 7\" 1024x600)");
    ESP_ERROR_CHECK(esp_lcd_new_panel_dpi(mipi_dsi_bus, &dpi_config, &s_panel));

    /* Hardware reset: assert low, then release high and let the panel settle. */
    gpio_config_t rst_conf = {
        .pin_bit_mask = (1ULL << PIN_NUM_LCD_RST),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&rst_conf);
    gpio_set_level(PIN_NUM_LCD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_NUM_LCD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    /* Same command sequence the ILI9881C driver would send, minus the ID read. */
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(s_panel_io, 0xFF, (uint8_t[]){0x98, 0x81, 0x01}, 3));
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(s_panel_io, 0xB7, (uint8_t[]){0x03}, 1)); /* 2-lane */
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(s_panel_io, 0xFF, (uint8_t[]){0x98, 0x81, 0x00}, 3));
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(s_panel_io, 0x11, NULL, 0)); /* sleep out */
    vTaskDelay(pdMS_TO_TICKS(120));
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(s_panel_io, 0x36, (uint8_t[]){0x00}, 1)); /* MADCTL: RGB */
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(s_panel_io, 0x3A, (uint8_t[]){0x55}, 1)); /* COLMOD: RGB565 */

    for(size_t i = 0; i < LCD_INIT_CMDS_SIZE; i++) {
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(s_panel_io, lcd_init_cmds[i].cmd,
                                                  lcd_init_cmds[i].data, lcd_init_cmds[i].data_bytes));
        if(lcd_init_cmds[i].delay_ms) {
            vTaskDelay(pdMS_TO_TICKS(lcd_init_cmds[i].delay_ms));
        }
    }

    /* Start the video stream, then switch the panel on. */
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(s_panel_io, 0x29, NULL, 0)); /* display on */
}

/* ------------------------------------------------------------------ */
/* LVGL on esp_lvgl_port (DSI path).                                  */
/* ------------------------------------------------------------------ */
static void lvgl_init(void)
{
    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

    ESP_LOGI(TAG, "Initialize LVGL port");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 4;
#if CONFIG_SOC_CPU_CORES_NUM > 1
    port_cfg.task_affinity = 1;
#endif
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding MIPI-DSI display %dx%d", DISPLAY_WIDTH, DISPLAY_HEIGHT);
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = s_panel_io,
        .panel_handle = s_panel,
        .control_handle = NULL,
        .buffer_size = (uint32_t)DISPLAY_WIDTH * DISPLAY_HEIGHT,
        .double_buffer = false,
        .hres = (uint32_t)DISPLAY_WIDTH,
        .vres = (uint32_t)DISPLAY_HEIGHT,
        .monochrome = false,
        .rotation = {
            .swap_xy = DISPLAY_SWAP_XY,
            .mirror_x = DISPLAY_MIRROR_X,
            .mirror_y = DISPLAY_MIRROR_Y,
        },
        .flags = {
            .buff_dma = false,
            .buff_spiram = true,
            .sw_rotate = true,
        },
    };
    const lvgl_port_display_dsi_cfg_t dsi_cfg = {
        .flags = {
            .avoid_tearing = false,
        },
    };
    lv_display_t *disp = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_cfg);
    if (disp == NULL) {
        ESP_LOGE(TAG, "Failed to add display");
        return;
    }
    if (DISPLAY_OFFSET_X != 0 || DISPLAY_OFFSET_Y != 0) {
        lv_display_set_offset(disp, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y);
    }
}

/* ------------------------------------------------------------------ */
/* GT911 touch on I2C0 (board pins from the reference config).         */
/* ------------------------------------------------------------------ */
#define TP_I2C_SDA_PIN   GPIO_NUM_17
#define TP_I2C_SCL_PIN   GPIO_NUM_16
#define TP_INT_PIN       GPIO_NUM_15
#define TP_RST_PIN       GPIO_NUM_18

static void touch_init(void)
{
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = TP_I2C_SDA_PIN,
        .scl_io_num = TP_I2C_SCL_PIN,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {
            .enable_internal_pullup = true,
        },
    };
    i2c_master_bus_handle_t bus = NULL;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &bus));

    esp_lcd_panel_io_handle_t tp_io = NULL;
    esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
    io_cfg.scl_speed_hz = 400 * 1000;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(bus, &io_cfg, &tp_io));

    esp_lcd_touch_config_t tp_cfg = {
        .x_max = 1024,
        .y_max = 600,
        .rst_gpio_num = TP_RST_PIN,
        .int_gpio_num = TP_INT_PIN,
        .levels = {
            .reset = 0,
            .interrupt = 0,
        },
        .flags = {
            .swap_xy = 0,
            .mirror_x = 0,
            .mirror_y = 0,
        },
    };
    esp_lcd_touch_handle_t tp = NULL;
    ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_gt911(tp_io, &tp_cfg, &tp));

    const lvgl_port_touch_cfg_t touch_cfg = {
        .disp = lv_display_get_default(),
        .handle = tp,
    };
    lvgl_port_add_touch(&touch_cfg);
    ESP_LOGI(TAG, "GT911 touch initialized");
}

/* ------------------------------------------------------------------ */
/* Test image: a white crescent, like the moon image used in #10153.   */
/* The alpha channel keeps the recolored result in the shape of the    */
/* moon, so a missing recolor is obvious (the image stays white).      */
/* ------------------------------------------------------------------ */
#define MOON_W          64
#define MOON_SCALE      640     /* 64 px * 2.5 = 160 px on screen */
#define CARD_W          300
#define CARD_H          380
#define CARD_Y          100

static uint8_t moon_px[MOON_W * MOON_W * 4];
static lv_image_dsc_t moon_img = {
    .header = {
        .magic = LV_IMAGE_HEADER_MAGIC,
        .cf = LV_COLOR_FORMAT_ARGB8888,
        .w = MOON_W,
        .h = MOON_W,
        .stride = MOON_W * 4,
    },
    .data_size = sizeof(moon_px),
    .data = moon_px,
};

static void make_moon_image(void)
{
    /* Outer disk minus a shifted inner disk = crescent. */
    const float cx1 = 32.0f, cy1 = 32.0f, r1 = 28.0f;
    const float cx2 = 44.0f, cy2 = 26.0f, r2 = 26.0f;

    for (int y = 0; y < MOON_W; y++) {
        for (int x = 0; x < MOON_W; x++) {
            float dx1 = x - cx1, dy1 = y - cy1;
            float dx2 = x - cx2, dy2 = y - cy2;
            float d1 = sqrtf(dx1 * dx1 + dy1 * dy1);
            float d2 = sqrtf(dx2 * dx2 + dy2 * dy2);

            /* 1 px anti-aliased edge for both circles. */
            float a1 = r1 - d1 + 0.5f;
            float a2 = d2 - r2 + 0.5f;
            if (a1 > 1.0f) a1 = 1.0f;
            if (a1 < 0.0f) a1 = 0.0f;
            if (a2 > 1.0f) a2 = 1.0f;
            if (a2 < 0.0f) a2 = 0.0f;
            float a = a1 < a2 ? a1 : a2;

            uint8_t *p = &moon_px[(y * MOON_W + x) * 4];
            p[0] = 0xFF; /* B */
            p[1] = 0xFF; /* G */
            p[2] = 0xFF; /* R */
            p[3] = (uint8_t)(a * 255.0f + 0.5f); /* A */
        }
    }
}

static const uint32_t COLOR_HEX[] = { 0xFFA500, 0x00E5FF, 0xFF4D8D }; /* orange, cyan, pink */
static uint32_t color_idx;

static lv_style_t st_before;   /* props set before add_style */
static lv_style_t st_after;    /* props set after add_style + refresh_style(ANY) */
static lv_style_t st_report;   /* props set after add_style + report_style_change() */
static lv_obj_t *img_before;
static lv_obj_t *img_after;

static lv_obj_t *make_label(lv_obj_t *parent, const char *text, int32_t x, int32_t y,
                            int32_t w, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_pos(label, x, y);
    lv_obj_set_width(label, w);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(label, color, 0);
    if (font) lv_obj_set_style_text_font(label, font, 0);
    return label;
}

static lv_obj_t *make_card(lv_obj_t *parent, int32_t x)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_pos(card, x, CARD_Y);
    lv_obj_set_size(card, CARD_W, CARD_H);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x1B2432), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x334155), 0);
    return card;
}

static lv_obj_t *make_card_image(lv_obj_t *card)
{
    lv_obj_t *img = lv_image_create(card);
    lv_image_set_src(img, &moon_img);
    lv_image_set_scale(img, MOON_SCALE);
    lv_obj_align(img, LV_ALIGN_TOP_MID, 0, 60);
    return img;
}

static void toggle_color_cb(lv_event_t *e)
{
    LV_UNUSED(e);

    color_idx = (color_idx + 1) % (sizeof(COLOR_HEX) / sizeof(COLOR_HEX[0]));
    lv_color_t c = lv_color_hex(COLOR_HEX[color_idx]);

    /* 1) Bits were already set when the style was added: only a redraw is needed. */
    lv_style_set_image_recolor(&st_before, c);
    lv_obj_invalidate(img_before);

    /* 2) The "fixed" path: mutating the shared style, then notifying through
     *    lv_obj_refresh_style(). Stock LVGL 9.3.0 does not refresh its style
     *    cache here, so the image never changes color. */
    lv_style_set_image_recolor(&st_after, c);
    lv_obj_refresh_style(img_after, LV_PART_MAIN, LV_STYLE_PROP_ANY);

    /* 3) The documented workaround: report the change so every object using
     *    the style refreshes its cache. Works on stock and fixed LVGL. */
    lv_style_set_image_recolor(&st_report, c);
    lv_obj_report_style_change(&st_report);
}

static void create_test_ui(void)
{
    lv_obj_t *screen = lv_screen_active();
    lv_obj_remove_style_all(screen);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x0B1220), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    color_idx = 0;
    lv_color_t c = lv_color_hex(COLOR_HEX[color_idx]);

    /* -------- header -------- */
    make_label(screen,
               "LVGL issue #10153: lv_image ignores style properties set after lv_obj_add_style()",
               0, 12, DISPLAY_WIDTH, NULL, lv_color_white());
    make_label(screen,
               "WHITE moon = the image is not recolored        COLORED moon = the property is applied",
               0, 48, DISPLAY_WIDTH, NULL, lv_color_hex(0x94A3B8));

    /* -------- shared styles -------- */

    /* (1) props BEFORE add_style */
    lv_style_init(&st_before);
    lv_style_set_image_recolor(&st_before, c);
    lv_style_set_image_recolor_opa(&st_before, LV_OPA_COVER);

    /* (2) props AFTER add_style */
    lv_style_init(&st_after);

    /* (3) props AFTER add_style, notified with report_style_change() */
    lv_style_init(&st_report);

    /* -------- card 1: control -------- */
    lv_obj_t *card1 = make_card(screen, 24);
    img_before = make_card_image(card1);
    lv_obj_add_style(img_before, &st_before, 0);
    make_label(card1, "1) props BEFORE add_style", 0, 236, CARD_W, NULL, lv_color_white());
    make_label(card1, "control: always works", 0, 282, CARD_W, NULL, lv_color_hex(0x22C55E));
    make_label(card1, "lv_obj_add_style(img, &style, 0)", 0, 336, CARD_W, NULL,
               lv_color_hex(0x94A3B8));

    /* -------- card 2: the bug, exactly as in issue #10153 -------- */
    lv_obj_t *card2 = make_card(screen, 362);
    img_after = make_card_image(card2);
    /* The reporter uses a dummy state so his style wins over the theme. */
    lv_obj_add_state(img_after, LV_STATE_USER_1);
    lv_obj_add_style(img_after, &st_after, LV_PART_MAIN | LV_STATE_USER_1);
    lv_style_set_image_recolor(&st_after, lv_color_hex(0x000000));
    lv_style_set_image_recolor_opa(&st_after, LV_OPA_100);
    /* The notification the reporter is missing: updates the style cache. */
    lv_obj_refresh_style(img_after, LV_PART_MAIN, LV_STYLE_PROP_ANY);
    make_label(card2, "2) props AFTER add_style\n(LV_STATE_USER_1, as in #10153)", 0, 226,
               CARD_W, NULL, lv_color_white());
    make_label(card2, "stock: stays WHITE forever\nfixed: recolored + follows button", 0, 292,
               CARD_W, NULL, lv_color_hex(0xF59E0B));
    make_label(card2, "recolor = black, opa = LV_OPA_100", 0, 340, CARD_W, NULL,
               lv_color_hex(0x94A3B8));

    /* -------- card 3: documented workaround -------- */
    lv_obj_t *card3 = make_card(screen, 700);
    lv_obj_t *img3 = make_card_image(card3);
    lv_obj_add_style(img3, &st_report, 0);
    lv_style_set_image_recolor(&st_report, c);
    lv_style_set_image_recolor_opa(&st_report, LV_OPA_COVER);
    lv_obj_report_style_change(&st_report);
    make_label(card3, "3) props AFTER add_style +\nreport_style_change()", 0, 232, CARD_W,
               NULL, lv_color_white());
    make_label(card3, "documented workaround:\nalways works", 0, 292, CARD_W, NULL,
               lv_color_hex(0x22C55E));
    make_label(card3, "lv_obj_report_style_change(&style)", 0, 336, CARD_W, NULL,
               lv_color_hex(0x94A3B8));

    /* -------- toggle button -------- */
    lv_obj_t *btn = lv_button_create(screen);
    lv_obj_set_size(btn, 340, 62);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -28);
    lv_obj_set_style_radius(btn, 31, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x2563EB), 0);
    lv_obj_add_event_cb(btn, toggle_color_cb, LV_EVENT_CLICKED, NULL);
    make_label(btn, "TAP: toggle recolor color", 0, 0, 340, NULL, lv_color_white());
    lv_obj_center(lv_obj_get_child(btn, 0));
}

/* ------------------------------------------------------------------ */

void app_main(void)
{
    /* Build the white moon image used by all three cards. */
    make_moon_image();

    panel_power_init();
    mipi_display_init();
    lvgl_init();
    touch_init();

    /* Lock the LVGL port while we build the UI from this task. */
    if (lvgl_port_lock(portMAX_DELAY)) {
        create_test_ui();
        lvgl_port_unlock();
    }

    /* Light up only after the first UI frame is ready: no init flicker. */
    backlight_init();

    ESP_LOGI(TAG, "UI ready. Card 2 must be WHITE on stock LVGL, COLORED on fixed LVGL.");

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
