/*
 * SPDX-FileCopyrightText: 2026 WeatherXM
 * SPDX-License-Identifier: Apache-2.0
 *
 * QEMU-ONLY OpenCores Ethernet (`openeth`) + production HTTP Web Server Console
 * bootstrap for `wg1200_qemu`.
 */
#include "qemu_net.h"

#include <stdio.h>
#include <string.h>
#include <lwip/inet.h>

#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_eth.h"
#include "esp_eth_mac_openeth.h"
#include "esp_eth_netif_glue.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "qemu_stubs.h"
#include "ws/include/web_server.h"

#if !CONFIG_WXM_QEMU_TARGET
#error "qemu_net.cpp belongs to the QEMU-only wg1200_qemu target (CONFIG_WXM_QEMU_TARGET)."
#endif

namespace QemuNet
{

namespace
{
static const char TAG[] = "QemuNet";
static constexpr EventBits_t GOT_IP_BIT = (1 << 0);
static EventGroupHandle_t s_net_events = nullptr;
static esp_netif_t *s_eth_netif = nullptr;
static bool s_ready = false;
static char s_ip_buf[24] = "10.0.2.15";

static void on_got_ip(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
	(void)arg;
	(void)event_base;
	if (event_id == IP_EVENT_ETH_GOT_IP && event_data != nullptr) {
		const ip_event_got_ip_t *event = static_cast<const ip_event_got_ip_t *>(event_data);
		esp_ip4addr_ntoa(&event->ip_info.ip, s_ip_buf, sizeof(s_ip_buf));
		QemuStubs::set_ip_str(s_ip_buf);
		ESP_LOGI(TAG, "QEMU openeth DHCP lease acquired: ip=%s", s_ip_buf);
		if (s_net_events != nullptr) {
			xEventGroupSetBits(s_net_events, GOT_IP_BIT);
		}
	}
}

static void configure_static_slirp_fallback()
{
	if (s_eth_netif == nullptr) {
		return;
	}
	esp_netif_dhcpc_stop(s_eth_netif);
	esp_netif_ip_info_t ip_info = {};
	IP4_ADDR(&ip_info.ip, 10, 0, 2, 15);
	IP4_ADDR(&ip_info.gw, 10, 0, 2, 2);
	IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);
	esp_netif_set_ip_info(s_eth_netif, &ip_info);
	strlcpy(s_ip_buf, "10.0.2.15", sizeof(s_ip_buf));
	QemuStubs::set_ip_str(s_ip_buf);
	ESP_LOGI(TAG, "Configured static SLIRP IPv4 fallback: ip=%s gw=10.0.2.2", s_ip_buf);
}

static void seed_sample_packet_log()
{
	// Seed a realistic RX + ACK pair so /packet_log and the Station Settings
	// LoRa Packet Log panel render populated telemetry under QEMU.
	const uint8_t sample_rx[] = {
		0x01, 0x09, 0x02, 0x03, 0x1A, 0x2B, 0x3C, 0x4D,
		0x00, 0x96, 0xB9, 0x0E, 0x01, 0xBA, 0x09, 0x6B,
		0x09, 0x26, 0x9C, 0x01, 0x00, 0xBA, 0x3A, 0x00,
	};
	const uint8_t sample_ack[] = {
		0x01, 0x1A, 0x2B, 0x3C, 0x4D, 0x00, 0x96,
	};
	WebServer::log_packet(sample_rx, sizeof(sample_rx), -71, 9, false);
	WebServer::log_tx_packet(sample_ack, sizeof(sample_ack), 868100000u, 7, 125000u, 5, 14);
}
} // namespace

bool start()
{
	if (s_ready) {
		return true;
	}

	esp_err_t err = esp_netif_init();
	if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
		ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(err));
		return false;
	}

	err = esp_event_loop_create_default();
	if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
		ESP_LOGE(TAG, "esp_event_loop_create_default failed: %s", esp_err_to_name(err));
		return false;
	}

	s_net_events = xEventGroupCreate();

	esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
	s_eth_netif = esp_netif_new(&netif_cfg);
	if (s_eth_netif == nullptr) {
		ESP_LOGE(TAG, "esp_netif_new(ETH) failed");
		return false;
	}

	eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
	eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
	phy_cfg.autonego_timeout_ms = 100;

	esp_eth_mac_t *mac = esp_eth_mac_new_openeth(&mac_cfg);
	esp_eth_phy_t *phy = esp_eth_phy_new_generic(&phy_cfg);
	if (mac == nullptr || phy == nullptr) {
		ESP_LOGE(TAG, "openeth MAC/PHY creation failed (mac=%p phy=%p)", mac, phy);
		return false;
	}

	esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
	esp_eth_handle_t eth_handle = nullptr;
	err = esp_eth_driver_install(&eth_cfg, &eth_handle);
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "esp_eth_driver_install failed: %s", esp_err_to_name(err));
		return false;
	}

	uint8_t local_mac[6] = {0x02, 0x57, 0x58, 0x4D, 0x09, 0x01};
	esp_eth_ioctl(eth_handle, ETH_CMD_S_MAC_ADDR, local_mac);

	esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &on_got_ip, nullptr);

	err = esp_netif_attach(s_eth_netif, esp_eth_new_netif_glue(eth_handle));
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "esp_netif_attach failed: %s", esp_err_to_name(err));
		return false;
	}

	err = esp_eth_start(eth_handle);
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "esp_eth_start failed: %s", esp_err_to_name(err));
		return false;
	}

	EventBits_t bits = xEventGroupWaitBits(
		s_net_events, GOT_IP_BIT, pdFALSE, pdTRUE, pdMS_TO_TICKS(3500));
	if ((bits & GOT_IP_BIT) == 0) {
		configure_static_slirp_fallback();
	}

	err = WebServer::start();
	if (err != ESP_OK) {
		ESP_LOGE(TAG, "WebServer::start() failed: %s", esp_err_to_name(err));
		return false;
	}

	seed_sample_packet_log();
	s_ready = true;
	printf("QEMU_WEB: READY ip=%s port=80\n", s_ip_buf);
	return true;
}

bool is_ready()
{
	return s_ready;
}

} // namespace QemuNet
