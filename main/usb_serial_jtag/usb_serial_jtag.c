/*
 * SPDX-FileCopyrightText: 2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/usb_serial_jtag.h"
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_check.h"
#include "self_test/self_test.h"
#include "self_test/factory_protocol.h"

#define BUF_SIZE (2048)
#define ECHO_TASK_STACK_SIZE (4096)

static uint8_t *m_recv_data = NULL;
static uint16_t m_recv_size = 0;
static bool s_usb_serial_jtag_initialized = false;

static void usb_serial_jtag_recv_task(void *arg)
{
    uint8_t *recv_data = (uint8_t *)heap_caps_malloc(256, MALLOC_CAP_SPIRAM);
    if (!recv_data) {
        ESP_LOGE("usb_serial_jtag", "no memory for chunk buffer");
        vTaskDelete(NULL);
        return;
    }
    memset(recv_data, 0, 256);
    while (m_recv_data) {
        int len = usb_serial_jtag_read_bytes(recv_data, 256, 50 / portTICK_PERIOD_MS);

        if(m_recv_size > BUF_SIZE){
            m_recv_size = 0;
            memset(m_recv_data, 0, BUF_SIZE);
        }
        if (len > 0) {
            memcpy(m_recv_data + m_recv_size, recv_data, len);
            m_recv_size += len;
            if(recv_data[len - 1] == '\r' || recv_data[len - 1] == '\n'){
                factory_protocol_handle_json((const char *)m_recv_data);
                m_recv_size = 0;
                memset(m_recv_data, 0, BUF_SIZE);
            }
            //printf("usb_serial_jtag recv %d bytes, m_recv_size %d %02x\n", len, m_recv_size, recv_data[len - 1]);
        }else if(m_recv_size > 0){
            factory_protocol_handle_json((const char *)m_recv_data);
            m_recv_size = 0;
            memset(m_recv_data, 0, BUF_SIZE);
        }
    }
    free(recv_data);
}

int usb_serial_jtag_send_byte(uint8_t *data, uint16_t d_size)
{
    int len = 0;
    if (data == NULL || d_size == 0 || m_recv_data == NULL) {
        return -1;
    }

    len = usb_serial_jtag_write_bytes((const char *) data, d_size, 100 / portTICK_PERIOD_MS);
    return len;
}


void usb_serial_jtag_init(void)
{
    if (s_usb_serial_jtag_initialized) {
        return;
    }

    // Configure USB SERIAL JTAG
    usb_serial_jtag_driver_config_t usb_serial_jtag_config = {
        .rx_buffer_size = BUF_SIZE,
        .tx_buffer_size = BUF_SIZE,
    };

    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb_serial_jtag_config));
    ESP_LOGI("usb_serial_jtag", "USB_SERIAL_JTAG init done");

    if(m_recv_data){
        uint8_t *p = m_recv_data;
        m_recv_data = NULL;
        vTaskDelay(100 / portTICK_PERIOD_MS);
        free(p);
        p = NULL;
    }

    // Configure a temporary buffer for the incoming data
    m_recv_data = (uint8_t *) heap_caps_malloc(BUF_SIZE, MALLOC_CAP_SPIRAM);
    if (m_recv_data == NULL) {
        ESP_LOGE("usb_serial_jtag_init", "no memory for data");
        return;
    }

    xTaskCreateWithCaps(usb_serial_jtag_recv_task, "usb_serial_jtag_recv_task", ECHO_TASK_STACK_SIZE, NULL, 10, NULL, MALLOC_CAP_SPIRAM);
    s_usb_serial_jtag_initialized = true;
}
