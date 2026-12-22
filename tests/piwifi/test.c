/* SPDX-License-Identifier: MPL-2.0 */
/* Host test of the part of PiWiFi without AmigaOS: the status as the window shows it, the join request. */
#define PIWIFI_HOST_TEST
#include "status.h"
#include "piwifi.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint8_t data[WIFI_STATUS_SIZE];
static void be(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void entry(int i, const char *name, int rssi, int secure, int channel)
{
    uint8_t *p = data + WIFI_STATUS_HEADER + i * WIFI_STATUS_ENTRY;
    memset(p, 0, WIFI_STATUS_ENTRY);
    p[6] = secure ? 0x80 : 0; p[7] = channel; be(p + 8, (uint32_t)rssi); be(p + 12, strlen(name));
    memcpy(p + 16, name, strlen(name));
}
static const char *radio(uint32_t flags, const char *want, int old)
{
    static char text[160]; struct view v = { .flags = flags, .rssi = -60 };
    strcpy(v.ssid, "home"); radio_line(text, sizeof(text), &v, want, old);
    return text;
}

int main(void)
{
    struct view v; char text[160]; uint8_t join[WIFI_JOIN_SIZE]; const char *why = "";

    memset(data, 0, sizeof(data)); assert(!parse_status(data, &v));
    be(data, 1); be(data + 4, WIFI_RADIO | WIFI_LINK); be(data + 8, (uint32_t)-55); be(data + 12, 4);
    memcpy(data + 16, "ho\001e", 4); be(data + 48, 3);
    entry(0, "weak", -80, 1, 1); entry(1, "strong", -40, 0, 36); entry(2, "middle", -60, 1, 6);
    assert(parse_status(data, &v) && v.count == 3 && v.rssi == -55 && !strcmp(v.ssid, "ho?e"));
    assert(!strcmp(v.nets[0].name, "strong") && !v.nets[0].secure && v.nets[0].channel == 36);
    assert(!strcmp(v.nets[1].name, "middle") && v.nets[1].secure && !strcmp(v.nets[2].name, "weak"));
    be(data + 48, 99); assert(parse_status(data, &v) && v.count == WIFI_STATUS_NETWORKS);
    assert(quality(-100) == 0 && quality(-120) == 0 && quality(-75) == 50 && quality(-30) == 100);
    assert(quality(WIFI_RSSI_UNKNOWN) == -1);

    v.flags = WIFI_CABLE; cable_line(text, sizeof(text), &v); assert(!strcmp(text, "Cable: connected, in use."));
    v.flags = 0; cable_line(text, sizeof(text), &v); assert(!strcmp(text, "Cable: not connected."));
    assert(strstr(radio(0, "", 0), "not available"));
    assert(strstr(radio(WIFI_RADIO, "", 1), "too old"));
    assert(strstr(radio(WIFI_RADIO, "", 0), "not set up"));
    assert(!strcmp(radio(WIFI_RADIO | WIFI_JOINING | WIFI_KNOWN, "home", 0), "Wi-Fi: connecting to \"home\"..."));
    assert(!strcmp(radio(WIFI_RADIO | WIFI_LINK | WIFI_KNOWN, "home", 0), "Wi-Fi: connected to \"home\", signal 80%, in use."));
    assert(!strcmp(radio(WIFI_RADIO | WIFI_LINK | WIFI_CABLE, "home", 0), "Wi-Fi: \"home\" works, signal 80%. The cable stays in use."));
    assert(strstr(radio(WIFI_RADIO | WIFI_JOIN_FAILED | WIFI_KNOWN, "home", 0), "could not connect to \"home\""));
    assert(strstr(radio(WIFI_RADIO | WIFI_JOIN_FAILED, "", 0), "not set up"));
    assert(strstr(radio(WIFI_RADIO | WIFI_KNOWN | WIFI_CABLE | WIFI_VERIFIED, "home", 0), "is ready and takes over"));
    assert(strstr(radio(WIFI_RADIO | WIFI_KNOWN | WIFI_CABLE, "home", 0), "is kept and joined"));
    assert(!strcmp(radio(WIFI_RADIO | WIFI_KNOWN, "home", 0), "Wi-Fi: waiting for \"home\"..."));
    /* a long name does not run over the line */
    { char small[24]; struct view w = { .flags = WIFI_RADIO | WIFI_JOINING };
      radio_line(small, sizeof(small), &w, "12345678901234567890123456789012", 0); assert(strlen(small) == 23); }

    assert(!join_request(join, "", "x", 1, &why) && strstr(why, "Choose"));
    assert(!join_request(join, "home", "short", 1, &why) && strstr(why, "8 to 63"));
    assert(join_request(join, "home", "12345678", 1, &why) && join[0] == 4 && join[1] == 8);
    assert(!memcmp(join + 2, "home", 4) && !join[6] && !memcmp(join + 34, "12345678", 8) && !join[42]);
    assert(join_request(join, "cafe", "ignored", 0, &why) && join[1] == 0 && !join[34]);
    assert(same("a", "a") && !same("a", "ab") && !same("ab", "a") && same("", ""));
    puts("PASS PiWiFi status view, lines and join request");

    /* TCP/IP values */
    uint32_t ip = 0; char quad[16];
    assert(ip_parse("192.0.2.20", &ip) && ip == 0xc0000214); ip_text(quad, ip); assert(!strcmp(quad, "192.0.2.20"));
    assert(ip_parse("255.255.255.255", &ip) && ip == 0xffffffff); ip_text(quad, ip); assert(!strcmp(quad, "255.255.255.255"));
    assert(!ip_parse("", &ip) && !ip_parse("1.2.3", &ip) && !ip_parse("1.2.3.4.5", &ip) && !ip_parse("1.2.3.256", &ip));
    assert(!ip_parse("1.2.3.4 ", &ip) && !ip_parse("1..3.4", &ip) && !ip_parse("1.2.3.4;x", &ip) && !ip_parse("0001.2.3.4", &ip));
    struct ip_set set = { 1, "192.0.2.20", "255.255.255.0", "192.0.2.1", "192.0.2.1" }, dhcp = { 0 };
    assert(ip_check(&set, &why) && ip_check(&dhcp, &why));
    struct ip_set bad = set; strcpy(bad.address, "192.0.2"); assert(!ip_check(&bad, &why) && strstr(why, "address"));
    bad = set; strcpy(bad.mask, "255.0.255.0"); assert(!ip_check(&bad, &why) && strstr(why, "netmask"));
    bad = set; strcpy(bad.mask, "0.0.0.0"); assert(!ip_check(&bad, &why));
    bad = set; strcpy(bad.gateway, "198.51.100.1"); assert(!ip_check(&bad, &why) && strstr(why, "not in the network"));
    bad = set; strcpy(bad.dns, "ns; reboot"); assert(!ip_check(&bad, &why) && strstr(why, "name server"));
    bad = set; bad.gateway[0] = bad.dns[0] = 0; assert(ip_check(&bad, &why));
    struct ip_both both = { { dhcp, set } }, back; char file[200];
    unsigned n = ip_file(file, sizeof(file), &both);
    assert(!strcmp(file, "cable dhcp\nwifi fixed 192.0.2.20 255.255.255.0 192.0.2.1 192.0.2.1\n") && n == strlen(file));
    ip_read(file, n, &back); assert(!back.link[0].fixed && back.link[1].fixed && !strcmp(back.link[1].dns, "192.0.2.1"));
    both.link[0] = bad; n = ip_file(file, sizeof(file), &both); assert(strstr(file, "cable fixed 192.0.2.20 255.255.255.0 - -\n"));
    ip_read(file, n, &back); assert(back.link[0].fixed && !back.link[0].gateway[0] && !strcmp(back.link[0].mask, "255.255.255.0"));
    ip_read("", 0, &back); assert(!back.link[0].fixed && !back.link[1].fixed);
    const char *junk = "cable fixed 1.2.3 255.255.255.0 - -\nwifi fixed 203.0.113.2 255.255.255.0 - 203.0.113.1 extra words\nother fixed 1.2.3.4 255.0.0.0 - -";
    ip_read(junk, strlen(junk), &back); assert(!back.link[0].fixed && back.link[1].fixed && !strcmp(back.link[1].dns, "203.0.113.1"));
    ip_read(file, 14, &back); assert(!back.link[0].fixed);          /* a file cut in the middle of a line */
    assert(carrier_of(WIFI_ON_CABLE | WIFI_LINK | WIFI_CABLE) == 0 && carrier_of(WIFI_LINK) == 1 && carrier_of(WIFI_CABLE | WIFI_RADIO) == -1);
    /* a routing table: a network route, then the default by its gateway, then the end */
    static const uint8_t routes[] = {
        0, 28, 3, 4, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1,   16, 2, 0, 0, 192, 168, 2, 0, 0, 0, 0, 0, 0, 0,
        0, 46, 3, 4, 0, 1, 0, 0, 0, 3, 0, 0, 0, 7,   16, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                                     16, 2, 0, 0, 192, 168, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0 };
    assert(default_gateway(routes, 14, 6, 10) == 0xc0a80201);
    assert(default_gateway(routes + 74, 14, 6, 10) == 0 && default_gateway((const uint8_t *)"\0\4\0\0\0", 14, 6, 10) == 0);
    puts("PASS PiWiFi TCP/IP values, file, carrier and gateway in the routing table");
    return 0;
}
