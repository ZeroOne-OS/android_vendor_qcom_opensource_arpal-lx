/*
 * Copyright (c) 2026 The ZeroOne OS Project
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#ifndef SIA_MONITOR_H
#define SIA_MONITOR_H

/*
 * Speaker monitor for SI-IN SIA91xx smart amps ("sixth wrapper").
 *
 * Xiaomi's libar-pal runs it while the speaker is in use on units with SIA
 * amps: every 10 s it reads the battery voltage and sends the matching
 * per-channel output ratio (and, if configured, the soft threshold) to the SIA
 * algorithm in MODULE_SP, from the table in sixth_wrapper_cfg.xml. Without it
 * the algorithm keeps full output when the battery sags under a loud load, and
 * the amp clips on peaks. This is a reimplementation of that behaviour,
 * written from the stock binary, of the parts the device config enables.
 *
 * It does nothing unless ro.vendor.audio.sixth.monitor is true and the kernel
 * reports a sia91xx amp in /sys/kernel/smartpa/smartpa_type.
 */
class SiaMonitor
{
public:
    /* Device::start_l / stop_l of the speaker, once per start / stop. */
    static void onSpeakerStart();
    static void onSpeakerStop();
    /* A session on the speaker has started: its graph can take parameters now. */
    static void onSpeakerSessionStarted();
};

#endif
