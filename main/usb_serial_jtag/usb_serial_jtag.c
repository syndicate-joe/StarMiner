/*
 * SPDX-FileCopyrightText: 2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdio.h>
#include "usb_serial_jtag.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/usb_serial_jtag.h"
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_check.h"
#include "self_test/self_test.h"
#include "self_test/factory_protocol.h"
#include "factory/factory_session.h"
#include "nvs_config.h"

#define BUF_SIZE (2048)
#define USB_RX_BUFFER_SIZE (1024)
#define USB_TX_BUFFER_SIZE (256)
#define ECHO_TASK_STACK_SIZE (32 * 1024)

static uint8_t *m_recv_data = NULL;
static uint16_t m_recv_size = 0;
static bool s_recv_discarding = false;
static bool s_usb_serial_jtag_initialized = false;
static bool s_user_bound_at_boot = false;
static StaticSemaphore_t s_io_lock_storage;
static SemaphoreHandle_t s_io_lock;

bool usb_serial_jtag_enabled(void)
{
    factory_test_mode_t mode = factory_session_get_active_mode();
    if (mode == FACTORY_TEST_MODE_PT || mode == FACTORY_TEST_MODE_FT ||
        mode == FACTORY_TEST_MODE_FT2) {
        return true;
    }
    return !s_user_bound_at_boot && !factory_protocol_tests_passed() &&
           nvs_config_get_bool(NVS_CONFIG_FACTORY_SERIAL_ENABLED);
}

bool usb_serial_jtag_running(void)
{
    return __atomic_load_n(&s_usb_serial_jtag_initialized, __ATOMIC_ACQUIRE);
}

/* Keep a damaged frame discarded until an explicit line boundary, even if
 * USB delivery pauses. Otherwise its tail could become a separate command. */
static void usb_serial_jtag_receive(const uint8_t *data, int len)
{
    if (len < 0) {
        m_recv_size = 0;
        m_recv_data[0] = '\0';
        s_recv_discarding = true;
        return;
    }
    if (len == 0) {
        /* Preserve timeout submission for normal commands without a newline. */
        if (!s_recv_discarding && m_recv_size > 0) {
            factory_protocol_handle_json((const char *)m_recv_data);
            m_recv_size = 0;
            m_recv_data[0] = '\0';
        }
        return;
    }
    for (int i = 0; i < len; i++) {
        uint8_t byte = data[i];
        if (byte == '\r' || byte == '\n') {
            if (!s_recv_discarding && m_recv_size > 0) {
                factory_protocol_handle_json((const char *)m_recv_data);
            }
            m_recv_size = 0;
            m_recv_data[0] = '\0';
            s_recv_discarding = false;
            if (!usb_serial_jtag_enabled()) return;
        } else if (!s_recv_discarding) {
            if (m_recv_size >= BUF_SIZE - 1 || byte == '\0') {
                ESP_LOGW("usb_serial_jtag", "Discarding oversized or NUL-containing command until CR/LF");
                m_recv_size = 0;
                m_recv_data[0] = '\0';
                s_recv_discarding = true;
            } else {
                m_recv_data[m_recv_size++] = byte;
                m_recv_data[m_recv_size] = '\0';
            }
        }
    }
}

static void usb_serial_jtag_recv_task(void *arg)
{
    uint8_t *recv_data = (uint8_t *)heap_caps_malloc(256, MALLOC_CAP_SPIRAM);
    bool policy_stopped = recv_data != NULL;
    if (!recv_data) {
        ESP_LOGE("usb_serial_jtag", "no memory for chunk buffer");
    } else {
        memset(recv_data, 0, 256);
        while (usb_serial_jtag_enabled()) {
            int len = usb_serial_jtag_read_bytes(recv_data, 256, 50 / portTICK_PERIOD_MS);
            if (usb_serial_jtag_enabled()) {
                usb_serial_jtag_receive(recv_data, len);
            }
        }
    }
    /* Only the receiver releases its buffers/driver, after the current command
     * (including its final reply) returns. Never delete a task holding locks. */
    xSemaphoreTake(s_io_lock, portMAX_DELAY);
    (void)usb_serial_jtag_wait_tx_done(pdMS_TO_TICKS(100));
    usb_serial_jtag_driver_uninstall();
    free(m_recv_data);
    m_recv_data = NULL;
    m_recv_size = 0;
    s_recv_discarding = false;
    free(recv_data);
    __atomic_store_n(&s_usb_serial_jtag_initialized, false, __ATOMIC_RELEASE);
    xSemaphoreGive(s_io_lock);
    /* A new test may have entered while this receiver was stopping. Its poll
     * can see the old driver running or the I/O lock busy; retry after release.
     * Allocation failures still use the existing periodic retry path. */
    if (policy_stopped) usb_serial_jtag_poll();
    vTaskDeleteWithCaps(NULL);
}

int usb_serial_jtag_send_byte(uint8_t *data, uint16_t d_size)
{
    int len = 0;
    if (data == NULL || d_size == 0 || s_io_lock == NULL ||
        xSemaphoreTake(s_io_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return -1;
    }
    if (usb_serial_jtag_running()) {
        len = usb_serial_jtag_write_bytes((const char *) data, d_size, 100 / portTICK_PERIOD_MS);
    } else {
        len = -1;
    }
    xSemaphoreGive(s_io_lock);
    return len;
}


void usb_serial_jtag_init(void)
{
    /* Called once from app_main before HTTP and power management start. */
    if (s_io_lock == NULL) {
        /* Binding changes during this boot take effect after restart. */
        s_user_bound_at_boot = nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER);
        s_io_lock = xSemaphoreCreateMutexStatic(&s_io_lock_storage);
    }
    usb_serial_jtag_poll();
}

void usb_serial_jtag_poll(void)
{
    if (s_io_lock == NULL || xSemaphoreTake(s_io_lock, 0) != pdTRUE) {
        return;
    }
    if (usb_serial_jtag_running() || !usb_serial_jtag_enabled()) {
        xSemaphoreGive(s_io_lock);
        return;
    }

    // Configure USB SERIAL JTAG
    usb_serial_jtag_driver_config_t usb_serial_jtag_config = {
        .rx_buffer_size = USB_RX_BUFFER_SIZE,
        .tx_buffer_size = USB_TX_BUFFER_SIZE,
    };

    esp_err_t err = usb_serial_jtag_driver_install(&usb_serial_jtag_config);
    if (err != ESP_OK) {
        ESP_LOGE("usb_serial_jtag", "driver install failed: %s", esp_err_to_name(err));
        xSemaphoreGive(s_io_lock);
        return;
    }

    // Configure a temporary buffer for the incoming data
    m_recv_data = (uint8_t *) heap_caps_malloc(BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (m_recv_data == NULL) {
        ESP_LOGE("usb_serial_jtag_init", "no memory for data");
        usb_serial_jtag_driver_uninstall();
        xSemaphoreGive(s_io_lock);
        return;
    }
    m_recv_size = 0;
    m_recv_data[0] = '\0';
    s_recv_discarding = false;

    __atomic_store_n(&s_usb_serial_jtag_initialized, true, __ATOMIC_RELEASE);
    if (xTaskCreateWithCaps(usb_serial_jtag_recv_task, "usb_serial_jtag_recv_task", ECHO_TASK_STACK_SIZE,
                            NULL, 10, NULL, MALLOC_CAP_SPIRAM) != pdPASS) {
        __atomic_store_n(&s_usb_serial_jtag_initialized, false, __ATOMIC_RELEASE);
        free(m_recv_data);
        m_recv_data = NULL;
        usb_serial_jtag_driver_uninstall();
        ESP_LOGE("usb_serial_jtag", "receiver task creation failed");
    }
    xSemaphoreGive(s_io_lock);
}
