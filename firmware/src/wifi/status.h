/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#pragma once

/* Version 1 wire snapshot, all integers big-endian; no pointers or credentials.
   Header: version, flags, signed RSSI dBm, SSID length, SSID[32], count, reserved.
   Entries: BSSID[6], channel u16 (bit 15: the network is protected), signed RSSI i32, SSID length u32, SSID[32].
   One entry per network name, with the strongest of its access points; networks without a name are left out.
   Join request (WIFI_JOIN): SSID length u8, passphrase length u8 (0 = open network), SSID[32], passphrase[64]. */
#define WIFI_STATUS_HEADER 56
#define WIFI_STATUS_ENTRY 48
#define WIFI_STATUS_NETWORKS 24
#define WIFI_STATUS_SIZE (WIFI_STATUS_HEADER + WIFI_STATUS_NETWORKS * WIFI_STATUS_ENTRY)
#define WIFI_RSSI_UNKNOWN (-32768)
/* WIFI_LINK is the link of the radio. JOINING: a join is under way. JOIN_FAILED: the last one did not get a link.
   VERIFIED: the last one did (the passphrase is right), also after the radio stepped back for the cable.
   KNOWN: the port holds a network to join. CABLE: the cable has a link. ON_CABLE: the frames of the guest use it. */
enum { WIFI_LINK = 1, WIFI_SCAN_BUSY = 2, WIFI_SCAN_FAILED = 4, WIFI_SCAN_TRUNCATED = 8,
       WIFI_RADIO = 16, WIFI_WORK_BUSY = 32, WIFI_JOINING = 64, WIFI_JOIN_FAILED = 128,
       WIFI_VERIFIED = 256, WIFI_KNOWN = 512, WIFI_CABLE = 1024, WIFI_ON_CABLE = 2048 };
enum { WIFI_GET_STATUS = 0x8000, WIFI_SCAN = 0x8001, WIFI_REFRESH = 0x8002, WIFI_JOIN = 0x8003, WIFI_LEAVE = 0x8004,
       WIFI_REMEMBER = 0x8005 };  /* as WIFI_JOIN, but joined only once the network is needed */
#define WIFI_JOIN_SIZE 98
