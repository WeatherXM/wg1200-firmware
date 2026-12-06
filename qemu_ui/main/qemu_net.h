/*
 * SPDX-FileCopyrightText: 2026 WeatherXM
 * SPDX-License-Identifier: Apache-2.0
 *
 * QEMU-ONLY OpenCores Ethernet (`openeth`) + production HTTP Web Server Console
 * bootstrap for `wg1200_qemu`.
 */
#pragma once

#include <stdbool.h>

namespace QemuNet
{

/**
 * Initialise ESP-NETIF, QEMU `openeth` MAC + generic PHY, acquire IPv4 address
 * via QEMU SLIRP DHCP (`10.0.2.15`, with static `10.0.2.15/24` fallback when
 * QEMU runs without SLIRP), and start `WebServer::start()` on TCP port 80.
 */
bool start();

/** True once `WebServer::start()` is listening on TCP port 80. */
bool is_ready();

} // namespace QemuNet
