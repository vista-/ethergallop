#include "esp_log.h"
#include "driver/spi_master.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_touch_ft5x06.h"
#include "esp_lvgl_port.h"
#include "diag_cmd.h"
#include "display_ui.h"

static const char *TAG = "display_ui";

// ---- "measurement device" look: dark panel, single amber accent,
// sharp corners. Retune here, not per-widget, to keep the palette
// consistent everywhere it's used. ----
#define UI_COLOR_BG     lv_color_hex(0x101010)
#define UI_COLOR_PANEL  lv_color_hex(0x1c1c1c)
#define UI_COLOR_ACCENT lv_color_hex(0xffb000) // phosphor amber
#define UI_COLOR_TEXT   lv_color_hex(0xd8d8d8)

static lv_style_t s_style_panel; // dark panel bg, thin amber border, no rounding
static lv_style_t s_style_mono;  // blocky monospace, amber text -- for numeric readouts and labels

// Tab index -> diag_cmd name. Order must match the lv_tabview_add_tab()
// calls in build_ui() below.
static const char *TAB_CMD_NAMES[] = { "rfc2544", "ptp", "netdiag", "sfp" };

static lv_obj_t *s_back_btn;
static lv_obj_t *s_tabview;

static void apply_instrument_styles(void)
{
    lv_style_init(&s_style_panel);
    lv_style_set_bg_color(&s_style_panel, UI_COLOR_PANEL);
    lv_style_set_bg_opa(&s_style_panel, LV_OPA_COVER);
    lv_style_set_border_color(&s_style_panel, UI_COLOR_ACCENT);
    lv_style_set_border_width(&s_style_panel, 1);
    lv_style_set_radius(&s_style_panel, 0);
    lv_style_set_text_color(&s_style_panel, UI_COLOR_TEXT);
    lv_style_set_pad_all(&s_style_panel, 4);

    lv_style_init(&s_style_mono);
    // Blocky/bitmap, not proportional -- reads as "instrument", and
    // digits don't shift width as readouts update. Requires
    // CONFIG_LV_FONT_UNSCII_16=y (menuconfig -> Component config ->
    // LVGL -> Font usage), not on by default.
    lv_style_set_text_font(&s_style_mono, &lv_font_unscii_16);
    lv_style_set_text_color(&s_style_mono, UI_COLOR_ACCENT);
}

static void retrigger_cb(lv_event_t *e)
{
    uint32_t tab_idx = lv_tabview_get_tab_active(s_tabview);
    if (tab_idx < sizeof(TAB_CMD_NAMES) / sizeof(TAB_CMD_NAMES[0])) {
        ESP_LOGI(TAG, "Retrigger: %s", TAB_CMD_NAMES[tab_idx]);
        diag_cmd_run(TAB_CMD_NAMES[tab_idx]);
    }
}

static void back_cb(lv_event_t *e)
{
    // No detail views exist yet, so this just hides itself again.
    // Once a detail view is pushed (e.g. tapping a report row for a
    // per-frame-size RFC2544 breakdown), that push should un-hide
    // this button and this handler should pop back to the tab
    // content instead.
    lv_obj_add_flag(s_back_btn, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t *build_top_bar(lv_obj_t *parent)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_remove_style_all(bar);
    lv_obj_add_style(bar, &s_style_panel, 0);
    lv_obj_set_size(bar, DISPLAY_UI_H_RES, 32);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_back_btn = lv_button_create(bar);
    lv_obj_set_style_radius(s_back_btn, 0, 0);
    lv_obj_add_flag(s_back_btn, LV_OBJ_FLAG_HIDDEN); // no detail views yet -- see back_cb()
    lv_obj_add_event_cb(s_back_btn, back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *back_lbl = lv_label_create(s_back_btn);
    lv_label_set_text(back_lbl, LV_SYMBOL_LEFT " BACK");

    lv_obj_t *title = lv_label_create(bar);
    lv_obj_add_style(title, &s_style_mono, 0);
    lv_label_set_text(title, "netdbg");

    lv_obj_t *retrigger_btn = lv_button_create(bar);
    lv_obj_set_style_radius(retrigger_btn, 0, 0);
    lv_obj_add_event_cb(retrigger_btn, retrigger_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *retrigger_lbl = lv_label_create(retrigger_btn);
    lv_label_set_text(retrigger_lbl, LV_SYMBOL_REFRESH " RUN");

    return bar;
}

// Standalone until each test wires real content in -- e.g. rfc2544's
// tab would build labels/charts from rfc2544_get_report() here
// instead. Kept as a placeholder so the tab/nav skeleton is testable
// on its own.
static void build_tab_placeholder(lv_obj_t *tab, const char *name)
{
    lv_obj_set_style_bg_color(tab, UI_COLOR_BG, 0);
    lv_obj_t *lbl = lv_label_create(tab);
    lv_obj_add_style(lbl, &s_style_mono, 0);
    lv_label_set_text_fmt(lbl, "%s\n(results go here)", name);
    lv_obj_center(lbl);
}

static void build_ui(void)
{
    apply_instrument_styles();

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, UI_COLOR_BG, 0);

    build_top_bar(scr);

    s_tabview = lv_tabview_create(scr);
    lv_tabview_set_tab_bar_position(s_tabview, LV_DIR_BOTTOM);
    lv_tabview_set_tab_bar_size(s_tabview, 40);
    lv_obj_set_size(s_tabview, DISPLAY_UI_H_RES, DISPLAY_UI_V_RES - 32);
    lv_obj_align(s_tabview, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_radius(s_tabview, 0, 0);

    // Order must match TAB_CMD_NAMES above.
    build_tab_placeholder(lv_tabview_add_tab(s_tabview, "RFC2544"), "RFC2544");
    build_tab_placeholder(lv_tabview_add_tab(s_tabview, "PTP"), "PTP");
    build_tab_placeholder(lv_tabview_add_tab(s_tabview, "NetDiag"), "NetDiag");
    build_tab_placeholder(lv_tabview_add_tab(s_tabview, "SFP"), "SFP");
}

static esp_err_t init_display(esp_lcd_panel_io_handle_t *out_io, esp_lcd_panel_handle_t *out_panel)
{
    spi_bus_config_t buscfg = {
        .mosi_io_num = DISPLAY_UI_PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = DISPLAY_UI_PIN_SCLK,
        .max_transfer_sz = DISPLAY_UI_H_RES * 80 * sizeof(uint16_t),
    };
    esp_err_t err = spi_bus_initialize(DISPLAY_UI_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) return err;

    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = DISPLAY_UI_PIN_CS,
        .dc_gpio_num = DISPLAY_UI_PIN_DC,
        .spi_mode = 0,
        .pclk_hz = 40 * 1000 * 1000,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .trans_queue_depth = 10,
    };
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)DISPLAY_UI_SPI_HOST, &io_config, out_io);
    if (err != ESP_OK) return err;

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = DISPLAY_UI_PIN_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR, // common for ILI9341 modules -- swap to RGB if colors come out wrong
        .bits_per_pixel = 16,
    };
    err = esp_lcd_new_panel_ili9341(*out_io, &panel_config, out_panel);
    if (err != ESP_OK) return err;

    ESP_ERROR_CHECK(esp_lcd_panel_reset(*out_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(*out_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(*out_panel, true));

    gpio_set_direction(DISPLAY_UI_PIN_BACKLIGHT, GPIO_MODE_OUTPUT);
    gpio_set_level(DISPLAY_UI_PIN_BACKLIGHT, 1);
    return ESP_OK;
}

static esp_err_t init_touch(esp_lcd_touch_handle_t *out_touch)
{
    i2c_master_bus_config_t i2c_bus_cfg = {
        .i2c_port = DISPLAY_UI_I2C_PORT,
        .sda_io_num = DISPLAY_UI_PIN_TOUCH_SDA,
        .scl_io_num = DISPLAY_UI_PIN_TOUCH_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t i2c_bus;
    esp_err_t err = i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus);
    if (err != ESP_OK) return err;

    // CAVEAT: esp_lcd_new_panel_io_i2c_v2() is the new-I2C-driver
    // variant name as of recent esp_lcd_touch releases; if this
    // particular symbol doesn't resolve against the exact
    // esp_lcd_touch_ft5x06 version the component manager fetches,
    // it's `esp_lcd_new_panel_io_i2c()` (legacy i2c_port_t-based)
    // instead -- a one-line swap, not a design change.
    esp_lcd_panel_io_handle_t touch_io_handle;
    esp_lcd_panel_io_i2c_config_t touch_io_config = ESP_LCD_TOUCH_IO_I2C_FT5x06_CONFIG();
    err = esp_lcd_new_panel_io_i2c(i2c_bus, &touch_io_config, &touch_io_handle);
    if (err != ESP_OK) return err;

    esp_lcd_touch_config_t touch_cfg = {
        .x_max = DISPLAY_UI_H_RES,
        .y_max = DISPLAY_UI_V_RES,
        .rst_gpio_num = DISPLAY_UI_PIN_TOUCH_RST,
        .int_gpio_num = DISPLAY_UI_PIN_TOUCH_INT,
        .levels = { .reset = 0, .interrupt = 0 },
        .flags = { .swap_xy = 0, .mirror_x = 0, .mirror_y = 0 }, // adjust to match how the panel is mounted
    };
    return esp_lcd_touch_new_i2c_ft5x06(touch_io_handle, &touch_cfg, out_touch);
}

esp_err_t display_ui_start(void)
{
    esp_lcd_panel_io_handle_t io_handle;
    esp_lcd_panel_handle_t panel_handle;
    ESP_ERROR_CHECK(init_display(&io_handle, &panel_handle));

    esp_lcd_touch_handle_t touch_handle;
    esp_err_t touch_err = init_touch(&touch_handle);
    if (touch_err != ESP_OK) {
        ESP_LOGW(TAG, "Touch init failed (%s) -- continuing with display only, no touch input",
                 esp_err_to_name(touch_err));
    }

    const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .buffer_size = DISPLAY_UI_H_RES * 40,
        .double_buffer = true,
        .hres = DISPLAY_UI_H_RES,
        .vres = DISPLAY_UI_V_RES,
        .monochrome = false,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .rotation = { .swap_xy = false, .mirror_x = true, .mirror_y = false },
        .flags = {
            .buff_dma = true,
            .swap_bytes = true, // ILI9341 over plain SPI usually wants this; flip if colors look wrong
        },
    };
    lv_display_t *disp = lvgl_port_add_disp(&disp_cfg);

    if (touch_err == ESP_OK) {
        const lvgl_port_touch_cfg_t touch_port_cfg = {
            .disp = disp,
            .handle = touch_handle,
        };
        lvgl_port_add_touch(&touch_port_cfg);
    }

    if (lvgl_port_lock(0)) {
        build_ui();
        lvgl_port_unlock();
    }

    ESP_LOGI(TAG, "Display UI ready (PLACEHOLDER pins -- update display_ui.h for your board)");
    return ESP_OK;
}
