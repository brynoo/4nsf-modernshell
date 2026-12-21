/*
 * ms_esp32_pan_live - ESP32 as ModernShell's internet modem over Bluetooth PAN.
 *
 *   iPhone hotspot --WLAN--> ESP32 (192.168.100.1) <--Bluetooth PAN, TCP 8097--> Garmin
 *
 * Bluetooth part: from Espressif's bt_pan_nap example via ms_esp32_pan_nap. The line format is
 * docs/architecture.md, messages in proto.c, WLAN / HTTPS / server in net.c. Build and flash: README.md.
 *
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_bt_device.h"
#include "esp_pan_api.h"
#include "bt_app_core_utils.h"
#include "pan_netif.h"
#include "net.h"

#define PAN_NAP_TAG             "PAN"
#define PAN_NAP_SUBNET_BASE     "192.168.100"
#define PAN_NAP_HOST_OCTET      1

static esp_pan_mac_addr_t s_pan_mac;
static volatile bool s_pan_peer_connected;
static volatile bool s_pan_ready;

static void build_ipv4(char *buf, size_t len, int host_octet)
{
    snprintf(buf, len, "%s.%d", PAN_NAP_SUBNET_BASE, host_octet);
}

static bool is_bonded_peer(const uint8_t *remote_bda)
{
    int count = esp_bt_gap_get_bond_device_num();
    if (count <= 0) return false;

    esp_bd_addr_t *bonds = calloc((size_t)count, sizeof(*bonds));
    if (bonds == NULL) {
        ESP_LOGE(PAN_NAP_TAG, "Could not allocate bond-list buffer");
        return false;
    }
    int listed = count;
    esp_err_t err = esp_bt_gap_get_bond_device_list(&listed, bonds);
    bool found = false;
    if (err == ESP_OK) {
        for (int i = 0; i < listed; i++) {
            if (memcmp(bonds[i], remote_bda, ESP_BD_ADDR_LEN) == 0) {
                found = true;
                break;
            }
        }
    } else {
        ESP_LOGE(PAN_NAP_TAG, "Could not read bonded-device list: %s", esp_err_to_name(err));
    }
    free(bonds);
    return found;
}

static void setup_pan_netif(void)
{
    pan_netif_cfg_t cfg = {0};
    char ip[16];
    char mask[16];
    char gw[16];

    build_ipv4(ip, sizeof(ip), PAN_NAP_HOST_OCTET);
    snprintf(mask, sizeof(mask), "255.255.255.0");
    strncpy(gw, ip, sizeof(gw) - 1);

    cfg.mac = s_pan_mac;
    strncpy(cfg.ip_str, ip, sizeof(cfg.ip_str) - 1);
    strncpy(cfg.netmask_str, mask, sizeof(cfg.netmask_str) - 1);
    strncpy(cfg.gw_str, gw, sizeof(cfg.gw_str) - 1);

    ESP_ERROR_CHECK(pan_netif_init(&cfg));
}

static void esp_hdl_pan_cb_evt(uint16_t event, void *p_param)
{
    esp_pan_cb_param_t *param = (esp_pan_cb_param_t *)p_param;

    switch (event) {
    case ESP_PAN_INIT_EVT:
        if (param->init.status == ESP_PAN_SUCCESS) {
            ESP_LOGI(PAN_NAP_TAG, "PAN NAP ready");
            s_pan_ready = true;                    /* app_main switches the scanning on */
        } else {
            ESP_LOGE(PAN_NAP_TAG, "PAN init failed, status=%d", param->init.status);
        }
        break;

    case ESP_PAN_SET_ROLE_EVT:
        ESP_LOGI(PAN_NAP_TAG, "NAP role registered: 0x%02x", param->set_role.role);
        break;

    case ESP_PAN_OPEN_EVT:
        if (param->open.status == ESP_PAN_SUCCESS) {
            if (!is_bonded_peer(param->open.remote_bda)) {
                ESP_LOGW(PAN_NAP_TAG, "Rejected PAN connection from an unbonded peer");
                ESP_ERROR_CHECK(esp_pan_disconnect(param->open.handle));
                break;
            }
            ESP_LOGI(PAN_NAP_TAG, "Bonded PAN peer connected, handle=%u", param->open.handle);
            s_pan_peer_connected = true;
            /* After 5 quiet seconds the stack lets the link sleep (sniff: a packet every half second instead of every
             * 25 ms) and wakes it up for data. The music of the phone comes over the same radio of the Garmin, so this
             * leaves it more air time. That it cures the wobbling sound is a guess: sleep=0 on the console is the old way */
            esp_bt_gap_set_sniff_allowed(param->open.remote_bda, net_link_sleep());
            pan_netif_on_connected(param->open.handle, param->open.remote_bda);
        } else {
            ESP_LOGE(PAN_NAP_TAG, "PANU connect failed, status=%d", param->open.status);
        }
        break;

    case ESP_PAN_CLOSE_EVT:
        ESP_LOGW(PAN_NAP_TAG, "PAN peer disconnected, handle=%u", param->close.handle);
        pan_netif_on_disconnected(param->close.handle);
        s_pan_peer_connected = false;
        break;

    case ESP_PAN_CONG_EVT:
        /* Wi-Fi uplink is much faster than Classic BT; pause TX while BNEP is congested. */
        pan_netif_on_cong(param->cong.handle, param->cong.cong);
        break;

    default:
        break;
    }
}

static void esp_pan_cb(esp_pan_cb_event_t event, esp_pan_cb_param_t *param)
{
    switch (event) {
    case ESP_PAN_DATA_IND_EVT:
        /* Feed RX to lwIP in callback to avoid an extra app_core deep-copy.
         * esp_netif_receive is non-blocking by default (queues to tcpip thread). */
        pan_netif_input(param->data_ind.handle, param->data_ind.dst, param->data_ind.src,
                        param->data_ind.protocol, param->data_ind.data, param->data_ind.len);
        break;
    case ESP_PAN_INIT_EVT:
    case ESP_PAN_SET_ROLE_EVT:
    case ESP_PAN_OPEN_EVT:
    case ESP_PAN_CLOSE_EVT:
    case ESP_PAN_CONG_EVT:
        bt_app_work_dispatch(esp_hdl_pan_cb_evt, event, param, sizeof(esp_pan_cb_param_t), NULL, NULL);
        break;
    default:
        break;
    }
}

static void esp_hdl_bt_gap_cb_evt(uint16_t event, void *p_param)
{
    esp_bt_gap_cb_param_t *param = (esp_bt_gap_cb_param_t *)p_param;

    switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        ESP_LOGI(PAN_NAP_TAG, "Bluetooth authentication result=%d", param->auth_cmpl.stat);
        break;

    case ESP_BT_GAP_CFM_REQ_EVT:
        {
            bool first = esp_bt_gap_get_bond_device_num() <= 0;       /* later ones are refused */
            printf("Kopplung: Code %06lu %s\n", (unsigned long)param->cfm_req.num_val, first ? "angenommen" : "abgelehnt");
            ESP_ERROR_CHECK(esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, first));
        }
        break;

    case ESP_BT_GAP_PIN_REQ_EVT:
        ESP_LOGW(PAN_NAP_TAG, "Rejected unexpected legacy PIN pairing request");
        {
            esp_bt_pin_code_t empty_pin = {0};
            ESP_ERROR_CHECK(esp_bt_gap_pin_reply(param->pin_req.bda, false, 0, empty_pin));
        }
        break;

    default:
        break;
    }
}

static void esp_bt_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
    case ESP_BT_GAP_CFM_REQ_EVT:
    case ESP_BT_GAP_PIN_REQ_EVT:
        bt_app_work_dispatch(esp_hdl_bt_gap_cb_evt, event, param, sizeof(esp_bt_gap_cb_param_t), NULL, NULL);
        break;
    default:
        break;
    }
}

/* Listening for others costs air time. Once a second: while the Garmin talks to us nobody else wants anything. When its
 * data stops - net.c notices after a minute at the latest - it can call again, whatever the stack says about the old link. */
static void scan_tick(void)
{
    static int was = -1;
    int open = !(s_pan_peer_connected && net_garmin_up());
    if (!s_pan_ready || open == was) return;
    if (esp_bt_gap_set_scan_mode(open ? ESP_BT_CONNECTABLE : ESP_BT_NON_CONNECTABLE, open ? ESP_BT_GENERAL_DISCOVERABLE : ESP_BT_NON_DISCOVERABLE) != ESP_OK) return;
    was = open;
    ESP_LOGI(PAN_NAP_TAG, "%s", open ? "waiting for the Garmin" : "connected: not listening for others");
}

void app_main(void)
{
    esp_log_level_set("*", ESP_LOG_WARN);
    esp_log_level_set(PAN_NAP_TAG, ESP_LOG_INFO);
    esp_log_level_set("MS", ESP_LOG_INFO);
    esp_log_level_set("PAN_NETIF", ESP_LOG_INFO);        /* address requests of the Garmin, the first frames of a link */

    esp_err_t err = nvs_flash_init();
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    pan_netif_set_uplink(NULL);

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));

    esp_bluedroid_config_t bluedroid_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bluedroid_cfg));
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    int bond_count = esp_bt_gap_get_bond_device_num();
    ESP_LOGI(PAN_NAP_TAG, "Gekoppelte Geraete: %d", bond_count);

    bt_app_task_start_up();

    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_IO;
    ESP_ERROR_CHECK(esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(uint8_t)));

    ESP_ERROR_CHECK(esp_bt_gap_register_callback(esp_bt_gap_cb));
    ESP_ERROR_CHECK(esp_pan_register_callback(esp_pan_cb));
    ESP_ERROR_CHECK(esp_bt_gap_set_device_name("MS-ESP32"));

    /* BNEP uses the local BD_ADDR as the Ethernet MAC. */
    memcpy(s_pan_mac, esp_bt_dev_get_address(), ESP_PAN_MAC_ADDR_LEN);
    setup_pan_netif();

    esp_pan_cfg_t pan_cfg = ESP_PAN_DEFAULT_CONFIG();
    pan_cfg.role = ESP_PAN_ROLE_NAP;
    pan_cfg.nap_sec = ESP_PAN_SEC_AUTHENTICATE | ESP_PAN_SEC_ENCRYPT;
    ESP_ERROR_CHECK(esp_pan_init(&pan_cfg));

    net_start();
    for (unsigned n = 0;; n++) {
        net_led(s_pan_peer_connected);
        if (n % 25 == 0) scan_tick();
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}
