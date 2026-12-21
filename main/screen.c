#include <stdio.h>
#include <string.h>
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
#include "factory/final_test_service.h"

typedef enum {
    SCR_SELF_TEST,
    SCR_OVERHEAT,
    SCR_ASIC_STATUS,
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
extern const lv_img_dsc_t pass_text;
extern const lv_img_dsc_t fail_text;

static lv_obj_t * screens[MAX_SCREENS];
static int delays_ms[MAX_SCREENS] = {0, 0, 0, 0, 1000, 3000, 3000, 10000, 10000, 10000, 10000, 10000};

static int current_screen_time_ms;
static int current_screen_delay_ms;

// static int screen_chars;
static int screen_lines;

static GlobalState * GLOBAL_STATE;
static const char *TAG = "screen";

static lv_obj_t *self_test_message_label;
static lv_obj_t *self_test_result_label;
static lv_obj_t *self_test_finished_label;

static lv_obj_t *overheat_ip_addr_label;

static lv_obj_t *asic_status_label;

static lv_obj_t *mining_block_height_label;
static lv_obj_t *mining_network_difficulty_label;
static lv_obj_t *mining_scriptsig_label;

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
static int last_logged_sleep_state = -1;
static int last_logged_sleep_page_state = -1;
static char cached_work_mode_model[64] = {0};
static bool cached_work_mode_model_ready = false;
static lv_timer_t *screen_update_timer = NULL;
static lv_timer_t *uptime_update_timer = NULL;
static bool screen_upgrade_deinit = false;
static runtime_error_snapshot_t screen_runtime_error_snapshot = {0};

static screen_t get_current_screen(void);
static bool screen_show(screen_t screen);
static void update_work_mode_screen_labels(void);
static bool screen_is_upgrade_active(void);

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

static void set_identify_overlay(bool visible, const lv_image_dsc_t *image)
{
    if (screen_is_upgrade_active() || !identify_image || !notification_label) {
        return;
    }

    if (image) {
        lv_img_set_src(identify_image, image);
    }

    lv_obj_set_flag(identify_image, LV_OBJ_FLAG_HIDDEN, !visible);
    lv_obj_set_style_bg_opa(lv_layer_top(), visible ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_bg_color(lv_layer_top(), visible ? lv_color_black() : lv_color_white(), LV_STATE_DEFAULT);
    lv_obj_set_style_text_color(notification_label, visible ? lv_color_white() : lv_color_black(), LV_PART_MAIN);
}

static void update_final_test_identify_overlay(SelfTestModule *self_test, SystemModule *module)
{
    if (module->identify_mode_time_ms > 0) {
        module->identify_mode_time_ms -= SCREEN_UPDATE_MS;
        if (module->identify_mode_time_ms > 0) {
            set_identify_overlay(true, &identify_text);
            return;
        }
    }

    if (self_test_finished) {
        if (self_test->is_success && self_test->is_confirm) {
            set_identify_overlay(true, &pass_text);
        } else if (!self_test->is_success) {
            set_identify_overlay(true, &fail_text);
        } else {
            set_identify_overlay(false, NULL);
        }
    } else {
        set_identify_overlay(false, NULL);
    }
}

static void update_final_test_labels(SelfTestUiModule *self_test_ui)
{
    if (!self_test_message_label || !self_test_result_label || !self_test_finished_label) {
        return;
    }

    lv_label_set_text(self_test_message_label, self_test_ui->message);
    lv_label_set_text(self_test_result_label, self_test_ui->result);
    lv_label_set_text(self_test_finished_label, self_test_ui->finished);
}

static void handle_finished_final_test(SelfTestModule *self_test, SystemModule *module)
{
    self_test_finished = true;

    if (module->identify_mode_time_ms <= 0) {
        if (self_test->is_success && self_test->is_confirm) {
            set_identify_overlay(true, &pass_text);
        } else if (!self_test->is_success) {
            set_identify_overlay(true, &fail_text);
        } else {
            set_identify_overlay(false, NULL);
        }
    } else {
        set_identify_overlay(true, &identify_text);
    }
}

static void update_failed_final_test_blink(SelfTestModule *self_test, SystemModule *module)
{
    if (!self_test->is_all_finished || !self_test_finished || self_test->is_success || module->identify_mode_time_ms > 0) {
        return;
    }

    if (lv_obj_has_flag(identify_image, LV_OBJ_FLAG_HIDDEN)) {
        set_identify_overlay(true, &fail_text);
    } else {
        set_identify_overlay(false, NULL);
    }
}

static void update_pt_self_test_screen(SelfTestModule *self_test, SelfTestUiModule *self_test_ui)
{
    if (!self_test_message_label || !self_test_result_label || !self_test_finished_label) {
        return;
    }

    lv_label_set_text(self_test_message_label, self_test_ui->message);

    if (self_test->is_finished && !self_test_finished) {
        self_test_finished = true;
        lv_label_set_text(self_test_result_label, self_test_ui->result);
        lv_label_set_text(self_test_finished_label, self_test_ui->finished);
    }

    screen_show(SCR_SELF_TEST);
}

static void update_final_self_test_screen(SelfTestModule *self_test, SelfTestUiModule *self_test_ui, SystemModule *module)
{
    final_test_service_tick(GLOBAL_STATE, MAX_SELF_TEST_MESSAGE_LENGTH);

    if (module->identify_mode_time_ms > 0) {
        update_final_test_identify_overlay(self_test, module);
    } else if (self_test->is_all_finished && !self_test_finished) {
        handle_finished_final_test(self_test, module);
    } else if (self_test->is_all_finished && self_test_finished && !self_test->is_success) {
        update_failed_final_test_blink(self_test, module);
    } else {
        update_final_test_identify_overlay(self_test, module);
    }

    if (!self_test_finished) {
        update_final_test_labels(self_test_ui);
    }

    screen_show(SCR_SELF_TEST);
}

static void update_normal_identify_overlay(SystemModule *module)
{
    if (module->identify_mode_time_ms > 0) {
        module->identify_mode_time_ms -= SCREEN_UPDATE_MS;
    }

    set_identify_overlay(module->identify_mode_time_ms > 0, module->identify_mode_time_ms > 0 ? &identify_text : NULL);
}

static void show_sleep_work_screen(void)
{
    update_work_mode_screen_labels();
    bool switched = screen_show(SCR_WORK_MODE);
    if (last_logged_sleep_page_state != 1) {
        last_logged_sleep_page_state = 1;
        ESP_LOGI(TAG,
                 "sleep branch show work page switched=%d current_screen=%d",
                 switched ? 1 : 0,
                 (int)get_current_screen());
    }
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
    bool is_wifi_status_changed;

    is_wifi_status_changed = strcmp(module->wifi_status, lv_label_get_text(connection_wifi_status_label)) != 0;
    if (is_wifi_status_changed) {
        lv_label_set_text(connection_wifi_status_label, module->wifi_status);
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

    lv_obj_t *label1 = lv_label_create(scr);
    if (GLOBAL_STATE->SELF_TEST_MODULE.is_pt) {
        lv_label_set_text(label1, "BITAXE SELF-TEST");
    }else{
        lv_label_set_text(label1, "BITAXE FINAL-TEST");
    }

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

static lv_obj_t * create_scr_connection(const char * ssid, const char * ap_ssid) {
    lv_obj_t * text_cont;
    lv_obj_t * scr = create_screen_with_qr(ap_ssid, 4, &text_cont);

    lv_obj_t *label1 = lv_label_create(text_cont);
    lv_obj_set_width(label1, lv_pct(100));
    lv_label_set_long_mode(label1, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text_fmt(label1, "Wi-Fi: %s", ssid ? ssid : "Not connected");

    connection_wifi_status_label = lv_label_create(text_cont);
    lv_obj_set_width(connection_wifi_status_label, lv_pct(100));
    lv_label_set_long_mode(connection_wifi_status_label, LV_LABEL_LONG_SCROLL_CIRCULAR);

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

    if (mode == 1) {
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
        if (!code || code[0] == '\0') {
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

    notification_label = lv_label_create(lv_layer_top());
    lv_label_set_text(notification_label, "");
    lv_obj_align(notification_label, LV_ALIGN_TOP_RIGHT, 0, 0);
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

static void screen_update_cb(lv_timer_t * timer)
{
    if (screen_is_upgrade_active()) {
        return;
    }

    int32_t display_timeout_config = nvs_config_get_i32(NVS_CONFIG_DISPLAY_TIMEOUT);

    if (0 > display_timeout_config) {
        // display always on
        display_on(true);
    } else if (0 == display_timeout_config) {
        // display off
        display_on(false);
    } else {
        // display timeout
        const uint32_t display_timeout = display_timeout_config * 60 * 1000;

        if ((lv_display_get_inactive_time(NULL) > display_timeout) && (SCR_CAROUSEL_START <= get_current_screen()) &&
             lv_obj_has_flag(identify_image, LV_OBJ_FLAG_HIDDEN)) {
            display_on(false);
        } else {
            display_on(true);
        }
    }

    if (GLOBAL_STATE->SELF_TEST_MODULE.is_active) {
        if (GLOBAL_STATE->SELF_TEST_MODULE.is_pt) {
            SelfTestModule * self_test = &GLOBAL_STATE->SELF_TEST_MODULE;
            SelfTestUiModule * self_test_ui = &GLOBAL_STATE->SELF_TEST_UI_MODULE;
            update_pt_self_test_screen(self_test, self_test_ui);
        } else {
            SelfTestModule * self_test = &GLOBAL_STATE->SELF_TEST_MODULE;
            SelfTestUiModule * self_test_ui = &GLOBAL_STATE->SELF_TEST_UI_MODULE;
            SystemModule * module = &GLOBAL_STATE->SYSTEM_MODULE;
            update_final_self_test_screen(self_test, self_test_ui, module);
        }
        return;
    }

    SystemModule * module = &GLOBAL_STATE->SYSTEM_MODULE;
    bool sleep_active = is_screen_sleep_active();
    if (last_logged_sleep_state != (sleep_active ? 1 : 0)) {
        last_logged_sleep_state = sleep_active ? 1 : 0;
        ESP_LOGI(TAG,
                 "sleep_mode_active observed=%d current_screen=%d wifi_status=%s",
                 sleep_active ? 1 : 0,
                 (int)get_current_screen(),
                 module->wifi_status);
    }

    update_normal_identify_overlay(module);

    if (module->asic_status) {
        lv_label_set_text(asic_status_label, module->asic_status);

        screen_show(SCR_ASIC_STATUS);
        return;
    }

    if (update_overheat_screen(module)) {
        return;
    }

    if (module->is_firmware_update || sleep_active) {
        show_sleep_work_screen();
        return;
    }
    last_logged_sleep_page_state = 0;

    if (update_connection_screen(module)) {
        return;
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
        return;
    }

    if (current_screen_time_ms <= current_screen_delay_ms) {
        return;
    }

    screen_next();
}

void screen_button_press() 
{
    if (screen_is_upgrade_active()) {
        return;
    }

    if(GLOBAL_STATE->SELF_TEST_MODULE.is_active){
        GLOBAL_STATE->SELF_TEST_MODULE.is_breaked = true;
    }
    if (GLOBAL_STATE->SYSTEM_MODULE.identify_mode_time_ms > 0) {
        GLOBAL_STATE->SYSTEM_MODULE.identify_mode_time_ms = SCREEN_UPDATE_MS;
        return;
    }
    if (is_screen_sleep_active()) {
        return;
    } else {
        screen_next();
    }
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
        final_test_service_init(GLOBAL_STATE);
        self_test_finished = false;

        if (GLOBAL_STATE->SELF_TEST_MODULE.is_active) {
            if (!GLOBAL_STATE->SELF_TEST_MODULE.is_pt) {
                final_test_service_prepare_session(GLOBAL_STATE,
                                                   SYSTEM_MODULE->is_screen_active,
                                                   MAX_SELF_TEST_MESSAGE_LENGTH);
            }
        }

        if (SYSTEM_MODULE->is_screen_active) {

            screens[SCR_SELF_TEST] = create_scr_self_test();
            screens[SCR_OVERHEAT] = create_scr_overheat();
            screens[SCR_ASIC_STATUS] = create_scr_asic_status();
            screens[SCR_WELCOME] = create_scr_welcome(SYSTEM_MODULE->ap_ssid);
            screens[SCR_CONNECTION] = create_scr_connection(SYSTEM_MODULE->ssid, SYSTEM_MODULE->ap_ssid);
            screens[SCR_BITAXE_LOGO] = create_scr_bitaxe_logo(GLOBAL_STATE->DEVICE_CONFIG.family.name, GLOBAL_STATE->DEVICE_CONFIG.board_version);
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
        }
        lvgl_port_unlock();
    }

    return ESP_OK;
}

esp_err_t screen_deinit_for_upgrade(void)
{
    ESP_LOGI(TAG, "Deinit screen objects for upgrade");
    screen_upgrade_deinit = true;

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

    for (int i = 0; i < MAX_SCREENS; ++i) {
        if (screens[i] && lv_obj_is_valid(screens[i])) {
            lv_obj_delete(screens[i]);
        }
        screens[i] = NULL;
    }

    self_test_message_label = NULL;
    self_test_result_label = NULL;
    self_test_finished_label = NULL;
    overheat_ip_addr_label = NULL;
    asic_status_label = NULL;
    mining_block_height_label = NULL;
    mining_network_difficulty_label = NULL;
    mining_scriptsig_label = NULL;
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

    runtime_error_snapshot_deinit(&screen_runtime_error_snapshot);

    lvgl_port_unlock();
    return ESP_OK;
}
