/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#pragma once

/* Version 1 wire snapshot, all integers big-endian; no pointers or credentials.
   Header: version, flags, signed RSSI dBm, SSID length, SSID[32], count, reserved.
   Entries: BSSID[6], channel u16, signed RSSI i32, SSID length u32, SSID[32]. */
#define WIFI_STATUS_HEADER 56
#define WIFI_STATUS_ENTRY 48
#define WIFI_STATUS_NETWORKS 24
#define WIFI_STATUS_SIZE (WIFI_STATUS_HEADER + WIFI_STATUS_NETWORKS * WIFI_STATUS_ENTRY)
#define WIFI_RSSI_UNKNOWN (-32768)
enum { WIFI_LINK = 1, WIFI_SCAN_BUSY = 2, WIFI_SCAN_FAILED = 4, WIFI_SCAN_TRUNCATED = 8,
       WIFI_RADIO = 16, WIFI_WORK_BUSY = 32 };
enum { WIFI_GET_STATUS = 0x8000, WIFI_SCAN = 0x8001, WIFI_REFRESH = 0x8002 };
