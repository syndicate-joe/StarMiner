#include <stdio.h>
#include <string.h>
#include <math.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "lvgl.h"
#include "esp_lvgl_port.h"
#include "global_state.h"
#include "screen.h"
#include "nvs_config.h"
#include "display.h"
#include "system.h"
#include "thermal.h"
#include "esp_timer.h"
#include "asic.h"
#include "http_client/http_client.h"
#include "mqtt/mqtt_client.h"
#include "runtime_error.h"
#include "runtime_error_display.h"
#include "factory/final_test_service.h"
#include "input.h"
#include "startup_cooling.h"
#include "voltage_tuning.h"
#include "freertos/semphr.h"

typedef enum {
    SCR_SELF_TEST,
    SCR_OVERHEAT,
    SCR_ASIC_STATUS,
    SCR_STARTUP,
    SCR_WELCOME,
    SCR_CONNECTION,
    SCR_BITAXE_LOGO,
    SCR_OSMU_LOGO,
    SCR_URLS,
    SCR_STATS,
    SCR_MINING,
    SCR_WIFI,
    SCR_WORK_MODE,
    MAX_SCREENS,
} screen_t;

#define SCREEN_UPDATE_MS 500
#define MAX_SELF_TEST_MESSAGE_LENGTH 512

#define SCR_CAROUSEL_START SCR_URLS

extern const lv_img_dsc_t bitaxe_logo;
extern const lv_img_dsc_t osmu_logo;
extern const lv_img_dsc_t identify_text;

static lv_obj_t * screens[MAX_SCREENS];
static int delays_ms[MAX_SCREENS] = {
    [SCR_CONNECTION] = 1000, [SCR_BITAXE_LOGO] = 3000, [SCR_OSMU_LOGO] = 3000,
    [SCR_URLS] = 10000, [SCR_STATS] = 10000, [SCR_MINING] = 10000,
    [SCR_WIFI] = 10000, [SCR_WORK_MODE] = 10000,
};

static int current_screen_time_ms;
static int current_screen_delay_ms;

// static int screen_chars;
static int screen_lines;

static GlobalState * GLOBAL_STATE;
static const char *TAG = "screen";

static lv_obj_t *self_test_message_label;
static lv_obj_t *self_test_result_label;
static lv_obj_t *self_test_finished_label;
static lv_obj_t *self_test_title_label;
static lv_obj_t *boot_mode_screen;
static lv_obj_t *boot_mode_previous_screen;
static lv_obj_t *boot_mode_option_labels[SCREEN_BOOT_MODE_COUNT];
static lv_obj_t *boot_mode_countdown_label;

static lv_obj_t *overheat_ip_addr_label;

static lv_obj_t *asic_status_label;
static lv_obj_t *startup_ip_label;
static lv_obj_t *startup_title_label;
static lv_obj_t *startup_value_label;
static lv_obj_t *startup_message_label;

static lv_obj_t *mining_block_height_label;
static lv_obj_t *mining_network_difficulty_label;
static lv_obj_t *mining_scriptsig_label;

static lv_obj_t *connection_wifi_ssid_label;
static lv_obj_t *connection_wifi_status_label;

static lv_obj_t *urls_ip_addr_label;
static lv_obj_t *urls_mining_url_label;

static lv_obj_t *stats_hashrate_label;
static lv_obj_t *stats_efficiency_label;
static lv_obj_t *stats_difficulty_label;
static lv_obj_t *stats_temp_label;

static lv_obj_t *wifi_rssi_value_label;
static lv_obj_t *wifi_signal_strength_label;
static lv_obj_t *wifi_uptime_label;

static lv_obj_t *work_mode_model_label;
static lv_obj_t *work_mode_status_label;
static lv_obj_t *work_mode_server_label;
static lv_obj_t *work_mode_service_label;

static lv_obj_t *notification_label;
static lv_obj_t *identify_image;
static lv_obj_t *aging_result_label;

static float current_hashrate;
static float current_power;
static uint64_t current_difficulty;
static float current_chip_temp;

#define NOTIFICATION_SHARE_ACCEPTED (1 << 0)
#define NOTIFICATION_SHARE_REJECTED (1 << 1)
#define NOTIFICATION_WORK_RECEIVED  (1 << 2)

static const char *notifications[] = {
    "",     // 0b000: NONE
    "↑",    // 0b001:                   ACCEPTED
    "x",    // 0b010:          REJECTED
    "x↑",   // 0b011:          REJECTED ACCEPTED
    "↓",    // 0b100: RECEIVED
    "↕",    // 0b101: RECEIVED          ACCEPTED
    "x↓",   // 0b110: RECEIVED REJECTED 
    "x↕"    // 0b111: RECEIVED REJECTED ACCEPTED
};

static uint64_t current_shares_accepted;
static uint64_t current_shares_rejected;
static uint64_t current_work_received;
static int8_t current_rssi_value;
static int current_block_height;

static bool self_test_finished;
static char cached_work_mode_model[64] = {0};
static bool cached_work_mode_model_ready = false;
static lv_timer_t *screen_update_timer = NULL;
static lv_timer_t *uptime_update_timer = NULL;
static lv_timer_t *boot_mode_update_timer = NULL;
static bool screen_upgrade_deinit = false;
static runtime_error_snapshot_t screen_runtime_error_snapshot = {0};
static SemaphoreHandle_t boot_mode_confirm_semaphore = NULL;
static bool boot_mode_selection_active = false;
static screen_boot_mode_t boot_mode_current = SCREEN_BOOT_MODE_CANCEL;
static screen_boot_mode_t boot_mode_result = SCREEN_BOOT_MODE_CANCEL;
static int64_t boot_mode_deadline_us = 0;

static portMUX_TYPE display_text_mux = portMUX_INITIALIZER_UNLOCKED;
static struct {
    bool ready;
    bool active;
    bool dirty;
    int64_t deadline_us;
    char text[SCREEN_DISPLAY_TEXT_MAX_BYTES + 1];
} display_text_state;
static lv_obj_t *display_text_overlay;
static lv_obj_t *display_text_label;

static bool display_text_is_valid(const char *text)
{
    if (text == NULL) {
        return false;
    }
    size_t length = strnlen(text, SCREEN_DISPLAY_TEXT_MAX_BYTES + 1);
    if (length > SCREEN_DISPLAY_TEXT_MAX_BYTES) {
        return false;
    }

    unsigned characters = 0;
    bool visible = false;
    for (size_t i = 0; i < length;) {
        uint32_t codepoint = (uint8_t)text[i++];
        unsigned continuation = 0;
        uint32_t minimum = 0;
        if (codepoint >= 0xc2 && codepoint <= 0xdf) {
            codepoint &= 0x1f;
            continuation = 1;
            minimum = 0x80;
        } else if (codepoint >= 0xe0 && codepoint <= 0xef) {
            codepoint &= 0x0f;
            continuation = 2;
            minimum = 0x800;
        } else if (codepoint >= 0xf0 && codepoint <= 0xf4) {
            codepoint &= 0x07;
            continuation = 3;
            minimum = 0x10000;
        } else if (codepoint >= 0x80) {
            return false;
        }
        if (continuation > length - i) {
            return false;
        }
        while (continuation > 0) {
            --continuation;
            uint8_t next = (uint8_t)text[i++];
            if ((next & 0xc0) != 0x80) {
                return false;
            }
            codepoint = (codepoint << 6) | (next & 0x3f);
        }
        if (++characters > SCREEN_DISPLAY_TEXT_MAX_CHARS || codepoint < minimum ||
            codepoint > 0x10ffff || (codepoint >= 0xd800 && codepoint <= 0xdfff) ||
            codepoint < 0x20 || codepoint == 0x7f) {
            return false;
        }
        if (codepoint == ' ') {
            continue;
        }

        /* This built-in font lookup only reads constant glyph tables; it does
         * not allocate or access LVGL objects from the serial task. */
        lv_font_glyph_dsc_t glyph;
        if (!lv_font_get_glyph_dsc(&lv_font_montserrat_28, &glyph, codepoint, 0) ||
            glyph.is_placeholder || glyph.box_w == 0 || glyph.box_h == 0) {
            return false;
        }
        visible = true;
    }
    return length == 0 || visible;
}

esp_err_t screen_display_text(const char *text, uint32_t timeout_s)
{
    if (!display_text_is_valid(text)) {
        return ESP_ERR_INVALID_ARG;
    }

    int64_t deadline_us = timeout_s ? esp_timer_get_time() + (int64_t)timeout_s * 1000000LL : 0;
    portENTER_CRITICAL(&display_text_mux);
    if (!display_text_state.ready) {
        portEXIT_CRITICAL(&display_text_mux);
        return ESP_ERR_INVALID_STATE;
    }
    memcpy(display_text_state.text, text, strlen(text) + 1);
    display_text_state.active = text[0] != '\0';
    display_text_state.deadline_us = deadline_us;
    display_text_state.dirty = true;
    portEXIT_CRITICAL(&display_text_mux);
    return ESP_OK;
}

/* Called only by the LVGL timer; the serial task never touches LVGL objects. */
static bool update_display_text_overlay(void)
{
    char text[SCREEN_DISPLAY_TEXT_MAX_BYTES + 1];
    int64_t now_us = esp_timer_get_time();
    portENTER_CRITICAL(&display_text_mux);
    bool ready = display_text_state.ready;
    if (ready && display_text_state.active && display_text_state.deadline_us != 0 &&
        now_us >= display_text_state.deadline_us) {
        display_text_state.active = false;
    }
    bool active = ready && display_text_state.active;
    bool dirty = display_text_state.dirty;
    if (active && dirty) {
        memcpy(text, display_text_state.text, sizeof(text));
    }
    display_text_state.dirty = false;
    portEXIT_CRITICAL(&display_text_mux);

    if (ready) {
        if (active) {
            if (dirty) {
                lv_label_set_text(display_text_label, text);
            }
            lv_obj_remove_flag(display_text_overlay, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(display_text_overlay);
        } else {
            lv_obj_add_flag(display_text_overlay, LV_OBJ_FLAG_HIDDEN);
        }
    }
    return active;
}

static screen_t get_current_screen(void);
static bool screen_show(screen_t screen);
static void update_work_mode_screen_labels(void);
static bool screen_is_upgrade_active(void);


static const char *screen_boot_mode_to_string(screen_boot_mode_t mode)
{
    switch (mode) {
        case SCREEN_BOOT_MODE_PT:
            return "PT";
        case SCREEN_BOOT_MODE_FT2:
            return "FT2";
        case SCREEN_BOOT_MODE_CANCEL:
        default:
            return "CANCEL";
    }
}

static void screen_boot_mode_button_press(void)
{
    if (!boot_mode_selection_active) {
        return;
    }

    boot_mode_current = (screen_boot_mode_t)((boot_mode_current + 1) % SCREEN_BOOT_MODE_COUNT);
    boot_mode_deadline_us = esp_timer_get_time() + 3000000LL;
    ESP_LOGI(TAG, "Boot mode selection changed to %s, timeout reset to 3s",
             screen_boot_mode_to_string(boot_mode_current));
}

static const char *get_screen_server_status_string(void)
{
    if (!nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_REGISTER)) {
        return "unreg";
    }

    return (http_client_get_status() == HTTP_CLIENT_STATUS_ONLINE) ? "online" : "offline";
}

static const char *get_screen_service_status_string(void)
{
    switch (mqtt_client_get_health()) {
        case MQTT_HEALTH_ONLINE_ACTIVE:
            return "online*";
        case MQTT_HEALTH_ONLINE_IDLE:
            return "online";
        case MQTT_HEALTH_OFFLINE:
        default:
            return "offline";
    }
}

static bool is_screen_sleep_active(void)
{
    return GLOBAL_STATE && GLOBAL_STATE->SYSTEM_MODULE.sleep_mode_active;
}

static bool screen_is_upgrade_active(void)
{
    return screen_upgrade_deinit;
}

static void load_work_mode_model_cache(void)
{
    if (cached_work_mode_model_ready || !GLOBAL_STATE) {
        return;
    }

    char *device_model = nvs_config_get_string(NVS_CONFIG_DEVICE_MODEL);
    if (device_model && device_model[0] != '\0') {
        snprintf(cached_work_mode_model, sizeof(cached_work_mode_model), "%s", device_model);
    } else {
        snprintf(cached_work_mode_model, sizeof(cached_work_mode_model), "%s", GLOBAL_STATE->DEVICE_CONFIG.family.name);
    }

    if (device_model) {
        free(device_model);
        device_model = NULL;
    }

    cached_work_mode_model_ready = true;
}

static void set_identify_overlay(bool visible)
{
    if (screen_is_upgrade_active() || !identify_image || !notification_label) {
        return;
    }

    if (aging_result_label) {
        lv_obj_add_flag(aging_result_label, LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_set_flag(identify_image, LV_OBJ_FLAG_HIDDEN, !visible);
    lv_obj_set_style_bg_opa(lv_layer_top(), visible ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_color(lv_layer_top(), visible ? lv_color_black() : lv_color_white(), LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(notification_label, visible ? lv_color_white() : lv_color_black(), LV_PART_MAIN);
}

static void set_aging_result_overlay(bool visible, const char *text)
{
    if (screen_is_upgrade_active() || !identify_image || !aging_result_label || !notification_label) {
        return;
    }

    lv_obj_add_flag(identify_image, LV_OBJ_FLAG_HIDDEN);
    if (visible && text) {
        lv_label_set_text(aging_result_label, text);
    }
    lv_obj_set_flag(aging_result_label, LV_OBJ_FLAG_HIDDEN, !visible);
    lv_obj_set_style_bg_opa(lv_layer_top(), visible ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_color(lv_layer_top(), lv_color_white(), LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(notification_label, lv_color_black(), LV_PART_MAIN);
}

static void set_aging_success_overlay(const SelfTestModule *self_test)
{
    const bool external_ft2 = self_test->is_offline && !self_test->ft2_self_judgment;
    set_aging_result_overlay(true, external_ft2 ? "END" : "PASS");
}

static void format_aging_error_text(const SelfTestModule *self_test, char *out, size_t out_size)
{
    if (self_test == NULL || out == NULL || out_size == 0) {
        return;
    }

    snprintf(out, out_size, "%u", (unsigned)self_test->error_code);
}

static void update_final_test_result_overlay(const SelfTestModule *self_test)
{
    if (self_test_finished && self_test->is_success && (self_test->is_confirm || self_test->is_offline)) {
        set_aging_success_overlay(self_test);
    } else if (self_test_finished && !self_test->is_success) {
        char error_text[24];
        format_aging_error_text(self_test, error_text, sizeof(error_text));
        set_aging_result_overlay(true, error_text);
    } else {
        set_identify_overlay(false);
    }
}

static void set_slow_scrolling_text(lv_obj_t *label, const char *text)
{
    if (!text) text = "";
    if (!strcmp(lv_label_get_text(label), text)) return;

    const lv_font_t *font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    int32_t spacing = lv_obj_get_style_text_letter_space(label, LV_PART_MAIN);
    int32_t distance = lv_text_get_width(text, strlen(text), font, spacing)
        + lv_font_get_glyph_width(font, ' ', ' ') * LV_LABEL_WAIT_CHAR_COUNT;
    // A concrete duration avoids the speed encoding's 10-second cap on long messages.
    lv_obj_set_style_anim_duration(label, lv_anim_speed_to_time(20, 0, distance), LV_PART_MAIN);
    lv_label_set_text(label, text);
}

static void update_final_test_labels(SelfTestUiModule *self_test_ui)
{
    if (!self_test_message_label || !self_test_result_label || !self_test_finished_label) {
        return;
    }

    if (!self_test_ui_text_lock(self_test_ui, pdMS_TO_TICKS(SELF_TEST_UI_LOCK_TIMEOUT_MS))) {
        return;
    }

    set_slow_scrolling_text(self_test_message_label, self_test_ui->message);
    set_slow_scrolling_text(self_test_result_label, self_test_ui->result);
    set_slow_scrolling_text(self_test_finished_label, self_test_ui->finished);
    self_test_ui_text_unlock(self_test_ui);
}

static void update_failed_final_test_blink(const SelfTestModule *self_test)
{
    char error_text[24];
    format_aging_error_text(self_test, error_text, sizeof(error_text));
    if (lv_obj_has_flag(aging_result_label, LV_OBJ_FLAG_HIDDEN)) {
        set_aging_result_overlay(true, error_text);
    } else {
        set_aging_result_overlay(false, NULL);
    }
}

static void update_pt_self_test_screen(SelfTestModule *self_test, SelfTestUiModule *self_test_ui)
{
    if (!self_test_message_label || !self_test_result_label || !self_test_finished_label) {
        return;
    }

    lv_label_set_text(self_test_title_label, "BITAXE SELF-TEST");
    if (self_test_ui_text_lock(self_test_ui, pdMS_TO_TICKS(SELF_TEST_UI_LOCK_TIMEOUT_MS))) {
        lv_label_set_text(self_test_message_label, self_test_ui->message);

        if (self_test->is_finished && !self_test_finished) {
            self_test_finished = true;
            lv_label_set_text(self_test_result_label, self_test_ui->result);
            lv_label_set_text(self_test_finished_label, self_test_ui->finished);
        }
        self_test_ui_text_unlock(self_test_ui);
    }

    screen_show(SCR_SELF_TEST);
}

static void update_final_self_test_screen(SelfTestModule *self_test, SelfTestUiModule *self_test_ui, bool identifying)
{
    lv_label_set_text(self_test_title_label, self_test->is_offline ? "BITAXE FT2" : "BITAXE FINAL-TEST");

    if (identifying) {
        set_identify_overlay(true);
    } else if (self_test->is_all_finished && self_test_finished && !self_test->is_success) {
        update_failed_final_test_blink(self_test);
    } else {
        if (self_test->is_all_finished) self_test_finished = true;
        update_final_test_result_overlay(self_test);
    }

    if (!self_test_finished) {
        update_final_test_labels(self_test_ui);
    }

    screen_show(SCR_SELF_TEST);
}

static void show_sleep_work_screen(void)
{
    update_work_mode_screen_labels();
    screen_show(SCR_WORK_MODE);
}

static bool update_overheat_screen(SystemModule *module)
{
    if (!module->overheat_mode) {
        return false;
    }

    if (strcmp(module->ip_addr_str, lv_label_get_text(overheat_ip_addr_label)) != 0) {
        lv_label_set_text(overheat_ip_addr_label, module->ip_addr_str);
    }

    screen_show(SCR_OVERHEAT);
    return true;
}

static bool update_connection_screen(SystemModule *module)
{
    char wifi_ssid_text[64];
    bool is_wifi_ssid_changed;
    bool is_wifi_status_changed;

    snprintf(wifi_ssid_text,
             sizeof(wifi_ssid_text),
             "Wi-Fi: %s",
             module->ssid != NULL && module->ssid[0] != '\0' ? module->ssid : "");
    is_wifi_ssid_changed = strcmp(wifi_ssid_text, lv_label_get_text(connection_wifi_ssid_label)) != 0;
    is_wifi_status_changed = strcmp(module->wifi_status, lv_label_get_text(connection_wifi_status_label)) != 0;
    if (is_wifi_ssid_changed) {
        lv_label_set_text(connection_wifi_ssid_label, wifi_ssid_text);
    }
    if (is_wifi_status_changed) {
        lv_label_set_text(connection_wifi_status_label, module->wifi_status);
    }
    if (is_wifi_ssid_changed || is_wifi_status_changed) {
        screen_show(SCR_CONNECTION);
        return true;
    }

    if (module->ap_enabled || !module->is_connected) {
        screen_show(SCR_CONNECTION);
        return true;
    }

    return false;
}

static void update_wifi_rssi_labels(SystemModule *module)
{
    int8_t rssi_value = module->wifi_rssi_dbm;

    if (rssi_value == current_rssi_value) {
        return;
    }

    if (rssi_value > -50) {
        lv_label_set_text(wifi_signal_strength_label, "Signal: Excellent");
    } else if (rssi_value > -60) {
        lv_label_set_text(wifi_signal_strength_label, "Signal: Good");
    } else if (rssi_value > -70) {
        lv_label_set_text(wifi_signal_strength_label, "Signal: Fair");
    } else if (rssi_value > -128) {
        lv_label_set_text(wifi_signal_strength_label, "Signal: Weak");
    } else {
        lv_label_set_text(wifi_signal_strength_label, "Signal: --");
    }

    if (rssi_value > -128) {
        lv_label_set_text_fmt(wifi_rssi_value_label, "RSSI: %d dBm", rssi_value);
    } else {
        lv_label_set_text(wifi_rssi_value_label, "RSSI: -- dBm");
    }

    current_rssi_value = rssi_value;
}

static void update_share_notification(SystemModule *module)
{
    uint32_t shares_accepted = module->shares_accepted;
    uint32_t shares_rejected = module->shares_rejected;
    uint32_t work_received = module->work_received;

    if (current_shares_accepted != shares_accepted
        || current_shares_rejected != shares_rejected
        || current_work_received != work_received) {
        uint8_t state = 0;
        if (shares_accepted > current_shares_accepted) state |= NOTIFICATION_SHARE_ACCEPTED;
        if (shares_rejected > current_shares_rejected) state |= NOTIFICATION_SHARE_REJECTED;
        if (work_received > current_work_received) state |= NOTIFICATION_WORK_RECEIVED;

        lv_label_set_text(notification_label, notifications[state]);

        current_shares_accepted = shares_accepted;
        current_shares_rejected = shares_rejected;
        current_work_received = work_received;
    } else {
        lv_label_set_text(notification_label, "");
    }
}

static screen_t get_current_screen() {
    lv_obj_t * active_screen = lv_screen_active();
    for (screen_t scr = 0; scr < MAX_SCREENS; scr++) {
        if (screens[scr] == active_screen) return scr;
    }
    return -1;
}

static lv_obj_t * create_flex_screen(int expected_lines) {
    lv_obj_t * scr = lv_obj_create(NULL);

    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(scr, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    // Give text a bit more space on larger displays
    if (screen_lines > expected_lines) lv_obj_set_style_pad_row(scr, 1, LV_PART_MAIN);

    return scr;
}

static lv_obj_t * create_scr_self_test() {
    lv_obj_t * scr = create_flex_screen(4);

    self_test_title_label = lv_label_create(scr);
    lv_label_set_text(self_test_title_label, "BITAXE TEST");

    self_test_message_label = lv_label_create(scr);
    lv_obj_set_width(self_test_message_label, LV_HOR_RES);
    lv_label_set_long_mode(self_test_message_label, LV_LABEL_LONG_SCROLL_CIRCULAR);

    self_test_result_label = lv_label_create(scr);
    lv_obj_set_width(self_test_result_label, LV_HOR_RES);
    lv_label_set_long_mode(self_test_result_label, LV_LABEL_LONG_SCROLL_CIRCULAR);

    self_test_finished_label = lv_label_create(scr);
    lv_obj_set_width(self_test_finished_label, LV_HOR_RES);
    lv_label_set_long_mode(self_test_finished_label, LV_LABEL_LONG_SCROLL_CIRCULAR);

    return scr;
}

static lv_obj_t *create_scr_boot_mode(void)
{
    lv_obj_t *scr = lv_obj_create(NULL);

    boot_mode_countdown_label = lv_label_create(scr);
    lv_label_set_text(boot_mode_countdown_label, "5");
    lv_obj_align(boot_mode_countdown_label, LV_ALIGN_TOP_RIGHT, 0, 0);

    lv_obj_t *options = lv_obj_create(scr);
    lv_obj_remove_style_all(options);
    lv_obj_set_size(options, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(options, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(options, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(options, 6, LV_PART_MAIN);
    lv_obj_align(options, LV_ALIGN_CENTER, 0, 0);

    boot_mode_option_labels[SCREEN_BOOT_MODE_CANCEL] = lv_label_create(options);
    lv_label_set_text(boot_mode_option_labels[SCREEN_BOOT_MODE_CANCEL], "CANCEL");

    boot_mode_option_labels[SCREEN_BOOT_MODE_PT] = lv_label_create(options);
    lv_label_set_text(boot_mode_option_labels[SCREEN_BOOT_MODE_PT], "PT");

    boot_mode_option_labels[SCREEN_BOOT_MODE_FT2] = lv_label_create(options);
    lv_label_set_text(boot_mode_option_labels[SCREEN_BOOT_MODE_FT2], "FT2");

    return scr;
}

static lv_obj_t * create_scr_overheat() {
    lv_obj_t * scr = create_flex_screen(4);

    lv_obj_t *label1 = lv_label_create(scr);
    lv_label_set_text(label1, "DEVICE OVERHEAT!");

    lv_obj_t *label2 = lv_label_create(scr);
    lv_obj_set_width(label2, LV_HOR_RES);
    lv_label_set_long_mode(label2, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(label2, "Power, frequency and fan configurations have been reset. Go to AxeOS to reconfigure device.");

    lv_obj_t *label3 = lv_label_create(scr);
    lv_label_set_text(label3, "IP Address:");

    overheat_ip_addr_label = lv_label_create(scr);

    return scr;
}

static lv_obj_t * create_scr_asic_status() {
    lv_obj_t * scr = create_flex_screen(2);

    lv_obj_t *label1 = lv_label_create(scr);
    lv_label_set_text(label1, "ASIC STATUS:");

    asic_status_label = lv_label_create(scr);
    lv_label_set_long_mode(asic_status_label, LV_LABEL_LONG_SCROLL_CIRCULAR);

    return scr;
}

static lv_obj_t *create_scr_startup(void)
{
    lv_obj_t *scr = create_flex_screen(4);
    startup_ip_label = lv_label_create(scr);
    lv_obj_set_width(startup_ip_label, LV_HOR_RES);
    lv_label_set_long_mode(startup_ip_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    startup_title_label = lv_label_create(scr);
    startup_value_label = lv_label_create(scr);
    startup_message_label = lv_label_create(scr);
    lv_obj_set_width(startup_message_label, LV_HOR_RES);
    lv_label_set_long_mode(startup_message_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    return scr;
}

static bool update_startup_screen(void)
{
    startup_status_snapshot_t snapshot = startup_status_get(GLOBAL_STATE);
    if (snapshot.status == STARTUP_STATUS_NONE) return false;
    const char *title;
    const char *message;
    const SystemModule *module = &GLOBAL_STATE->SYSTEM_MODULE;
    const SelfTestModule *self_test = &GLOBAL_STATE->SELF_TEST_MODULE;
    const bool aging_status = self_test->is_active && !self_test->is_pt &&
        (snapshot.status == STARTUP_STATUS_COOLING || snapshot.status == STARTUP_STATUS_VOLTAGE_SCREENING);
    const char *address = module->is_connected && module->ip_addr_str[0] && strcmp(module->ip_addr_str, "0.0.0.0")
        ? module->ip_addr_str : "--";
    char ip[24];
    if (aging_status && self_test->is_offline) {
        snprintf(ip, sizeof(ip), "FT2");
    } else {
        snprintf(ip, sizeof(ip), "%s: %s", aging_status ? "FT-IP" : "IP", address);
    }
    char value[32];
    if (snapshot.status == STARTUP_STATUS_COOLING) {
        title = "Mode: Cooling";
        message = "Cooling in progress. Please wait.";
        float ambient = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.ambi_temp;
        if (isfinite(ambient)) snprintf(value, sizeof(value), "Ambi: %.1f C", (double)ambient);
        else snprintf(value, sizeof(value), "Ambi: -- C");
    } else {
        bool starting = snapshot.status == STARTUP_STATUS_STARTING;
        title = starting ? "Mode: Starting" : "Mode: VolScanning";
        message = starting ? "Initializing the ASIC and ramping up frequency. Please wait."
            : "No optimal operating voltage is saved for this frequency. Searching normally. Please wait.";
        char temperature[12];
        if (isfinite(snapshot.asic_temp_c)) snprintf(temperature, sizeof(temperature), "%.1f", (double)snapshot.asic_temp_c);
        else snprintf(temperature, sizeof(temperature), "--");
        snprintf(value, sizeof(value), "FVT: %.0f %u %s", (double)snapshot.frequency_mhz, snapshot.voltage_mv, temperature);
    }
    char elapsed[32];
    if (aging_status) {
        final_test_service_format_elapsed(self_test->aging_elapsed_seconds, elapsed, sizeof(elapsed));
        message = elapsed;
    }
    if (strcmp(lv_label_get_text(startup_ip_label), ip)) lv_label_set_text(startup_ip_label, ip);
    if (strcmp(lv_label_get_text(startup_title_label), title)) lv_label_set_text(startup_title_label, title);
    if (strcmp(lv_label_get_text(startup_value_label), value)) lv_label_set_text(startup_value_label, value);
    // Do not restart the scrolling explanation every 500 ms.
    set_slow_scrolling_text(startup_message_label, message);
    screen_show(SCR_STARTUP);
    return true;
}

static lv_obj_t * create_screen_with_qr(const char * ap_ssid, int expected_lines, lv_obj_t ** out_text_cont) {
    lv_obj_t * scr = lv_obj_create(NULL);
    lv_obj_set_flex_flow(scr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(scr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(scr, 2, LV_PART_MAIN);

    lv_obj_t * text_cont = lv_obj_create(scr);
    lv_obj_set_flex_flow(text_cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(text_cont, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_flex_grow(text_cont, 1);
    lv_obj_set_height(text_cont, LV_VER_RES);

    // Give text a bit more space on larger displays
    if (screen_lines > expected_lines) lv_obj_set_style_pad_row(text_cont, 1, LV_PART_MAIN);

    lv_obj_t * qr = lv_qrcode_create(scr);
    lv_qrcode_set_size(qr, 32);
    lv_qrcode_set_dark_color(qr, lv_color_black());
    lv_qrcode_set_light_color(qr, lv_color_white());

    char data[64];
    snprintf(data, sizeof(data), "WIFI:S:%s;;", ap_ssid);
    lv_qrcode_update(qr, data, strlen(data));

    *out_text_cont = text_cont;
    return scr;
}

static lv_obj_t * create_scr_welcome(const char * ap_ssid) {
    lv_obj_t * text_cont;
    lv_obj_t * scr = create_screen_with_qr(ap_ssid, 3, &text_cont);

    lv_obj_t *label1 = lv_label_create(text_cont);
    lv_obj_set_width(label1, lv_pct(100));
    lv_obj_set_style_anim_duration(label1, 15000, LV_PART_MAIN);
    lv_label_set_long_mode(label1, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(label1, "Welcome to your new Bitaxe! Connect to the configuration Wi-Fi and connect the Bitaxe to your network.");

    // add a bit of padding, it looks nicer this way
    lv_obj_set_style_pad_bottom(label1, 4, LV_PART_MAIN);

    lv_obj_t *label2 = lv_label_create(text_cont);
    lv_label_set_text(label2, "Setup Wi-Fi:");

    lv_obj_t *label3 = lv_label_create(text_cont);
    lv_label_set_text(label3, ap_ssid);

    return scr;
}

static lv_obj_t *create_scr_connection(const char *ssid, const char *wifi_status, const char *ap_ssid)
{
    lv_obj_t * text_cont;
    lv_obj_t * scr = create_screen_with_qr(ap_ssid, 4, &text_cont);

    connection_wifi_ssid_label = lv_label_create(text_cont);
    lv_obj_set_width(connection_wifi_ssid_label, lv_pct(100));
    lv_label_set_long_mode(connection_wifi_ssid_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text_fmt(connection_wifi_ssid_label,
                          "Wi-Fi: %s",
                          ssid != NULL && ssid[0] != '\0' ? ssid : "");

    connection_wifi_status_label = lv_label_create(text_cont);
    lv_obj_set_width(connection_wifi_status_label, lv_pct(100));
    lv_label_set_long_mode(connection_wifi_status_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(connection_wifi_status_label,
                      wifi_status != NULL && wifi_status[0] != '\0' ? wifi_status : "Initializing...");

    lv_obj_t *label3 = lv_label_create(text_cont);
    lv_label_set_text(label3, "Setup Wi-Fi:");

    lv_obj_t *label4 = lv_label_create(text_cont);
    lv_label_set_text(label4, ap_ssid);

    return scr;
}

static lv_obj_t * create_scr_bitaxe_logo(const char * name, const char * board_version) {
    lv_obj_t * scr = lv_obj_create(NULL);

    lv_obj_t *img = lv_img_create(scr);
    lv_img_set_src(img, &bitaxe_logo);
    lv_obj_align(img, LV_ALIGN_CENTER, 0, 1);

    lv_obj_t *label1 = lv_label_create(scr);
    lv_label_set_text(label1, name);
    lv_obj_align(label1, LV_ALIGN_RIGHT_MID, -6, -12);

    lv_obj_t *label2 = lv_label_create(scr);
    lv_label_set_text(label2, board_version);
    lv_obj_align(label2, LV_ALIGN_RIGHT_MID, -6, -4);

    return scr;
}

static lv_obj_t * create_scr_osmu_logo() {
    lv_obj_t * scr = lv_obj_create(NULL);

    lv_obj_t *img = lv_img_create(scr);
    lv_img_set_src(img, &osmu_logo);
    lv_obj_align(img, LV_ALIGN_CENTER, 0, 0);

    return scr;
}

static lv_obj_t * create_scr_urls() {
    lv_obj_t * scr = create_flex_screen(4);

    lv_obj_t *label1 = lv_label_create(scr);
    lv_label_set_text(label1, "Stratum Host:");

    urls_mining_url_label = lv_label_create(scr);
    lv_obj_set_width(urls_mining_url_label, LV_HOR_RES);
    lv_label_set_long_mode(urls_mining_url_label, LV_LABEL_LONG_SCROLL_CIRCULAR);

    lv_obj_t *label3 = lv_label_create(scr);
    lv_label_set_text(label3, "IP Address:");

    urls_ip_addr_label = lv_label_create(scr);

    return scr;
}

static lv_obj_t * create_scr_stats() {
    lv_obj_t * scr = create_flex_screen(4);

    stats_hashrate_label = lv_label_create(scr);
    lv_label_set_text(stats_hashrate_label, "Gh/s: --");

    stats_efficiency_label = lv_label_create(scr);
    lv_label_set_text(stats_efficiency_label, "J/Th: --");

    stats_difficulty_label = lv_label_create(scr);
    lv_label_set_text(stats_difficulty_label, "Best: --");

    stats_temp_label = lv_label_create(scr);
    lv_label_set_text(stats_temp_label, "Temp: --");

    return scr;
}

static lv_obj_t * create_scr_mining() {
    lv_obj_t * scr = create_flex_screen(4);

    mining_block_height_label = lv_label_create(scr);
    lv_label_set_text(mining_block_height_label, "Block: --");

    mining_network_difficulty_label = lv_label_create(scr);
    lv_label_set_text(mining_network_difficulty_label, "Difficulty: --");

    lv_obj_t *label3 = lv_label_create(scr);
    lv_label_set_text(label3, "Scriptsig:");

    mining_scriptsig_label = lv_label_create(scr);
    lv_label_set_text(mining_scriptsig_label, "--");
    lv_obj_set_width(mining_scriptsig_label, LV_HOR_RES);
    lv_label_set_long_mode(mining_scriptsig_label, LV_LABEL_LONG_SCROLL_CIRCULAR);

    return scr;
}

static lv_obj_t * create_scr_wifi() {
    lv_obj_t * scr = create_flex_screen(4);

    lv_obj_t *title_label = lv_label_create(scr);
    lv_label_set_text(title_label, "Wi-Fi Signal");

    wifi_rssi_value_label = lv_label_create(scr);
    lv_label_set_text(wifi_rssi_value_label, "RSSI: -- dBm");

    wifi_signal_strength_label = lv_label_create(scr);
    lv_label_set_text(wifi_signal_strength_label, "Signal: --%%");

    wifi_uptime_label = lv_label_create(scr);
    lv_label_set_text(wifi_uptime_label, "Uptime: --");

    return scr;
}

static const char *get_screen_work_mode_string(void)
{
    static char mode_text[32];
    uint16_t mode = nvs_config_get_u16(NVS_CONFIG_COMMON_WORK_MODE);
    unsigned stage = voltage_tuning_get_stage(GLOBAL_STATE);

    if (mode == 1) {
        if (!is_screen_sleep_active() && stage) {
            snprintf(mode_text, sizeof(mode_text), "sch:on-%u", stage);
            return mode_text;
        }
        snprintf(mode_text,
                 sizeof(mode_text),
                 "sch:%s",
                 is_screen_sleep_active() ? "off" : "on");
        return mode_text;
    }

    if (is_screen_sleep_active()) {
        return "sleep";
    }

    switch (mode) {
        case 0:
            if (stage) {
                snprintf(mode_text, sizeof(mode_text), "normal-%u", stage);
                return mode_text;
            }
            return "normal";
        case 2:
            return "sleep";
        default:
            return "unknown";
    }
}

static bool build_work_mode_error_codes(char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return false;
    }
    out[0] = '\0';

    if (!runtime_error_snapshot_init(&screen_runtime_error_snapshot)) {
        return false;
    }

    size_t active_count = runtime_error_snapshot_copy(&screen_runtime_error_snapshot);
    if (active_count == 0) {
        return false;
    }

    size_t used = 0;
    for (size_t i = 0; i < active_count; i++) {
        const char *code = screen_runtime_error_snapshot.items[i].code;
        if (!runtime_error_display_is_fault(code)) {
            continue;
        }

        int written = snprintf(out + used,
                               out_len - used,
                               "%s%s",
                               used > 0 ? "," : "",
                               code);
        if (written < 0 || (size_t)written >= out_len - used) {
            out[out_len - 1] = '\0';
            return out[0] != '\0';
        }
        used += (size_t)written;
    }

    return out[0] != '\0';
}

static lv_obj_t * create_scr_work_mode() {
    lv_obj_t * scr = create_flex_screen(4);

    work_mode_model_label = lv_label_create(scr);
    lv_obj_set_width(work_mode_model_label, LV_HOR_RES);
    lv_label_set_long_mode(work_mode_model_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(work_mode_model_label, "Model:");

    work_mode_status_label = lv_label_create(scr);
    lv_obj_set_width(work_mode_status_label, LV_HOR_RES);
    lv_label_set_long_mode(work_mode_status_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(work_mode_status_label, "Work:");

    lv_obj_t *line3 = lv_label_create(scr);
    work_mode_server_label = line3;
    lv_obj_set_width(work_mode_server_label, LV_HOR_RES);
    lv_label_set_long_mode(work_mode_server_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(work_mode_server_label, "Server:");

    lv_obj_t *line4 = lv_label_create(scr);
    work_mode_service_label = line4;
    lv_obj_set_width(work_mode_service_label, LV_HOR_RES);
    lv_label_set_long_mode(work_mode_service_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(work_mode_service_label, "Service:");

    return scr;
}

static void update_work_mode_screen_labels(void)
{
    SystemModule *module = GLOBAL_STATE ? &GLOBAL_STATE->SYSTEM_MODULE : NULL;

    if (module && module->is_firmware_update) {
        const char *filename = module->firmware_update_filename[0] ? module->firmware_update_filename : "firmware";
        const char *status = module->firmware_update_status[0] ? module->firmware_update_status : module->upgrade_status;
        int progress = module->upgrade_progress;
        char bytes_text[48] = "--";

        if (progress < 0) {
            progress = 0;
        } else if (progress > 100) {
            progress = 100;
        }

        if (module->upgrade_total_bytes > 0) {
            snprintf(bytes_text,
                     sizeof(bytes_text),
                     "%llu/%lluKB",
                     (unsigned long long)(module->upgrade_current_bytes / 1024),
                     (unsigned long long)(module->upgrade_total_bytes / 1024));
        } else if (module->upgrade_current_bytes > 0) {
            snprintf(bytes_text,
                     sizeof(bytes_text),
                     "%lluKB",
                     (unsigned long long)(module->upgrade_current_bytes / 1024));
        }

        if (work_mode_model_label) {
            lv_label_set_text_fmt(work_mode_model_label, "Upgrade: %s", filename);
        }
        if (work_mode_status_label) {
            lv_label_set_text_fmt(work_mode_status_label, "Status: %s", status[0] ? status : "Starting");
        }
        if (work_mode_server_label) {
            lv_label_set_text_fmt(work_mode_server_label, "Progress: %d%%", progress);
        }
        if (work_mode_service_label) {
            lv_label_set_text_fmt(work_mode_service_label, "Bytes: %s", bytes_text);
        }
        return;
    }

    load_work_mode_model_cache();
    const char *model_text = cached_work_mode_model_ready
                                 ? cached_work_mode_model
                                 : GLOBAL_STATE->DEVICE_CONFIG.family.name;

    if (work_mode_model_label) {
        lv_label_set_text_fmt(work_mode_model_label, "Model: %s", model_text);
    }
    if (work_mode_status_label) {
        char error_codes[512];
        const char *work_mode = get_screen_work_mode_string();
        if (build_work_mode_error_codes(error_codes, sizeof(error_codes))) {
            lv_label_set_text_fmt(work_mode_status_label, "Work: %s E:%s", work_mode, error_codes);
        } else {
            lv_label_set_text_fmt(work_mode_status_label, "Work: %s", work_mode);
        }
    }
    if (work_mode_server_label) {
        lv_label_set_text_fmt(work_mode_server_label, "Server: %s", get_screen_server_status_string());
    }
    if (work_mode_service_label) {
        lv_label_set_text_fmt(work_mode_service_label, "Service: %s", get_screen_service_status_string());
    }
}

static void scr_create_overlay()
{
    identify_image = lv_img_create(lv_layer_top());
    lv_img_set_src(identify_image, &identify_text);
    lv_obj_align(identify_image, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(identify_image, LV_OBJ_FLAG_HIDDEN);

    aging_result_label = lv_label_create(lv_layer_top());
    lv_label_set_text(aging_result_label, "");
    lv_obj_align(aging_result_label, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_text_font(aging_result_label, &lv_font_montserrat_28, LV_PART_MAIN);
    lv_obj_set_style_text_color(aging_result_label, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_text_outline_stroke_color(aging_result_label, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_text_outline_stroke_width(aging_result_label, 1, LV_PART_MAIN);
    lv_obj_set_style_text_outline_stroke_opa(aging_result_label, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(aging_result_label, LV_OBJ_FLAG_HIDDEN);

    notification_label = lv_label_create(lv_layer_top());
    lv_label_set_text(notification_label, "");
    lv_obj_align(notification_label, LV_ALIGN_TOP_RIGHT, 0, 0);

    /* The system layer stays above all existing top-layer notifications. */
    display_text_overlay = lv_obj_create(lv_layer_sys());
    lv_obj_set_size(display_text_overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(display_text_overlay, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(display_text_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(display_text_overlay, 0, 0);
    lv_obj_set_style_radius(display_text_overlay, 0, 0);
    lv_obj_set_style_pad_all(display_text_overlay, 0, 0);
    lv_obj_remove_flag(display_text_overlay, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(display_text_overlay, LV_OBJ_FLAG_HIDDEN);
    display_text_label = lv_label_create(display_text_overlay);
    lv_obj_set_size(display_text_label, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_max_height(display_text_label, LV_PCT(100), 0);
    lv_obj_align(display_text_label, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_long_mode(display_text_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_font(display_text_label, &lv_font_montserrat_28, LV_PART_MAIN);
    lv_obj_set_style_text_color(display_text_label, lv_color_black(), 0);
    lv_obj_set_style_text_outline_stroke_color(display_text_label, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_text_outline_stroke_width(display_text_label, 1, LV_PART_MAIN);
    lv_obj_set_style_text_outline_stroke_opa(display_text_label, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_text_align(display_text_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(display_text_label, "");
}

static bool screen_show(screen_t screen)
{
    if (screen_is_upgrade_active()) {
        return false;
    }

    if (SCR_CAROUSEL_START > screen) {
        lv_display_trigger_activity(NULL);
    }

    bool is_valid = true;
    screen_t current_screen = get_current_screen();
    if (current_screen != screen) {
        lv_obj_t * scr = screens[screen];

        is_valid = lv_obj_is_valid(scr);
        if (is_valid && lvgl_port_lock(0)) {
            bool auto_del = current_screen == SCR_BITAXE_LOGO || current_screen == SCR_OSMU_LOGO;
            lv_screen_load_anim(scr, LV_SCR_LOAD_ANIM_MOVE_LEFT, LV_DEF_REFR_PERIOD * 128 / 8, 0, auto_del);
            lvgl_port_unlock();
        }

        current_screen_time_ms = 0;
        current_screen_delay_ms = delays_ms[screen];
    }
    return is_valid;
}

void screen_next()
{
    if (screen_is_upgrade_active()) {
        return;
    }

    screen_t next_scr = get_current_screen();
    do {
        next_scr++;

        if (next_scr == MAX_SCREENS) {
            next_scr = SCR_CAROUSEL_START;
        }

    } while (!screen_show(next_scr));
}

static void update_boot_mode_screen(void)
{
    int64_t remaining_us = boot_mode_deadline_us - esp_timer_get_time();
    uint32_t remaining_seconds = remaining_us > 0
                                     ? (uint32_t)((remaining_us + 999999LL) / 1000000LL)
                                     : 0;

    for (screen_boot_mode_t mode = SCREEN_BOOT_MODE_PT; mode <= SCREEN_BOOT_MODE_CANCEL; mode++) {
        bool selected = mode == boot_mode_current;
        lv_obj_set_style_bg_opa(boot_mode_option_labels[mode], selected ? LV_OPA_COVER : LV_OPA_TRANSP,
                                LV_PART_MAIN);
        lv_obj_set_style_bg_color(boot_mode_option_labels[mode], lv_color_black(), LV_PART_MAIN);
        lv_obj_set_style_text_color(boot_mode_option_labels[mode],
                                    selected ? lv_color_white() : lv_color_black(), LV_PART_MAIN);
    }
    lv_label_set_text_fmt(boot_mode_countdown_label, "%u", (unsigned)remaining_seconds);

    if (remaining_us <= 0) {
        boot_mode_result = boot_mode_current;
        boot_mode_selection_active = false;
        ESP_LOGI(TAG, "Boot mode selection confirmed: %s", screen_boot_mode_to_string(boot_mode_result));
        if (boot_mode_confirm_semaphore != NULL) {
            xSemaphoreGive(boot_mode_confirm_semaphore);
        }
    }
}

static void boot_mode_update_cb(lv_timer_t *timer)
{
    (void)timer;
    if (boot_mode_selection_active) {
        update_boot_mode_screen();
    }
}

static void screen_update_cb(lv_timer_t * timer)
{
    (void)timer;

    bool display_text_active = update_display_text_overlay();

    if (screen_is_upgrade_active()) {
        goto screen_update_done;
    }

    SystemModule *module = &GLOBAL_STATE->SYSTEM_MODULE;
    SelfTestModule *self_test = &GLOBAL_STATE->SELF_TEST_MODULE;
    const bool identifying = SYSTEM_identify_active(module) && !(self_test->is_active && self_test->is_pt);
    int32_t display_timeout_config = nvs_config_get_i32(NVS_CONFIG_DISPLAY_TIMEOUT);

    if (display_text_active || 0 > display_timeout_config) {
        // display always on
        display_on(true);
    } else if (0 == display_timeout_config) {
        // display off
        display_on(false);
    } else {
        // display timeout
        const uint32_t display_timeout = display_timeout_config * 60 * 1000;

        if (!identifying && lv_display_get_inactive_time(NULL) > display_timeout && SCR_CAROUSEL_START <= get_current_screen()) {
            display_on(false);
        } else {
            display_on(true);
        }
    }

    if (self_test->is_active) {
        if (update_startup_screen()) {
            set_identify_overlay(identifying);
            goto screen_update_done;
        }
        if (!self_test->aging_ready) {
            if (get_current_screen() == SCR_STARTUP) {
                update_final_self_test_screen(self_test, &GLOBAL_STATE->SELF_TEST_UI_MODULE, identifying);
            } else if (!self_test->is_pt) {
                set_identify_overlay(identifying);
            }
            goto screen_update_done;
        }
        if (self_test->is_pt) {
            update_pt_self_test_screen(self_test, &GLOBAL_STATE->SELF_TEST_UI_MODULE);
        } else {
            update_final_self_test_screen(self_test, &GLOBAL_STATE->SELF_TEST_UI_MODULE, identifying);
        }
        goto screen_update_done;
    }

    bool sleep_active = is_screen_sleep_active();

    set_identify_overlay(identifying);

    if (module->asic_status) {
        lv_label_set_text(asic_status_label, module->asic_status);

        screen_show(SCR_ASIC_STATUS);
        goto screen_update_done;
    }

    if (update_overheat_screen(module)) {
        goto screen_update_done;
    }

    if (module->is_firmware_update || sleep_active) {
        show_sleep_work_screen();
        goto screen_update_done;
    }

    if (update_startup_screen()) goto screen_update_done;
    if (get_current_screen() == SCR_STARTUP) screen_show(SCR_STATS);

    if (update_connection_screen(module)) {
        goto screen_update_done;
    }

    // Carousel

    current_screen_time_ms += SCREEN_UPDATE_MS;

    PowerManagementModule * power_management = &GLOBAL_STATE->POWER_MANAGEMENT_MODULE;

    char *pool_url = module->is_using_fallback ? module->fallback_pool_url : module->pool_url;
    if (strcmp(lv_label_get_text(urls_mining_url_label), pool_url) != 0) {
        lv_label_set_text(urls_mining_url_label, pool_url);
    }

    if (strcmp(lv_label_get_text(urls_ip_addr_label), module->ip_addr_str) != 0) {
        lv_label_set_text(urls_ip_addr_label, module->ip_addr_str);
    }

    update_work_mode_screen_labels();

    if (current_hashrate != module->current_hashrate) {
        lv_label_set_text_fmt(stats_hashrate_label, "Gh/s: %.2f", module->current_hashrate);
    }

    if (current_power != power_management->power || current_hashrate != module->current_hashrate) {
        if (power_management->power > 0 && module->current_hashrate > 0) {
            float efficiency = power_management->power / (module->current_hashrate / 1000.0);
            lv_label_set_text_fmt(stats_efficiency_label, "J/Th: %.2f", efficiency);
        }
        current_power = power_management->power;
    }
    current_hashrate = module->current_hashrate;

    if (current_difficulty != module->best_session_nonce_diff) {
        if (module->block_found) {
            lv_obj_set_width(stats_difficulty_label, LV_HOR_RES);
            lv_label_set_long_mode(stats_difficulty_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
            lv_label_set_text_fmt(stats_difficulty_label, "Best: %s   !!! BLOCK FOUND !!!", module->best_session_diff_string);
        } else {
            lv_label_set_text_fmt(stats_difficulty_label, "Best: %s/%s", module->best_session_diff_string, module->best_diff_string);
        }
        current_difficulty = module->best_session_nonce_diff;
    }

    if (current_chip_temp != power_management->chip_temp_avg) {
        if (power_management->chip_temp_avg > 0) {
            lv_label_set_text_fmt(stats_temp_label, "Temp: %.1f°C", power_management->chip_temp_avg);    
        }
        current_chip_temp = power_management->chip_temp_avg;
    }

    if (current_block_height != GLOBAL_STATE->block_height) {
        lv_label_set_text_fmt(mining_block_height_label, "Block: %d", GLOBAL_STATE->block_height);
        current_block_height = GLOBAL_STATE->block_height;
    }
    
    if (strcmp(&lv_label_get_text(mining_network_difficulty_label)[9], GLOBAL_STATE->network_diff_string) != 0) {
        lv_label_set_text_fmt(mining_network_difficulty_label, "Difficulty: %s", GLOBAL_STATE->network_diff_string);
    }

    if (GLOBAL_STATE->scriptsig != NULL && strcmp(lv_label_get_text(mining_scriptsig_label), GLOBAL_STATE->scriptsig) != 0) {
        lv_label_set_text(mining_scriptsig_label, GLOBAL_STATE->scriptsig);
    }

    update_wifi_rssi_labels(module);
    update_share_notification(module);

    if (module->block_found) {
        if (get_current_screen() != SCR_STATS) {
            screen_show(SCR_STATS);
        }

        lv_display_trigger_activity(NULL);
        goto screen_update_done;
    }

    if (current_screen_time_ms <= current_screen_delay_ms) {
        goto screen_update_done;
    }

    screen_next();

screen_update_done:
    if (!screen_is_upgrade_active()) {
        display_retry_refresh();
    }
    return;
}

void screen_button_press() 
{
    if (screen_is_upgrade_active()) {
        return;
    }

    if(GLOBAL_STATE->SELF_TEST_MODULE.is_active){
        GLOBAL_STATE->SELF_TEST_MODULE.is_breaked = true;
    }
    SystemModule *module = &GLOBAL_STATE->SYSTEM_MODULE;
    if (SYSTEM_identify_active(module)) {
        SYSTEM_set_identify(module, false);
        return;
    }
    if (is_screen_sleep_active()) {
        return;
    } else {
        screen_next();
    }
}

screen_boot_mode_t screen_select_boot_mode(void *pvParameters)
{
    bool selection_confirmed = false;
    GlobalState *state = (GlobalState *)pvParameters;

    if (state == NULL || !state->SYSTEM_MODULE.is_screen_active) {
        ESP_LOGW(TAG, "Boot mode selection unavailable without an active screen");
        return SCREEN_BOOT_MODE_CANCEL;
    }
    GLOBAL_STATE = state;

    boot_mode_confirm_semaphore = xSemaphoreCreateBinary();
    if (boot_mode_confirm_semaphore == NULL) {
        ESP_LOGE(TAG, "Failed to allocate boot mode selection semaphore");
        return SCREEN_BOOT_MODE_CANCEL;
    }

    if (!lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        ESP_LOGE(TAG, "Failed to lock LVGL for boot mode selection");
        vSemaphoreDelete(boot_mode_confirm_semaphore);
        boot_mode_confirm_semaphore = NULL;
        return SCREEN_BOOT_MODE_CANCEL;
    }

    boot_mode_previous_screen = lv_screen_active();
    boot_mode_screen = create_scr_boot_mode();
    if (boot_mode_screen == NULL) {
        lvgl_port_unlock();
        vSemaphoreDelete(boot_mode_confirm_semaphore);
        boot_mode_confirm_semaphore = NULL;
        return SCREEN_BOOT_MODE_CANCEL;
    }

    boot_mode_current = SCREEN_BOOT_MODE_CANCEL;
    boot_mode_result = SCREEN_BOOT_MODE_CANCEL;
    boot_mode_deadline_us = esp_timer_get_time() + 5000000LL;
    boot_mode_selection_active = true;
    lv_screen_load(boot_mode_screen);
    boot_mode_update_timer = lv_timer_create(boot_mode_update_cb, 100, NULL);
    if (boot_mode_update_timer == NULL) {
        lv_screen_load(boot_mode_previous_screen);
        lv_obj_delete(boot_mode_screen);
        boot_mode_screen = NULL;
        boot_mode_previous_screen = NULL;
        memset(boot_mode_option_labels, 0, sizeof(boot_mode_option_labels));
        boot_mode_countdown_label = NULL;
        boot_mode_selection_active = false;
        lvgl_port_unlock();
        vSemaphoreDelete(boot_mode_confirm_semaphore);
        boot_mode_confirm_semaphore = NULL;
        ESP_LOGE(TAG, "Failed to create boot mode timer");
        return SCREEN_BOOT_MODE_CANCEL;
    }
    update_boot_mode_screen();
    display_on(true);
    lvgl_port_unlock();

    input_set_callbacks(NULL, NULL);
    input_suppress_current_click();
    ESP_LOGI(TAG, "Boot mode selection started: default=CANCEL timeout=5s");

    while (!input_is_idle()) {
        if (xSemaphoreTake(boot_mode_confirm_semaphore, pdMS_TO_TICKS(20)) == pdTRUE) {
            selection_confirmed = true;
            break;
        }
    }

    if (!selection_confirmed) {
        input_set_callbacks(screen_boot_mode_button_press, NULL);
        xSemaphoreTake(boot_mode_confirm_semaphore, portMAX_DELAY);
    }

    input_set_callbacks(NULL, NULL);
    if (lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        if (boot_mode_update_timer != NULL) {
            lv_timer_delete(boot_mode_update_timer);
            boot_mode_update_timer = NULL;
        }
        if (boot_mode_previous_screen != NULL && lv_obj_is_valid(boot_mode_previous_screen)) {
            lv_screen_load(boot_mode_previous_screen);
        }
        if (boot_mode_screen != NULL && lv_obj_is_valid(boot_mode_screen)) {
            lv_obj_delete(boot_mode_screen);
        }
        boot_mode_screen = NULL;
        boot_mode_previous_screen = NULL;
        memset(boot_mode_option_labels, 0, sizeof(boot_mode_option_labels));
        boot_mode_countdown_label = NULL;
        lvgl_port_unlock();
    } else {
        ESP_LOGE(TAG, "Failed to lock LVGL for boot mode cleanup");
    }
    vSemaphoreDelete(boot_mode_confirm_semaphore);
    boot_mode_confirm_semaphore = NULL;
    return boot_mode_result;
}

static void uptime_update_cb(lv_timer_t * timer)
{
    if (screen_is_upgrade_active()) {
        return;
    }

    if (wifi_uptime_label) {
        char uptime[50];
        uint32_t uptime_seconds = (esp_timer_get_time() - GLOBAL_STATE->SYSTEM_MODULE.start_time) / 1000000;

        uint32_t days = uptime_seconds / (24 * 3600);
        uptime_seconds %= (24 * 3600);
        uint32_t hours = uptime_seconds / 3600;
        uptime_seconds %= 3600;
        uint32_t minutes = uptime_seconds / 60;
        uptime_seconds %= 60;

        if (days > 0) {
            snprintf(uptime, sizeof(uptime), "Uptime: %ldd %ldh %ldm %lds", days, hours, minutes, uptime_seconds);
        } else if (hours > 0) {
            snprintf(uptime, sizeof(uptime), "Uptime: %ldh %ldm %lds", hours, minutes, uptime_seconds);
        } else if (minutes > 0) {
            snprintf(uptime, sizeof(uptime), "Uptime: %ldm %lds", minutes, uptime_seconds);
        } else {
            snprintf(uptime, sizeof(uptime), "Uptime: %lds", uptime_seconds);
        }

        if (strcmp(lv_label_get_text(wifi_uptime_label), uptime) != 0) {
            lv_label_set_text(wifi_uptime_label, uptime);
        }
    }
}

esp_err_t screen_start(void * pvParameters)
{
    screen_upgrade_deinit = false;

    if (lvgl_port_lock(0)) {
        // screen_chars = lv_display_get_horizontal_resolution(NULL) / 6;
        screen_lines = lv_display_get_vertical_resolution(NULL) / 8;

        GLOBAL_STATE = (GlobalState *) pvParameters;
        SystemModule * SYSTEM_MODULE = &GLOBAL_STATE->SYSTEM_MODULE;
        current_rssi_value = 0;
        self_test_finished = false;

        if (SYSTEM_MODULE->is_screen_active) {

            screens[SCR_SELF_TEST] = create_scr_self_test();
            screens[SCR_OVERHEAT] = create_scr_overheat();
            screens[SCR_ASIC_STATUS] = create_scr_asic_status();
            screens[SCR_STARTUP] = create_scr_startup();
            screens[SCR_WELCOME] = create_scr_welcome(SYSTEM_MODULE->ap_ssid);
            screens[SCR_CONNECTION] = create_scr_connection(SYSTEM_MODULE->ssid,
                                                            SYSTEM_MODULE->wifi_status,
                                                            SYSTEM_MODULE->ap_ssid);
            const char *board_version = GLOBAL_STATE->DEVICE_CONFIG.board_version;
            if (board_version && strcmp(board_version, "601a") == 0 && device_config_is_hw_version_v5()) {
                board_version = "602a";
            }
            screens[SCR_BITAXE_LOGO] = create_scr_bitaxe_logo(GLOBAL_STATE->DEVICE_CONFIG.family.name, board_version);
            screens[SCR_OSMU_LOGO] = create_scr_osmu_logo();
            screens[SCR_URLS] = create_scr_urls();
            screens[SCR_STATS] = create_scr_stats();
            screens[SCR_MINING] = create_scr_mining();
            screens[SCR_WIFI] = create_scr_wifi();
            screens[SCR_WORK_MODE] = create_scr_work_mode();

            scr_create_overlay();

            screen_update_timer = lv_timer_create(screen_update_cb, SCREEN_UPDATE_MS, NULL);

            // Create uptime update timer (runs every 1 second)
            uptime_update_timer = lv_timer_create(uptime_update_cb, 1000, NULL);


            screen_t initial_screen = GLOBAL_STATE->SELF_TEST_MODULE.is_active
                                          ? SCR_SELF_TEST
                                          : SCR_CONNECTION;
            lv_screen_load(screens[initial_screen]);
            current_screen_time_ms = 0;
            current_screen_delay_ms = delays_ms[initial_screen];
            portENTER_CRITICAL(&display_text_mux);
            display_text_state.ready = screen_update_timer != NULL;
            portEXIT_CRITICAL(&display_text_mux);
        }
        lvgl_port_unlock();
    }


    return ESP_OK;
}

esp_err_t screen_deinit_for_upgrade(void)
{
    ESP_LOGI(TAG, "Deinit screen objects for upgrade");
    screen_upgrade_deinit = true;

    portENTER_CRITICAL(&display_text_mux);
    memset(&display_text_state, 0, sizeof(display_text_state));
    portEXIT_CRITICAL(&display_text_mux);

    if (!lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        ESP_LOGW(TAG, "Failed to lock LVGL for screen deinit");
        return ESP_FAIL;
    }

    if (screen_update_timer) {
        lv_timer_delete(screen_update_timer);
        screen_update_timer = NULL;
    }
    if (uptime_update_timer) {
        lv_timer_delete(uptime_update_timer);
        uptime_update_timer = NULL;
    }

    if (display_text_overlay) {
        lv_obj_delete(display_text_overlay);
        display_text_overlay = NULL;
        display_text_label = NULL;
    }


    for (int i = 0; i < MAX_SCREENS; ++i) {
        if (screens[i] && lv_obj_is_valid(screens[i])) {
            lv_obj_delete(screens[i]);
        }
        screens[i] = NULL;
    }

    self_test_message_label = NULL;
    self_test_result_label = NULL;
    self_test_finished_label = NULL;
    self_test_title_label = NULL;
    overheat_ip_addr_label = NULL;
    asic_status_label = NULL;
    startup_ip_label = NULL;
    startup_title_label = NULL;
    startup_value_label = NULL;
    startup_message_label = NULL;
    mining_block_height_label = NULL;
    mining_network_difficulty_label = NULL;
    mining_scriptsig_label = NULL;
    connection_wifi_ssid_label = NULL;
    connection_wifi_status_label = NULL;
    urls_ip_addr_label = NULL;
    urls_mining_url_label = NULL;
    stats_hashrate_label = NULL;
    stats_efficiency_label = NULL;
    stats_difficulty_label = NULL;
    stats_temp_label = NULL;
    wifi_rssi_value_label = NULL;
    wifi_signal_strength_label = NULL;
    wifi_uptime_label = NULL;
    work_mode_model_label = NULL;
    work_mode_status_label = NULL;
    work_mode_server_label = NULL;
    work_mode_service_label = NULL;
    notification_label = NULL;
    identify_image = NULL;
    aging_result_label = NULL;

    runtime_error_snapshot_deinit(&screen_runtime_error_snapshot);

    lvgl_port_unlock();
    return ESP_OK;
}
