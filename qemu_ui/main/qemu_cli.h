/*
 * SPDX-FileCopyrightText: 2026 WeatherXM
 * SPDX-License-Identifier: Apache-2.0
 *
 * QEMU-ONLY UART0 command line for the WG1200 virtual LCD firmware.
 */
#pragma once

namespace QemuCli
{

/** Start the UART0 line reader task. Every command answers with exactly one
 *  completion line: `OK <command>` or `ERR <command>: <reason>`. */
void start();

} // namespace QemuCli
