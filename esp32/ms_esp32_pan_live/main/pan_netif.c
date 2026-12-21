/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_types.h"
#include "esp_pan_api.h"
#include "freertos/FreeRTOS.h"
#include "lwip/inet.h"
#include "dhcpserver/dhcpserver.h"

#include "pan_netif.h"

#define PAN_NETIF_TAG           "PAN_NETIF"
#define ETH_HEADER_LEN          14

typedef struct {
    uint16_t handle;
    esp_pan_mac_addr_t peer_mac;
    bool congested;
} pan_link_t;

typedef struct {
    esp_netif_driver_base_t base;
    pan_link_t links[PAN_NETIF_MAX_LINKS];
    uint8_t num_handles;
    esp_pan_mac_addr_t mac;
    portMUX_TYPE lock;
} pan_netif_glue_t;

static esp_netif_t *s_pan_netif = NULL;
static esp_netif_t *s_uplink_netif = NULL;
static pan_netif_glue_t *s_pan_glue = NULL;
static bool s_netif_up = false;
static bool s_dhcps_running = false;
static bool s_forwarding_ready = false;
static pan_netif_diag_t s_diag;

static bool is_dhcp_ipv4(uint16_t protocol, const uint8_t *payload, size_t len)
{
    if (protocol != ESP_PAN_PROTO_IP || payload == NULL || len < 20 ||
        (payload[0] >> 4) != 4 || payload[9] != 17) {
        return false;
    }

    size_t ip_header_len = (size_t)(payload[0] & 0x0f) * 4;
    if (ip_header_len < 20 || len < ip_header_len + 8) {
        return false;
    }

    const uint8_t *udp = payload + ip_header_len;
    uint16_t src_port = ((uint16_t)udp[0] << 8) | udp[1];
    uint16_t dst_port = ((uint16_t)udp[2] << 8) | udp[3];
    return (src_port == 68 && dst_port == 67) || (src_port == 67 && dst_port == 68);
}

static uint8_t pan_diag_dhcp_message_type(const uint8_t *bootp, size_t len)
{
    static const uint8_t cookie[] = {0x63, 0x82, 0x53, 0x63};
    if (bootp == NULL || len < 240 || memcmp(bootp + 236, cookie, sizeof(cookie)) != 0) {
        return 0;
    }

    size_t offset = 240;
    while (offset < len) {
        uint8_t code = bootp[offset++];
        if (code == 0) continue;
        if (code == 255 || offset >= len) break;

        uint8_t option_len = bootp[offset++];
        if (option_len > len - offset) break;
        if (code == 53 && option_len == 1) return bootp[offset];
        offset += option_len;
    }
    return 0;
}

static const char *pan_diag_dhcp_name(uint8_t type)
{
    switch (type) {
    case 1: return "DISCOVER";
    case 2: return "OFFER";
    case 3: return "REQUEST";
    case 4: return "DECLINE";
    case 5: return "ACK";
    case 6: return "NAK";
    case 7: return "RELEASE";
    case 8: return "INFORM";
    default: return "unknown";
    }
}

static void pan_diag_log_frame(const char *direction, uint16_t protocol,
                               const uint8_t *payload, size_t len, const char *result)
{
    if (protocol == ESP_PAN_PROTO_ARP && payload != NULL && len >= 28 &&
        payload[4] == 6 && payload[5] == 4) {
        unsigned opcode = ((unsigned)payload[6] << 8) | payload[7];
        ESP_LOGI(PAN_NETIF_TAG,
                 "%s ARP len=%u op=%u sender=%u.%u.%u.%u target=%u.%u.%u.%u result=%s",
                 direction, (unsigned)len, opcode,
                 (unsigned)payload[14], (unsigned)payload[15],
                 (unsigned)payload[16], (unsigned)payload[17],
                 (unsigned)payload[24], (unsigned)payload[25],
                 (unsigned)payload[26], (unsigned)payload[27], result);
        return;
    }

    if (protocol == ESP_PAN_PROTO_IP && payload != NULL && len >= 20 &&
        (payload[0] >> 4) == 4) {
        size_t ip_header_len = (size_t)(payload[0] & 0x0f) * 4;
        if (ip_header_len < 20 || len < ip_header_len) {
            ESP_LOGI(PAN_NETIF_TAG, "%s malformed IPv4 len=%u result=%s",
                     direction, (unsigned)len, result);
            return;
        }

        if (payload[9] == 17 && len >= ip_header_len + 8) {
            const uint8_t *udp = payload + ip_header_len;
            unsigned src_port = ((unsigned)udp[0] << 8) | udp[1];
            unsigned dst_port = ((unsigned)udp[2] << 8) | udp[3];
            if ((src_port == 68 && dst_port == 67) || (src_port == 67 && dst_port == 68)) {
                const uint8_t *bootp = udp + 8;
                size_t bootp_len = len - ip_header_len - 8;
                uint8_t dhcp_type = pan_diag_dhcp_message_type(bootp, bootp_len);
                ESP_LOGI(PAN_NETIF_TAG,
                         "%s IPv4/UDP DHCP len=%u src=%u.%u.%u.%u:%u dst=%u.%u.%u.%u:%u type=%s(%u) result=%s",
                         direction, (unsigned)len,
                         (unsigned)payload[12], (unsigned)payload[13],
                         (unsigned)payload[14], (unsigned)payload[15], src_port,
                         (unsigned)payload[16], (unsigned)payload[17],
                         (unsigned)payload[18], (unsigned)payload[19], dst_port,
                         pan_diag_dhcp_name(dhcp_type), (unsigned)dhcp_type, result);
                return;
            }
            ESP_LOGI(PAN_NETIF_TAG,
                     "%s IPv4/UDP len=%u src=%u.%u.%u.%u:%u dst=%u.%u.%u.%u:%u result=%s",
                     direction, (unsigned)len,
                     (unsigned)payload[12], (unsigned)payload[13],
                     (unsigned)payload[14], (unsigned)payload[15], src_port,
                     (unsigned)payload[16], (unsigned)payload[17],
                     (unsigned)payload[18], (unsigned)payload[19], dst_port, result);
            return;
        }

        if (payload[9] == 6 && len >= ip_header_len + 4) {
            const uint8_t *tcp = payload + ip_header_len;
            unsigned src_port = ((unsigned)tcp[0] << 8) | tcp[1];
            unsigned dst_port = ((unsigned)tcp[2] << 8) | tcp[3];
            ESP_LOGI(PAN_NETIF_TAG,
                     "%s IPv4/TCP len=%u src=%u.%u.%u.%u:%u dst=%u.%u.%u.%u:%u result=%s",
                     direction, (unsigned)len,
                     (unsigned)payload[12], (unsigned)payload[13],
                     (unsigned)payload[14], (unsigned)payload[15], src_port,
                     (unsigned)payload[16], (unsigned)payload[17],
                     (unsigned)payload[18], (unsigned)payload[19], dst_port, result);
            return;
        }

        ESP_LOGI(PAN_NETIF_TAG,
                 "%s IPv4 len=%u src=%u.%u.%u.%u dst=%u.%u.%u.%u ip_proto=%u result=%s",
                 direction, (unsigned)len,
                 (unsigned)payload[12], (unsigned)payload[13],
                 (unsigned)payload[14], (unsigned)payload[15],
                 (unsigned)payload[16], (unsigned)payload[17],
                 (unsigned)payload[18], (unsigned)payload[19],
                 (unsigned)payload[9], result);
        return;
    }

    ESP_LOGI(PAN_NETIF_TAG, "%s EtherType=0x%04x len=%u result=%s",
             direction, protocol, (unsigned)len, result);
}

static bool pan_diag_count(pan_netif_glue_t *glue, bool rx, uint16_t protocol,
                           const uint8_t *payload, size_t len)
{
    if (glue == NULL) {
        return false;
    }

    bool dhcp = is_dhcp_ipv4(protocol, payload, len);
    bool arp = protocol == ESP_PAN_PROTO_ARP;
    bool ipv4 = protocol == ESP_PAN_PROTO_IP;
    portENTER_CRITICAL(&glue->lock);
    uint8_t *frames = rx ? &s_diag.rx_frames : &s_diag.tx_frames;
    uint8_t *dhcp_frames = rx ? &s_diag.rx_dhcp : &s_diag.tx_dhcp;
    uint8_t *arp_frames = rx ? &s_diag.rx_arp : &s_diag.tx_arp;
    uint8_t *ipv4_frames = rx ? &s_diag.rx_ipv4 : &s_diag.tx_ipv4;
    bool log_frame = *frames < 15;
    if (log_frame) (*frames)++;
    if (dhcp && *dhcp_frames < 15) (*dhcp_frames)++;
    if (arp && *arp_frames < 15) (*arp_frames)++;
    if (ipv4 && *ipv4_frames < 15) (*ipv4_frames)++;
    portEXIT_CRITICAL(&glue->lock);
    return log_frame;
}

static void pan_diag_error(pan_netif_glue_t *glue, bool rx)
{
    if (glue == NULL) return;
    portENTER_CRITICAL(&glue->lock);
    uint8_t *errors = rx ? &s_diag.rx_errors : &s_diag.tx_errors;
    if (*errors < 15) (*errors)++;
    portEXIT_CRITICAL(&glue->lock);
}

static void pan_netif_setup_forwarding(void)
{
    if (s_pan_netif == NULL || s_forwarding_ready) {
        return;
    }

    if (s_uplink_netif == NULL) {
        ESP_LOGI(PAN_NETIF_TAG, "Wi-Fi uplink intentionally disabled for the isolated PAN test");
        s_forwarding_ready = true;
        return;
    }

    esp_netif_dns_info_t dns = {0};
    if (s_uplink_netif != NULL &&
            esp_netif_get_dns_info(s_uplink_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK &&
            dns.ip.u_addr.ip4.addr != 0) {
        ESP_LOGI(PAN_NETIF_TAG, "DHCP DNS from Wi-Fi uplink: " IPSTR, IP2STR(&dns.ip.u_addr.ip4));
    } else {
        dns.ip.u_addr.ip4.addr = ESP_IP4TOADDR(8, 8, 8, 8);
        dns.ip.type = IPADDR_TYPE_V4;
        ESP_LOGI(PAN_NETIF_TAG, "DHCP DNS fallback: 8.8.8.8");
    }

    dhcps_offer_t dhcps_dns_offer = OFFER_DNS;
    ESP_ERROR_CHECK(esp_netif_dhcps_option(s_pan_netif, ESP_NETIF_OP_SET,
                                           ESP_NETIF_DOMAIN_NAME_SERVER,
                                           &dhcps_dns_offer, sizeof(dhcps_dns_offer)));
    ESP_ERROR_CHECK(esp_netif_set_dns_info(s_pan_netif, ESP_NETIF_DNS_MAIN, &dns));

#if CONFIG_LWIP_IPV4_NAPT
    if (esp_netif_napt_enable(s_pan_netif) == ESP_OK) {
        ESP_LOGI(PAN_NETIF_TAG, "NAPT enabled on PAN netif (traffic NAT via Wi-Fi uplink)");
    } else {
        ESP_LOGW(PAN_NETIF_TAG, "NAPT enable failed on PAN netif");
    }
#else
    ESP_LOGW(PAN_NETIF_TAG, "Enable CONFIG_LWIP_IPV4_NAPT for Internet forwarding");
#endif

    s_forwarding_ready = true;
}

static bool pan_link_add(pan_netif_glue_t *glue, uint16_t handle, const uint8_t *peer_mac)
{
    bool ok = true;

    portENTER_CRITICAL(&glue->lock);
    for (int i = 0; i < glue->num_handles; i++) {
        if (glue->links[i].handle == handle) {
            if (peer_mac) {
                memcpy(glue->links[i].peer_mac, peer_mac, ESP_PAN_MAC_ADDR_LEN);
            }
            portEXIT_CRITICAL(&glue->lock);
            return true;
        }
    }
    if (glue->num_handles >= PAN_NETIF_MAX_LINKS) {
        ok = false;
    } else {
        pan_link_t *link = &glue->links[glue->num_handles++];
        link->handle = handle;
        link->congested = false;
        if (peer_mac) {
            memcpy(link->peer_mac, peer_mac, ESP_PAN_MAC_ADDR_LEN);
        } else {
            memset(link->peer_mac, 0, ESP_PAN_MAC_ADDR_LEN);
        }
    }
    portEXIT_CRITICAL(&glue->lock);

    if (!ok) {
        ESP_LOGW(PAN_NETIF_TAG, "Too many PAN links (max %d)", PAN_NETIF_MAX_LINKS);
    }
    return ok;
}

static void pan_link_remove(pan_netif_glue_t *glue, uint16_t handle)
{
    portENTER_CRITICAL(&glue->lock);
    for (int i = 0; i < glue->num_handles; i++) {
        if (glue->links[i].handle == handle) {
            for (int j = i; j < glue->num_handles - 1; j++) {
                glue->links[j] = glue->links[j + 1];
            }
            glue->num_handles--;
            break;
        }
    }
    portEXIT_CRITICAL(&glue->lock);
}

static void pan_link_learn_mac(pan_netif_glue_t *glue, uint16_t handle, const uint8_t *peer_mac)
{
    if (peer_mac == NULL) {
        return;
    }
    portENTER_CRITICAL(&glue->lock);
    for (int i = 0; i < glue->num_handles; i++) {
        if (glue->links[i].handle == handle) {
            memcpy(glue->links[i].peer_mac, peer_mac, ESP_PAN_MAC_ADDR_LEN);
            break;
        }
    }
    portEXIT_CRITICAL(&glue->lock);
}

static uint16_t pan_link_lookup_by_mac(const pan_link_t *links, uint8_t num_handles, const uint8_t *dst_mac)
{
    for (uint8_t i = 0; i < num_handles; i++) {
        if (memcmp(links[i].peer_mac, dst_mac, ESP_PAN_MAC_ADDR_LEN) == 0) {
            return links[i].handle;
        }
    }
    return ESP_PAN_INVALID_HANDLE;
}

static bool pan_link_is_congested(const pan_link_t *links, uint8_t num_handles, uint16_t handle)
{
    for (uint8_t i = 0; i < num_handles; i++) {
        if (links[i].handle == handle) {
            return links[i].congested;
        }
    }
    return false;
}

static esp_err_t pan_send_frame(uint16_t handle, uint8_t *dst, uint8_t *src, uint16_t protocol,
                                uint8_t *payload, uint16_t payload_len)
{
    if (handle == ESP_PAN_INVALID_HANDLE) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = esp_pan_write(handle, dst, src, protocol, payload_len, payload, false);
    return ret;
}

static esp_err_t pan_transmit(void *handle, void *data, size_t len)
{
    pan_netif_glue_t *glue = (pan_netif_glue_t *)handle;
    pan_link_t links_snapshot[PAN_NETIF_MAX_LINKS];
    uint8_t num_handles;

    if (glue == NULL || data == NULL || len < ETH_HEADER_LEN) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t *frame = (uint8_t *)data;
    uint16_t protocol = ((uint16_t)frame[12] << 8) | frame[13];
    uint16_t payload_len = (uint16_t)(len - ETH_HEADER_LEN);
    uint8_t *payload = frame + ETH_HEADER_LEN;
    bool is_bcast = (frame[0] & 0x01) != 0;

    portENTER_CRITICAL(&glue->lock);
    num_handles = glue->num_handles;
    if (num_handles > 0) {
        memcpy(links_snapshot, glue->links, num_handles * sizeof(links_snapshot[0]));
    }
    portEXIT_CRITICAL(&glue->lock);

    if (num_handles == 0) {
        pan_diag_error(glue, false);
        ESP_LOGW(PAN_NETIF_TAG, "TX dropped: no active PAN link EtherType=0x%04x len=%u",
                 protocol, (unsigned)payload_len);
        return ESP_ERR_INVALID_STATE;
    }

    if (is_bcast) {
        esp_err_t last = ESP_OK;
        bool sent_any = false;
        for (int i = 0; i < num_handles; i++) {
            if (links_snapshot[i].congested) {
                last = ESP_ERR_NO_MEM;
                pan_diag_error(glue, false);
                ESP_LOGW(PAN_NETIF_TAG, "TX dropped: PAN link congested EtherType=0x%04x len=%u",
                         protocol, (unsigned)payload_len);
                continue;
            }
            esp_err_t ret = pan_send_frame(links_snapshot[i].handle, frame, frame + ESP_PAN_MAC_ADDR_LEN, protocol,
                                           payload, payload_len);
            if (ret == ESP_OK) {
                sent_any = true;
                if (pan_diag_count(glue, false, protocol, payload, payload_len)) {
                    pan_diag_log_frame("TX", protocol, payload, payload_len, "sent");
                }
            } else {
                last = ret;
                pan_diag_error(glue, false);
                ESP_LOGW(PAN_NETIF_TAG, "TX failed: EtherType=0x%04x len=%u err=%s (%d)",
                         protocol, (unsigned)payload_len, esp_err_to_name(ret), ret);
            }
        }
        return sent_any ? ESP_OK : last;
    }

    uint16_t out_handle = pan_link_lookup_by_mac(links_snapshot, num_handles, frame);
    if (out_handle == ESP_PAN_INVALID_HANDLE) {
        if (num_handles == 1) {
            out_handle = links_snapshot[0].handle;
        } else {
            pan_diag_error(glue, false);
            ESP_LOGW(PAN_NETIF_TAG, "No PAN link for unicast destination");
            return ESP_ERR_NOT_FOUND;
        }
    }
    if (pan_link_is_congested(links_snapshot, num_handles, out_handle)) {
        /* Drop and let TCP/IP back off; keeps writing would flood BNEP xmit_q. */
        pan_diag_error(glue, false);
        ESP_LOGW(PAN_NETIF_TAG, "TX dropped: PAN link congested EtherType=0x%04x len=%u",
                 protocol, (unsigned)payload_len);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = pan_send_frame(out_handle, frame, frame + ESP_PAN_MAC_ADDR_LEN, protocol, payload, payload_len);
    if (ret == ESP_OK) {
        if (pan_diag_count(glue, false, protocol, payload, payload_len)) {
            pan_diag_log_frame("TX", protocol, payload, payload_len, "sent");
        }
    } else {
        pan_diag_error(glue, false);
        ESP_LOGW(PAN_NETIF_TAG, "TX failed: EtherType=0x%04x len=%u err=%s (%d)",
                 protocol, (unsigned)payload_len, esp_err_to_name(ret), ret);
    }
    return ret;
}

static void pan_free_rx_buffer(void *handle, void *buffer)
{
    (void)handle;
    free(buffer);
}

static esp_err_t pan_post_attach(esp_netif_t *esp_netif, void *args)
{
    pan_netif_glue_t *glue = (pan_netif_glue_t *)args;

    glue->base.netif = esp_netif;

    esp_netif_driver_ifconfig_t driver_cfg = {
        .handle = glue,
        .transmit = pan_transmit,
        .driver_free_rx_buffer = pan_free_rx_buffer,
    };

    ESP_ERROR_CHECK(esp_netif_set_driver_config(esp_netif, &driver_cfg));
    ESP_ERROR_CHECK(esp_netif_set_mac(esp_netif, glue->mac));
    return ESP_OK;
}

esp_err_t pan_netif_init(const pan_netif_cfg_t *cfg)
{
    static esp_netif_ip_info_t pan_ip_info;

    if (s_pan_netif != NULL || cfg == NULL || cfg->mac == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    s_pan_glue = calloc(1, sizeof(pan_netif_glue_t));
    if (s_pan_glue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_pan_glue->base.post_attach = pan_post_attach;
    s_pan_glue->lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    memcpy(s_pan_glue->mac, cfg->mac, ESP_PAN_MAC_ADDR_LEN);

    pan_ip_info.ip.addr = ipaddr_addr(cfg->ip_str);
    pan_ip_info.netmask.addr = ipaddr_addr(cfg->netmask_str);
    pan_ip_info.gw.addr = ipaddr_addr(cfg->gw_str);

    esp_netif_inherent_config_t base_cfg = ESP_NETIF_INHERENT_DEFAULT_ETH();
    base_cfg.if_key = "PAN_NAP";
    base_cfg.if_desc = "pan_nap";
    base_cfg.route_prio = 30;
    base_cfg.flags = ESP_NETIF_DHCP_SERVER;
    base_cfg.ip_info = &pan_ip_info;

    esp_netif_config_t netif_cfg = {
        .base = &base_cfg,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };

    s_pan_netif = esp_netif_new(&netif_cfg);
    if (s_pan_netif == NULL) {
        free(s_pan_glue);
        s_pan_glue = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_attach(s_pan_netif, s_pan_glue));
    ESP_LOGI(PAN_NETIF_TAG, "PAN subnet %s/24, gateway %s (DHCP server)", cfg->ip_str, cfg->gw_str);
    return ESP_OK;
}

esp_netif_t *pan_netif_get(void)
{
    return s_pan_netif;
}

void pan_netif_set_uplink(esp_netif_t *wifi_sta_netif)
{
    s_uplink_netif = wifi_sta_netif;
}

void pan_netif_get_diag(pan_netif_diag_t *diag)
{
    if (diag == NULL) {
        return;
    }
    memset(diag, 0, sizeof(*diag));
    if (s_pan_glue == NULL) {
        return;
    }

    portENTER_CRITICAL(&s_pan_glue->lock);
    *diag = s_diag;
    portEXIT_CRITICAL(&s_pan_glue->lock);
}

void pan_netif_on_connected(uint16_t handle, const uint8_t *peer_bda)
{
    esp_pan_mac_addr_t peer_mac = {0};

    if (s_pan_glue == NULL || s_pan_netif == NULL) {
        return;
    }

    if (peer_bda) {
        memcpy(peer_mac, peer_bda, ESP_PAN_MAC_ADDR_LEN);
    }

    if (!pan_link_add(s_pan_glue, handle, peer_mac)) {
        return;
    }

    portENTER_CRITICAL(&s_pan_glue->lock);
    memset(&s_diag, 0, sizeof(s_diag));
    portEXIT_CRITICAL(&s_pan_glue->lock);

    if (!s_netif_up) {
        esp_netif_action_start(s_pan_netif, 0, 0, 0);
        esp_netif_action_connected(s_pan_netif, 0, 0, 0);
        s_netif_up = true;
        pan_netif_setup_forwarding();
    }

    if (!s_dhcps_running) {
        esp_err_t err = esp_netif_dhcps_start(s_pan_netif);
        if (err == ESP_OK) {
            s_dhcps_running = true;
            ESP_LOGI(PAN_NETIF_TAG, "DHCP server started for PAN clients");
        } else {
            ESP_LOGE(PAN_NETIF_TAG, "DHCP server start failed: %s (%d)",
                     esp_err_to_name(err), err);
        }
    }

    uint8_t num_handles;
    portENTER_CRITICAL(&s_pan_glue->lock);
    num_handles = s_pan_glue->num_handles;
    portEXIT_CRITICAL(&s_pan_glue->lock);
    ESP_LOGI(PAN_NETIF_TAG, "PANU connected, handle=%u, active_links=%u", handle, num_handles);
}

void pan_netif_on_cong(uint16_t handle, bool congested)
{
    if (s_pan_glue == NULL) {
        return;
    }

    portENTER_CRITICAL(&s_pan_glue->lock);
    for (int i = 0; i < s_pan_glue->num_handles; i++) {
        if (s_pan_glue->links[i].handle == handle) {
            s_pan_glue->links[i].congested = congested;
            break;
        }
    }
    portEXIT_CRITICAL(&s_pan_glue->lock);
    ESP_LOGD(PAN_NETIF_TAG, "PAN handle=%u congested=%d", handle, congested);
}

void pan_netif_on_disconnected(uint16_t handle)
{
    if (s_pan_glue == NULL || s_pan_netif == NULL) {
        return;
    }

    pan_link_remove(s_pan_glue, handle);

    uint8_t num_handles;
    portENTER_CRITICAL(&s_pan_glue->lock);
    num_handles = s_pan_glue->num_handles;
    portEXIT_CRITICAL(&s_pan_glue->lock);
    ESP_LOGI(PAN_NETIF_TAG, "PANU disconnected, handle=%u, active_links=%u", handle, num_handles);

    if (num_handles == 0) {
        if (s_dhcps_running) {
            esp_netif_dhcps_stop(s_pan_netif);
            s_dhcps_running = false;
        }
        if (s_netif_up) {
            /*
             * esp_netif_action_stop() removes the lwIP netif, which drops the
             * NAPT flag. Clear s_forwarding_ready so the next PANU reconnect
             * re-runs pan_netif_setup_forwarding() and re-enables NAPT.
             */
#if CONFIG_LWIP_IPV4_NAPT
            esp_netif_napt_disable(s_pan_netif);
#endif
            esp_netif_action_disconnected(s_pan_netif, 0, 0, 0);
            esp_netif_action_stop(s_pan_netif, 0, 0, 0);
            s_netif_up = false;
            s_forwarding_ready = false;
        }
    }
}

esp_err_t pan_netif_input(uint16_t handle, const uint8_t *dst, const uint8_t *src, uint16_t protocol,
                          const uint8_t *payload, uint16_t len)
{
    if (s_pan_netif == NULL || s_pan_glue == NULL || payload == NULL || len == 0) {
        pan_diag_error(s_pan_glue, true);
        ESP_LOGW(PAN_NETIF_TAG, "RX rejected before netif input EtherType=0x%04x len=%u",
                 protocol, (unsigned)len);
        return ESP_ERR_INVALID_STATE;
    }

    /* Learn the peer Ethernet MAC from the frame source for unicast TX routing. */
    if (pan_diag_count(s_pan_glue, true, protocol, payload, len)) {
        pan_diag_log_frame("RX", protocol, payload, len, "to_lwip");
    }
    pan_link_learn_mac(s_pan_glue, handle, src);

    size_t frame_len = ETH_HEADER_LEN + len;
    uint8_t *frame = malloc(frame_len);
    if (frame == NULL) {
        pan_diag_error(s_pan_glue, true);
        ESP_LOGE(PAN_NETIF_TAG, "RX allocation failed: EtherType=0x%04x len=%u",
                 protocol, (unsigned)len);
        return ESP_ERR_NO_MEM;
    }

    memcpy(frame, dst, ESP_PAN_MAC_ADDR_LEN);
    memcpy(frame + ESP_PAN_MAC_ADDR_LEN, src, ESP_PAN_MAC_ADDR_LEN);
    frame[12] = (protocol >> 8) & 0xff;
    frame[13] = protocol & 0xff;
    memcpy(frame + ETH_HEADER_LEN, payload, len);

    /* esp_netif_receive takes ownership of frame and frees it via
     * pan_free_rx_buffer on both success and failure paths. */
    esp_err_t err = esp_netif_receive(s_pan_netif, frame, frame_len, NULL);
    if (err != ESP_OK) {
        pan_diag_error(s_pan_glue, true);
        ESP_LOGW(PAN_NETIF_TAG, "Ethernet RX rejected: EtherType=0x%04x len=%u err=%s (%d)",
                 protocol, (unsigned)len, esp_err_to_name(err), err);
    }
    return err;
}
