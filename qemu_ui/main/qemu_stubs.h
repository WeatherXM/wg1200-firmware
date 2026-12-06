/*
 * SPDX-FileCopyrightText: 2026 WeatherXM
 * SPDX-License-Identifier: Apache-2.0
 *
 * Internal bridge between QemuDirector / QemuNet and the QEMU-only RAM stubs
 * backing main/ui and main/ws/web_server.cpp.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

namespace QemuStubs
{

void init();
void set_ip_str(const char *ip);

void record_mock_observation(
    uint32_t ts,
    float temp_c,
    float hum,
    float wind_speed,
    float wind_gust,
    uint16_t wind_dir,
    float solar_rad,
    uint8_t uv,
    bool low_bat,
    float precip_rate,
    float daily_precip,
    float pressure_hpa,
    uint32_t packet_counter);

} // namespace QemuStubs
