/* SPDX-License-Identifier: MPL-2.0 */
/*
 * AmiPi603Update: update the AmiPi603 firmware, the AmigaOS drivers, the programs or all of them from the newest
 * release on GitHub, from AmigaOS 4.1. Run it from Workbench or from a Shell:
 *
 *     AmiPi603Update [FIRMWARE] [DRIVERS] [APPS] [ALL] [CHECK] [DOWNLOAD] [PAL|NTSC] [TAG v0.2.6] [FORCE]
 *
 * CHECK only shows the newest and the installed versions; DOWNLOAD fetches, checks and unpacks to T: only.
 * The programs need no restart; which ones there are comes from the release (AmiPi603.req). The release also says there
 * what its parts need from each other: when the part asked for needs a newer firmware or newer drivers than
 * the ones installed, the window proposes to update those too; from a Shell it says so and stops (FORCE:
 * installs just what was asked).
 *
 * From Workbench, or without a job named, it opens a window with the versions and its buttons. The release zip is checked against the SHA-256 the GitHub API gives
 * for it before anything is installed. Drivers are installed by the release's own Update-AmiPi603 script (the
 * old ones go to SYS:AmiPi603-backup/). Firmware files are written to the card's FAT boot partition, mounted as
 * AMIPI603: through unit 1 of amigappc-sd.device (firmware and driver from AmiPi603 0.2.6 on); the old files
 * stay as *.prev. On a card that does not boot the Pi (network boot) the firmware is left alone.
 * After a successful update the next run fetches ok-<version>.txt from the release once: its download count on
 * GitHub tells how many updates worked. Nothing else is sent.
 */
#include <stdint.h>
#include <stddef.h>

#define REPO        "itk80/AmiPi603"
#define VERSION_TAG "$VER: AmiPi603Update 1.3 (25.12.2026)"
#define ROM_SIZE    (1024 * 1024)
#define KICK_SIZE   (512 * 1024)

/* ------------------------------------------------------------------ helpers without a C library */

static size_t str_len(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static int mem_eq(const void *a, const void *b, size_t n)
{
    const uint8_t *x = a, *y = b;
    while (n--) if (*x++ != *y++) return 0;
    return 1;
}
static void mem_copy(void *d, const void *s, size_t n) { uint8_t *x = d; const uint8_t *y = s; while (n--) *x++ = *y++; }
/* Append s to d (size max, always terminated); returns d */
static char *add(char *d, size_t max, const char *s)
{
    size_t n = str_len(d);
    while (*s && n + 1 < max) d[n++] = *s++;
    d[n] = 0;
    return d;
}
static char *add_num(char *d, size_t max, uint32_t v)
{
    char t[12], *p = t + 11;
    *p = 0;
    do *--p = '0' + v % 10; while (v /= 10);
    return add(d, max, p);
}
/* First place of key in [s, end), or NULL */
static const char *find(const char *s, const char *end, const char *key)
{
    size_t n = str_len(key);
    for (; s && s + n <= end; s++) if (mem_eq(s, key, n)) return s;
    return NULL;
}

/* ------------------------------------------------------------------ SHA-256 */

struct sha { uint32_t h[8]; uint64_t bytes; uint8_t block[64]; uint32_t used; };
static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(struct sha *s, const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h;
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | p[4 * i + 1] << 16 | p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++)
        w[i] = w[i - 16] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7]
             + (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10));
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}
static void sha_init(struct sha *s)
{
    static const uint32_t start[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    mem_copy(s->h, start, sizeof start);
    s->bytes = 0; s->used = 0;
}
static void sha_add(struct sha *s, const uint8_t *p, size_t n)
{
    s->bytes += n;
    while (n--) {
        s->block[s->used++] = *p++;
        if (s->used == 64) { sha_block(s, s->block); s->used = 0; }
    }
}
/* The digest as 64 lowercase hex digits */
static void sha_hex(struct sha *s, char out[65])
{
    const uint64_t bits = s->bytes * 8;
    uint8_t pad = 0x80, len[8];
    sha_add(s, &pad, 1);
    pad = 0;
    while (s->used != 56) sha_add(s, &pad, 1);
    for (int i = 0; i < 8; i++) len[i] = bits >> (56 - 8 * i);
    sha_add(s, len, 8);
    for (int i = 0; i < 32; i++) {
        uint8_t v = s->h[i / 4] >> (24 - 8 * (i % 4));
        out[2 * i] = "0123456789abcdef"[v >> 4];
        out[2 * i + 1] = "0123456789abcdef"[v & 15];
    }
    out[64] = 0;
}
static void sha_of(const uint8_t *p, size_t n, char out[65])
{
    struct sha s;
    sha_init(&s); sha_add(&s, p, n); sha_hex(&s, out);
}

/* ------------------------------------------------------------------ the release, from the GitHub API */

struct release {
    char tag[32], version[32];          /* v0.2.6 and 0.2.6 */
    char zip[96], url[512], digest[65]; /* the zip for this video standard */
    char req_url[512], req_digest[65];  /* AmiPi603.req as a file of its own; req_url "" in a release without it */
};

/* The string value of "key" after from, inside [from, end); 1 if found and it fits */
static int json_string(const char *from, const char *end, const char *key, char *out, size_t max)
{
    char pattern[64] = "\"";
    const char *p;
    size_t n = 0;
    add(add(pattern, sizeof pattern, key), sizeof pattern, "\":");
    p = find(from, end, pattern);
    if (!p) return 0;
    p += str_len(pattern);
    while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
    if (p >= end || *p++ != '"') return 0;
    while (p < end && *p != '"') {
        if (*p == '\\' || n + 1 >= max) return 0;   /* none of the values we read have escapes */
        out[n++] = *p++;
    }
    out[n] = 0;
    return p < end;
}

/* The file called file among the release's assets: its download URL and SHA-256 */
static int find_asset(const char *json, const char *end, const char *file, char *url, size_t max, char digest[65])
{
    char name[112] = "\"name\":\"";
    const char *asset, *next;
    add(add(name, sizeof name, file), sizeof name, "\"");
    asset = find(json, end, name);
    if (!asset) return 0;
    next = find(asset + 1, end, "\"browser_download_url\":");      /* last field of this asset */
    if (!next) return 0;
    next = find(next, end, "}");
    if (!next) return 0;
    if (!json_string(asset, next, "digest", name, sizeof name) || !mem_eq(name, "sha256:", 7) || str_len(name) != 71)
        return 0;
    digest[0] = 0;
    add(digest, 65, name + 7);
    return json_string(asset, next, "browser_download_url", url, max) && mem_eq(url, "https://", 8);
}

/* The first release in json (GET /releases?per_page=1, or /releases/tags/x) and its zip for mode "pal"/"ntsc" */
static int parse_release(const char *json, size_t length, const char *mode, struct release *r)
{
    const char *end = json + length;
    if (!json_string(json, end, "tag_name", r->tag, sizeof r->tag) || r->tag[0] != 'v' || !r->tag[1]) return 0;
    r->version[0] = 0;
    add(r->version, sizeof r->version, r->tag + 1);
    r->zip[0] = 0;
    add(add(add(add(add(r->zip, sizeof r->zip, "AmiPi603-"), sizeof r->zip, r->version), sizeof r->zip, "-"),
        sizeof r->zip, mode), sizeof r->zip, ".zip");
    if (!find_asset(json, end, "AmiPi603.req", r->req_url, sizeof r->req_url, r->req_digest)) r->req_url[0] = 0;
    return find_asset(json, end, r->zip, r->url, sizeof r->url, r->digest);
}

/* ------------------------------------------------------------------ the programs and their versions */

/* The list comes from the release: "program <name> <version> <installed file>" lines of AmiPi603.req, so a release
   can bring a program this updater has not heard of. The name is the file name in the release; the installed file is
   only read here (for its version), the release's own script does the installing. Until a release is read, the list
   is the one below. */
enum { PROGRAMS = 12, ALL_PROGRAMS = (1 << PROGRAMS) - 1 };

/* "1.10" as 0x0001000a; 0 if it is not major.minor */
static uint32_t program_number(const char *text)
{
    uint32_t part[2] = { 0, 0 };
    for (int i = 0; i < 2; i++) {
        uint32_t digits = 0;
        while (*text >= '0' && *text <= '9' && digits < 4) { part[i] = part[i] * 10 + (*text++ - '0'); digits++; }
        if (!digits || (!i && *text++ != '.')) return 0;
    }
    return *text ? 0 : part[0] << 16 | part[1];
}

/* The "1.2" of a program file's "$VER: Name 1.2 (date)"; 0 and "" if the file has none */
static int file_version(const uint8_t *data, size_t n, char *out, size_t max)
{
    const char *p = (const char *)data, *end = p + n;
    while ((p = find(p, end, "$VER: "))) {
        const char *s = p += 6;
        size_t k = 0;
        while (s < end && (uint8_t)*s > ' ') s++;                 /* the name */
        if (s < end && *s == ' ') s++;
        while (s < end && (uint8_t)*s > ' ' && k + 1 < max) out[k++] = *s++;
        out[k] = 0;
        if (program_number(out)) return 1;
    }
    out[0] = 0;
    return 0;
}

/* A word of a "program" line: letters, digits and . _ - (and : / in a path); 0 if it has anything else or does not fit */
static int program_word(const char **at, const char *end, char *out, size_t max, int path)
{
    const char *p = *at;
    size_t k = 0;
    while (p < end && *p == ' ') p++;
    while (p < end && (uint8_t)*p > ' ') {
        const char c = *p++;
        const int fine = (c >= '0' && c <= '9') || ((c | 32) >= 'a' && (c | 32) <= 'z') || c == '.' || c == '_' || c == '-'
                         || (path && (c == ':' || c == '/'));
        if (!fine || k + 1 >= max) return 0;
        out[k++] = c;
    }
    out[k] = 0;
    *at = p;
    return k != 0;
}

/* The "program <name> <version> <installed file>" lines of AmiPi603.req, at most PROGRAMS of them; a line that is not
   exactly that is left out. Returns how many. */
static int parse_programs(const char *text, size_t length, char name[PROGRAMS][32], char version[PROGRAMS][16], char path[PROGRAMS][64])
{
    const char *end = text + length;
    int count = 0;
    while (text < end && count < PROGRAMS) {
        const char *line = text, *stop;
        while (text < end && *text != '\n') text++;
        stop = text;
        if (text < end) text++;
        if (stop > line && stop[-1] == '\r') stop--;
        if (stop - line < 8 || !mem_eq(line, "program ", 8)) continue;
        line += 8;
        if (program_word(&line, stop, name[count], 32, 0) && program_word(&line, stop, version[count], 16, 0)
            && program_number(version[count]) && program_word(&line, stop, path[count], 64, 1) && line == stop)
            count++;
    }
    return count;
}

/* The programs to tick: those the release has newer than what is installed (or that are not installed) */
static unsigned newer_programs(int count, char have[PROGRAMS][16], char there[PROGRAMS][16])
{
    unsigned mask = 0;
    for (int i = 0; i < count; i++) if (program_number(there[i]) > program_number(have[i])) mask |= 1u << i;
    return mask;
}

/* ------------------------------------------------------------------ what the parts need from each other */

enum { P_FIRMWARE = 1, P_DRIVERS = 2, P_APPS = 4 };

/* "v0.3.1" or "0.3.1" as 0x000301; 0 if it is not a version ("unknown") */
static uint32_t version_number(const char *text)
{
    uint32_t value = 0;
    if (*text == 'v') text++;
    for (int part = 0; part < 3; part++) {
        uint32_t n = 0, digits = 0;
        while (*text >= '0' && *text <= '9' && digits < 3) { n = n * 10 + (*text++ - '0'); digits++; }
        if (!digits || n > 255) return 0;
        if (part < 2) { if (*text++ != '.') return 0; }
        value = value << 8 | n;
    }
    return *text == 0 || *text == '\n' || *text == '\r' || *text == ' ' || *text == '-' ? value : 0;
}

/* AmiPi603.req of a release: the oldest version of the other part that each part works with (0: any) */
struct needs { uint32_t apps_drivers, drivers_firmware, firmware_drivers; };

static void parse_needs(const char *text, size_t length, struct needs *needs)
{
    static const char *const keys[3] = { "apps needs drivers ", "drivers needs firmware ", "firmware needs drivers " };
    uint32_t *const values[3] = { &needs->apps_drivers, &needs->drivers_firmware, &needs->firmware_drivers };
    const char *end = text + length;
    needs->apps_drivers = needs->drivers_firmware = needs->firmware_drivers = 0;
    while (text < end) {
        const char *line = text;
        char number[16] = "";
        while (text < end && *text != '\n') text++;
        for (int i = 0; i < 3; i++) {
            const size_t n = str_len(keys[i]);
            if ((size_t)(text - line) > n && mem_eq(line, keys[i], n)) {
                for (size_t k = 0; k + 1 < sizeof number && line + n + k < text; k++) { number[k] = line[n + k]; number[k + 1] = 0; }
                *values[i] = version_number(number);
            }
        }
        if (text < end) text++;
    }
}

/* The parts to update besides the ones asked for (wanted, P_ bits), so that what is installed afterwards
   works together. firmware/drivers: the versions installed now, 0 if not known; a part that is updated has
   the version of the release, which satisfies the release's own needs. Drivers of an unknown version are
   taken to be as old as the firmware: a card is made from one release. */
static unsigned also_needed(unsigned wanted, const struct needs *needs, uint32_t firmware, uint32_t drivers)
{
    unsigned parts = wanted;
    if (!drivers) drivers = firmware;
    for (int pass = 0; pass < 2; pass++) {
        if ((parts & P_APPS) && !(parts & P_DRIVERS) && drivers < needs->apps_drivers) parts |= P_DRIVERS;
        if ((parts & P_FIRMWARE) && !(parts & P_DRIVERS) && drivers < needs->firmware_drivers) parts |= P_DRIVERS;
        if ((parts & P_DRIVERS) && !(parts & P_FIRMWARE) && firmware < needs->drivers_firmware) parts |= P_FIRMWARE;
    }
    return parts & ~wanted;
}

/* ------------------------------------------------------------------ the boot ROM with a new minirom */

/* Same Kickstart (first 512 KB) and Wi-Fi files (after 1 MB), the new minirom in between. 0 if old or minirom
   do not look like AmiPi603 files. out must hold old_size bytes. */
static int new_rom(const uint8_t *old, size_t old_size, const uint8_t *mini, size_t mini_size, uint8_t *out)
{
    if (old_size < ROM_SIZE + 16 || !mem_eq(old + ROM_SIZE, "AP603WF1", 8)) return 0;
    if (mini_size < 2 || mini_size >= KICK_SIZE || mini[0] != 0x11 || mini[1] != 0x11) return 0;
    mem_copy(out, old, old_size);
    mem_copy(out + KICK_SIZE, mini, mini_size);
    for (size_t i = KICK_SIZE + mini_size; i < ROM_SIZE; i++) out[i] = 0xff;
    return 1;
}

/* ------------------------------------------------------------------ HTTP */

/* https://host/path: host into host, the path (from its '/') returned; NULL if not https or too long */
static const char *split_url(const char *url, char *host, size_t max)
{
    const char *p = url + 8;
    size_t n = 0;
    if (!mem_eq(url, "https://", 8)) return NULL;
    while (*p && *p != '/' && *p != ':') { if (n + 1 >= max) return NULL; host[n++] = *p++; }
    host[n] = 0;
    return n && *p == '/' ? p : NULL;
}

/* Status, Location and where the body starts, from a reply of n bytes; 0 if the header is not complete */
static int http_header(const char *reply, size_t n, int *status, char *location, size_t max, size_t *body)
{
    const char *end = reply + n, *stop = find(reply, end, "\r\n\r\n"), *p;
    if (!stop || n < 12 || !mem_eq(reply, "HTTP/1.", 7)) return 0;
    *status = (reply[9] - '0') * 100 + (reply[10] - '0') * 10 + (reply[11] - '0');
    *body = stop + 4 - reply;
    location[0] = 0;
    for (p = reply; p && p < stop; p = find(p, stop, "\r\n")) {
        if (*p == '\r') p += 2;
        if ((p[0] == 'L' || p[0] == 'l') && mem_eq(p + 1, "ocation: ", 9)) {
            size_t k = 0;
            for (p += 10; p < stop && *p != '\r' && k + 1 < max; ) location[k++] = *p++;
            location[k] = 0;
        }
        if (p < stop && *p != '\r') p++;
    }
    return 1;
}

/* Why a file written to the card did not read back as written, and what to do: read = 0 (could not be read),
   else wrote and got bytes, the contents differing when the sizes agree. The old file is still in place. */
static char *readback_text(char *out, size_t max, const char *name, int read, uint32_t wrote, uint32_t got)
{
    out[0] = 0;
    add(add(out, max, name), max, read ? wrote != got ? ": wrote " : " reads back with other contents"
                                       : " cannot be read back");
    if (read && wrote != got) {
        add(add_num(out, max, wrote), max, " bytes, read back ");
        add(add_num(out, max, got), max, ".\nThe card's boot partition is probably full: delete old .prev files and "
            "other copies of the firmware there, then update again.");
    } else {
        add(out, max, ".\nThe card may be failing: update again, and if this repeats, make a new card.");
    }
    return add(out, max, "\nNothing was replaced: the installed file is unchanged.");
}

#ifdef UPDATE_TEST
/* ------------------------------------------------------------------ host test */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int failed;
#define CHECK(what, cond) do { if (!(cond)) { printf("FAIL: %s\n", what); failed = 1; } } while (0)
int main(int argc, char **argv)
{
    char hex[65], host[64], loc[256];
    struct release r;
    int status;
    size_t body;
    sha_of((const uint8_t *)"abc", 3, hex);
    CHECK("sha abc", !strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    sha_of((const uint8_t *)"", 0, hex);
    CHECK("sha empty", !strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    {
        static uint8_t million[1000000];
        memset(million, 'a', sizeof million);
        sha_of(million, sizeof million, hex);
        CHECK("sha million a", !strcmp(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    }
    if (argc > 1) {                       /* a real API answer and the zip it names */
        FILE *f = fopen(argv[1], "rb");
        static char json[1 << 20];
        size_t n = f ? fread(json, 1, sizeof json, f) : 0;
        if (f) fclose(f);
        CHECK("parse real release", parse_release(json, n, "pal", &r));
        printf("tag %s zip %s digest %s\nurl %s\n", r.tag, r.zip, r.digest, r.url);
        if (argc > 2) {
            static uint8_t zip[16 << 20];
            f = fopen(argv[2], "rb");
            n = f ? fread(zip, 1, sizeof zip, f) : 0;
            if (f) fclose(f);
            sha_of(zip, n, hex);
            CHECK("zip digest matches the API", !strcmp(hex, r.digest));
        }
    }
    {
        const char *j = "[{\"tag_name\":\"v0.2.6\",\"assets\":[{\"name\":\"AmiPi603-0.2.6-ntsc.zip\",\"digest\":\"sha256:"
            "1111111111111111111111111111111111111111111111111111111111111111\",\"browser_download_url\":\"https://x/n\"},"
            "{\"name\":\"AmiPi603-0.2.6-pal.zip\",\"uploader\":{\"login\":\"a\"},\"digest\":\"sha256:"
            "2222222222222222222222222222222222222222222222222222222222222222\",\"size\":5,\"browser_download_url\":"
            "\"https://github.com/itk80/AmiPi603/releases/download/v0.2.6/AmiPi603-0.2.6-pal.zip\"}]}]";
        CHECK("parse pal", parse_release(j, strlen(j), "pal", &r) && !strcmp(r.version, "0.2.6")
              && r.digest[0] == '2' && !strcmp(r.zip, "AmiPi603-0.2.6-pal.zip") && strstr(r.url, "pal.zip"));
        CHECK("parse ntsc", parse_release(j, strlen(j), "ntsc", &r) && r.digest[0] == '1' && !strcmp(r.url, "https://x/n"));
        const char *no_digest = "[{\"tag_name\":\"v0.2.6\",\"assets\":[{\"name\":\"AmiPi603-0.2.6-pal.zip\","
            "\"digest\":null,\"browser_download_url\":\"https://x/p\"}]}]";
        CHECK("asset without a digest refused", !parse_release(no_digest, strlen(no_digest), "pal", &r));
        CHECK("missing asset refused", !parse_release(j, strlen(j), "secam", &r));
        CHECK("not a release refused", !parse_release("{\"message\":\"Not Found\"}", 23, "pal", &r));
    }
    {
        static uint8_t old[ROM_SIZE + 64], out[ROM_SIZE + 64];
        uint8_t mini[300];
        for (size_t i = 0; i < sizeof old; i++) old[i] = (uint8_t)(i * 7);
        memcpy(old + ROM_SIZE, "AP603WF1", 8);
        memset(mini, 0x22, sizeof mini); mini[0] = mini[1] = 0x11;
        CHECK("rom rebuilt", new_rom(old, sizeof old, mini, sizeof mini, out));
        CHECK("kickstart kept", !memcmp(out, old, KICK_SIZE));
        CHECK("minirom placed", !memcmp(out + KICK_SIZE, mini, sizeof mini) && out[KICK_SIZE + 300] == 0xff
              && out[ROM_SIZE - 1] == 0xff);
        CHECK("wifi files kept", !memcmp(out + ROM_SIZE, old + ROM_SIZE, 64));
        mini[0] = 0;
        CHECK("bad minirom refused", !new_rom(old, sizeof old, mini, sizeof mini, out));
        mini[0] = 0x11; old[ROM_SIZE] = 'X';
        CHECK("rom without wifi container refused", !new_rom(old, sizeof old, mini, sizeof mini, out));
    }
    CHECK("url split", split_url("https://api.github.com/repos/x?y=1", host, sizeof host)
          && !strcmp(host, "api.github.com") && !strcmp(split_url("https://api.github.com/repos/x?y=1", host, sizeof host), "/repos/x?y=1"));
    CHECK("http refused", !split_url("http://a/b", host, sizeof host));
    host[0] = 0;
    {
        char why[400];
        CHECK("read back: short", strstr(readback_text(why, sizeof why, "rom.new", 1, 524288, 4096), "rom.new: wrote 524288 bytes, read back 4096.")
              && strstr(why, "probably full") && strstr(why, "unchanged"));
        CHECK("read back: contents", strstr(readback_text(why, sizeof why, "rom.new", 1, 8, 8), "other contents") && strstr(why, "failing"));
        CHECK("read back: unreadable", strstr(readback_text(why, sizeof why, "rom.new", 0, 8, 0), "cannot be read back") && !strstr(why, "full"));
    }
    CHECK("number text", !strcmp(add_num(add(host, sizeof host, "n="), sizeof host, 258047), "n=258047"));
    {
        const char *h = "HTTP/1.1 302 Found\r\nServer: x\r\nLocation: https://release-assets.githubusercontent.com/a?b=c\r\n\r\nbody";
        CHECK("redirect", http_header(h, strlen(h), &status, loc, sizeof loc, &body) && status == 302
              && !strcmp(loc, "https://release-assets.githubusercontent.com/a?b=c") && !strcmp(h + body, "body"));
        CHECK("incomplete header", !http_header(h, 30, &status, loc, sizeof loc, &body));
        const char *ok = "HTTP/1.0 200 OK\r\nContent-Type: a\r\n\r\nX";
        CHECK("200", http_header(ok, strlen(ok), &status, loc, sizeof loc, &body) && status == 200 && !loc[0] && ok[body] == 'X');
    }
    {
        struct needs n;
        const char *req = "; comment\napps needs drivers 0.3.1\ndrivers needs firmware 0.3.0\r\nfirmware needs drivers 0.2.6\nother line\n";
        CHECK("versions", version_number("v0.3.1") == 0x000301 && version_number("0.2.10") == 0x00020a
              && version_number("1.0.0\n") == 0x010000 && !version_number("unknown") && !version_number("0.3")
              && !version_number("0.3.1x") && !version_number("") && !version_number("0.300.1"));
        parse_needs(req, strlen(req), &n);
        CHECK("needs read", n.apps_drivers == 0x000301 && n.drivers_firmware == 0x000300 && n.firmware_drivers == 0x000206);
        parse_needs("apps needs drivers", 18, &n);
        CHECK("cut file needs nothing", !n.apps_drivers && !n.drivers_firmware && !n.firmware_drivers);
        parse_needs(req, strlen(req), &n);
        CHECK("all current: nothing more", !also_needed(P_APPS, &n, 0x000301, 0x000301) && !also_needed(P_DRIVERS, &n, 0x000300, 0x000300)
              && !also_needed(P_FIRMWARE, &n, 0x000300, 0x000206));
        CHECK("programs need newer drivers", also_needed(P_APPS, &n, 0x000300, 0x000300) == P_DRIVERS);
        CHECK("programs need drivers, drivers need firmware", also_needed(P_APPS, &n, 0x000207, 0x000207) == (P_DRIVERS | P_FIRMWARE));
        CHECK("drivers need newer firmware", also_needed(P_DRIVERS, &n, 0x000207, 0x000300) == P_FIRMWARE);
        CHECK("firmware needs newer drivers", also_needed(P_FIRMWARE, &n, 0x000300, 0x000205) == P_DRIVERS);
        CHECK("unknown drivers count as the firmware's", !also_needed(P_FIRMWARE, &n, 0x000300, 0)
              && also_needed(P_APPS, &n, 0x000300, 0) == P_DRIVERS && !also_needed(P_APPS, &n, 0x000301, 0));
        CHECK("nothing known: everything", also_needed(P_APPS, &n, 0, 0) == (P_DRIVERS | P_FIRMWARE));
        CHECK("asked for all: nothing more", !also_needed(P_APPS | P_DRIVERS | P_FIRMWARE, &n, 0, 0));
        memset(&n, 0, sizeof n);
        CHECK("release without needs", !also_needed(P_APPS, &n, 0, 0));
    }
    {
        static const char file[] = "junk $VER: \0 more $VER: PiWiFi 1.10 (22.12.2026)\0 tail", none[] = "no version $VER: x";
        static const char req[] = "; note\napps needs drivers 0.3.1\nprogram PiWiFi 1.10 SYS:Utilities/PiWiFi\nprogram PiMon 2.0 SYS:C/PiMon\r\n"
                                  "program Old 3.0\nprogram wifistatus one SYS:C/wifistatus\nprogram Bad 1.0 SYS:C/a b\n"
                                  "program Worse 1.0 SYS:C/#?\nprogram New-Tool 1.2 Work:Tools/New-Tool";
        const char *j = "[{\"tag_name\":\"v0.3.1\",\"assets\":[{\"name\":\"AmiPi603-0.3.1-pal.zip\",\"digest\":\"sha256:"
            "1111111111111111111111111111111111111111111111111111111111111111\",\"browser_download_url\":\"https://x/p\"},"
            "{\"name\":\"AmiPi603.req\",\"digest\":\"sha256:"
            "2222222222222222222222222222222222222222222222222222222222222222\",\"browser_download_url\":\"https://x/r\"}]}]";
        char v[16], names[PROGRAMS][32], there[PROGRAMS][16], paths[PROGRAMS][64], have[PROGRAMS][16] = { "1.9", "", "1.2" };
        char many[PROGRAMS * 24 + 64] = "";
        for (int i = 0; i < PROGRAMS + 2; i++) strcat(many, "program P 1.0 SYS:C/P\n");
        CHECK("program versions", program_number("1.10") == 0x1000a && program_number("1.9") < program_number("1.10")
              && !program_number("1") && !program_number("1.") && !program_number("1.2.3") && !program_number("") && !program_number("v1.2"));
        CHECK("version in a file", file_version((const uint8_t *)file, sizeof file, v, sizeof v) && !strcmp(v, "1.10"));
        CHECK("file without a version", !file_version((const uint8_t *)none, sizeof none - 1, v, sizeof v) && !v[0]);
        CHECK("programs of a release: the list is the release's, odd lines are left out",
              parse_programs(req, sizeof req - 1, names, there, paths) == 3
              && !strcmp(names[0], "PiWiFi") && !strcmp(there[0], "1.10") && !strcmp(paths[0], "SYS:Utilities/PiWiFi")
              && !strcmp(names[1], "PiMon") && !strcmp(there[1], "2.0") && !strcmp(paths[1], "SYS:C/PiMon")
              && !strcmp(names[2], "New-Tool") && !strcmp(there[2], "1.2") && !strcmp(paths[2], "Work:Tools/New-Tool"));
        CHECK("newer: PiWiFi and PiMon (not installed), not the one that is current", newer_programs(3, have, there) == 3);
        CHECK("no more programs than the table holds", parse_programs(many, strlen(many), names, there, paths) == PROGRAMS);
        CHECK("release with the needs file", parse_release(j, strlen(j), "pal", &r) && !strcmp(r.req_url, "https://x/r")
              && r.req_digest[0] == '2' && !strcmp(r.url, "https://x/p") && r.digest[0] == '1');
    }
    puts(failed ? "FAIL" : "PASS AmiPi603Update: SHA-256, release parsing, boot ROM rebuild, URL, HTTP header, needs of the parts, program versions");
    return failed;
}

#else
/* ------------------------------------------------------------------ AmigaOS 4.1 */
#include <exec/exec.h>
#include <dos/dos.h>
#include <dos/dostags.h>
#include <dos/rdargs.h>
#include <workbench/startup.h>
#include <intuition/intuition.h>
#include <intuition/gadgetclass.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/gadtools.h>
#include <proto/graphics.h>
#include <libraries/gadtools.h>
#include <proto/bsdsocket.h>
#include <proto/amisslmaster.h>
#include <proto/amissl.h>
#include <libraries/amisslmaster.h>
#include <amissl/tags.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <openssl/ssl.h>

struct ExecIFace *IExec;
struct DOSIFace *IDOS;
struct IntuitionIFace *IIntuition;
struct GadToolsIFace *IGadTools;
struct GraphicsIFace *IGraphics;
struct SocketIFace *ISocket;
struct AmiSSLMasterIFace *IAmiSSLMaster;
struct AmiSSLIFace *IAmiSSL;
static int socket_errno;
static BPTR out, nil;               /* progress: the Shell (0 with the window); NIL: for the commands it runs */
static SSL_CTX *tls;

static const char version[] __attribute__((used)) = VERSION_TAG;

#define WORK    "T:AmiPi603Update"
#define BOOT    "AMIPI603:"
#define DOSTYPE "0x4D534800"        /* CrossDOS, MS-DOS hard disk partition (FAT12/16/32) */

void *memcpy(void *d, const void *s, size_t n) { mem_copy(d, s, n); return d; }
void *memset(void *d, int c, size_t n) { uint8_t *p = d; while (n--) *p++ = c; return d; }

static void say(const char *a, const char *b);

/* The interfaces' ...Tags() varargs calls need the AmigaOS calling convention this compiler does not have:
   only the ...TagList() forms are used. */
static void *alloc(size_t n)
{
    struct TagItem tags[] = { { AVT_Type, MEMF_PRIVATE }, { TAG_DONE, 0 } };
    return IExec->AllocVecTagList(IExec, n, tags);
}
static int32 shell(const char *cmd)
{
    struct TagItem tags[] = { { SYS_Output, out ? out : nil }, { TAG_DONE, 0 } };
    return IDOS->SystemTagList(IDOS, cmd, tags);
}

/* A requester; returns the number of the button (the last one is 0) */
static int ask(const char *text, const char *buttons)
{
    struct EasyStruct es = { sizeof(struct EasyStruct), 0, (STRPTR)"AmiPi603Update", (STRPTR)text, (STRPTR)buttons, 0, 0 };
    return IIntuition->EasyRequestArgs(IIntuition, NULL, &es, NULL, NULL);
}

/* ---- network */

static int net_open(void)
{
    struct Library *socket_base = IExec->OpenLibrary(IExec, "bsdsocket.library", 4);
    struct Library *master;
    struct TagItem tags[] = { { AmiSSL_UsesOpenSSLStructs, FALSE }, { AmiSSL_GetIAmiSSL, (uint32)&IAmiSSL },
                              { AmiSSL_ISocket, 0 }, { AmiSSL_ErrNoPtr, (uint32)&socket_errno }, { TAG_DONE, 0 } };
    if (!socket_base || !(ISocket = (struct SocketIFace *)IExec->GetInterface(IExec, socket_base, "main", 1, NULL))) {
        say("No TCP/IP stack (bsdsocket.library): is the network up?", NULL);
        return 0;
    }
    tags[2].ti_Data = (uint32)ISocket;
    master = IExec->OpenLibrary(IExec, "amisslmaster.library", AMISSLMASTER_MIN_VERSION);
    if (!master || !(IAmiSSLMaster = (struct AmiSSLMasterIFace *)IExec->GetInterface(IExec, master, "main", 1, NULL))
        || IAmiSSLMaster->OpenAmiSSLTagList(IAmiSSLMaster, AMISSL_CURRENT_VERSION, tags)) {
        say("AmiSSL 5.25 or newer is needed (amisslmaster.library).", NULL);
        return 0;
    }
    tls = IAmiSSL->SSL_CTX_new(IAmiSSL, IAmiSSL->TLS_client_method(IAmiSSL));
    if (!tls || !IAmiSSL->SSL_CTX_set_default_verify_paths(IAmiSSL, tls)) {
        say("AmiSSL has no certificates (AmiSSL:Certs).", NULL);
        return 0;
    }
    IAmiSSL->SSL_CTX_set_verify(IAmiSSL, tls, SSL_VERIFY_PEER, NULL);
    return 1;
}

/* GET url over TLS with the host's certificate checked, following up to 5 redirects. The body in a new buffer
   (FreeVec it) and its length, or NULL. */
static uint8_t *fetch(const char *url, size_t *length, const char *accept)
{
    char host[128], location[1024], request[1400];
    const char *path;
    int status;
    size_t used, size, body;
    for (int hop = 0; hop < 6; hop++) {
        struct hostent *he;
        struct sockaddr_in addr;
        uint8_t *buf;
        SSL *ssl;
        long s;
        int n;
        if (!(path = split_url(url, host, sizeof host))) return NULL;
        /* right after the system starts the name server may not be known yet */
        for (int tries = 0; !(he = ISocket->gethostbyname(ISocket, (STRPTR)host)) && tries < 20; tries++) IDOS->Delay(IDOS, 50);
        if (!he) { say("Cannot resolve ", host); return NULL; }
        memset(&addr, 0, sizeof addr);
        addr.sin_len = sizeof addr;
        addr.sin_family = AF_INET;
        addr.sin_port = 443;
        mem_copy(&addr.sin_addr, he->h_addr_list[0], 4);
        if ((s = ISocket->socket(ISocket, AF_INET, SOCK_STREAM, 0)) < 0) return NULL;
        if (ISocket->connect(ISocket, s, (struct sockaddr *)&addr, sizeof addr) < 0) {
            say("Cannot connect to ", host);
            ISocket->CloseSocket(ISocket, s);
            return NULL;
        }
        ssl = IAmiSSL->SSL_new(IAmiSSL, tls);
        IAmiSSL->SSL_set_fd(IAmiSSL, ssl, s);
        IAmiSSL->SSL_ctrl(IAmiSSL, ssl, SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name, host);
        IAmiSSL->SSL_set1_host(IAmiSSL, ssl, host);
        if (IAmiSSL->SSL_connect(IAmiSSL, ssl) != 1) {
            say("TLS failed or the certificate is not valid for ", host);
            IAmiSSL->SSL_free(IAmiSSL, ssl); ISocket->CloseSocket(ISocket, s);
            return NULL;
        }
        request[0] = 0;
        add(add(add(add(add(add(add(request, sizeof request, "GET "), sizeof request, path), sizeof request,
            " HTTP/1.0\r\nHost: "), sizeof request, host), sizeof request, "\r\nUser-Agent: AmiPi603Update/1.0\r\nAccept: "),
            sizeof request, accept), sizeof request, "\r\nConnection: close\r\n\r\n");
        IAmiSSL->SSL_write(IAmiSSL, ssl, request, str_len(request));
        size = 65536; used = 0;
        buf = alloc(size);
        while (buf && (n = IAmiSSL->SSL_read(IAmiSSL, ssl, buf + used, size - used)) > 0) {
            used += n;
            if (used == size) {
                uint8_t *bigger = size < (32u << 20) ? alloc(size * 2) : NULL;
                if (bigger) mem_copy(bigger, buf, used);
                IExec->FreeVec(IExec, buf);
                buf = bigger; size *= 2;
            }
        }
        IAmiSSL->SSL_shutdown(IAmiSSL, ssl); IAmiSSL->SSL_free(IAmiSSL, ssl); ISocket->CloseSocket(ISocket, s);
        if (!buf) { say("Out of memory", NULL); return NULL; }
        if (!http_header((char *)buf, used, &status, location, sizeof location, &body)) {
            IExec->FreeVec(IExec, buf); say("No HTTP answer from ", host); return NULL;
        }
        if (status >= 301 && status <= 308 && location[0]) {
            IExec->FreeVec(IExec, buf);
            mem_copy(request, location, str_len(location) + 1);
            url = request;
            continue;
        }
        if (status != 200) {
            char t[16] = "";
            IExec->FreeVec(IExec, buf);
            say("The server answered ", add_num(t, sizeof t, status));
            return NULL;
        }
        *length = used - body;
        mem_copy(buf, buf + body, *length);
        return buf;
    }
    return NULL;
}

/* ---- files */

static int save(const char *name, const uint8_t *data, size_t n)
{
    BPTR f = IDOS->Open(IDOS, name, MODE_NEWFILE);
    int ok = f && IDOS->Write(IDOS, f, data, n) == (int32)n;
    if (f) ok = IDOS->Close(IDOS, f) && ok;
    return ok;
}
/* The whole file in a new buffer (FreeVec it), or NULL */
static uint8_t *load(const char *name, size_t *n)
{
    BPTR f = IDOS->Open(IDOS, name, MODE_OLDFILE);
    int64 size = f ? IDOS->GetFileSize(IDOS, f) : -1;
    uint8_t *data = size >= 0 && size < (64 << 20) ? alloc(size + 1) : NULL;
    if (data && IDOS->Read(IDOS, f, data, size) != size) { IExec->FreeVec(IExec, data); data = NULL; }
    if (f) IDOS->Close(IDOS, f);
    if (data) { data[size] = 0; *n = size; }
    return data;
}
static int exists(const char *name)
{
    BPTR l = IDOS->Lock(IDOS, name, SHARED_LOCK);
    if (l) IDOS->UnLock(IDOS, l);
    return l != 0;
}
/* name.new, read back and compared; then name -> name.prev, name.new -> name. The old file stays until the
   new one is known good. */
static int replace(const char *name, const uint8_t *data, size_t n)
{
    char fresh[96] = "", prev[96] = "", want[65], got[65];
    uint8_t *back;
    size_t m = 0;
    add(add(fresh, sizeof fresh, name), sizeof fresh, ".new");
    add(add(prev, sizeof prev, name), sizeof prev, ".prev");
    sha_of(data, n, want);
    if (!save(fresh, data, n)) { say("Cannot write ", fresh); return 0; }
    back = load(fresh, &m);
    if (back) { sha_of(back, m, got); IExec->FreeVec(IExec, back); }
    if (!back || m != n || !mem_eq(want, got, 64)) {
        char why[400];
        say("Not installed: ", name);
        ask(readback_text(why, sizeof why, fresh, back != NULL, n, m), "OK");   /* several lines: a requester */
        IDOS->Delete(IDOS, fresh);
        return 0;
    }
    IDOS->Delete(IDOS, prev);
    if (exists(name) && !IDOS->Rename(IDOS, name, prev)) { say("Cannot rename ", name); return 0; }
    if (!IDOS->Rename(IDOS, fresh, name)) { say("Cannot rename ", fresh); return 0; }
    return 1;
}

/* ---- the card's boot partition */

static int boot_mounted(void)
{
    struct DosList *dl = IDOS->LockDosList(IDOS, LDF_DEVICES | LDF_READ);
    int found = IDOS->FindDosEntry(IDOS, dl, "AMIPI603", LDF_DEVICES) != NULL;
    IDOS->UnLockDosList(IDOS, LDF_DEVICES | LDF_READ);
    return found;
}
static int boot_mount(void)
{
    volatile uint32_t *port = (volatile uint32_t *)0x00f70000;
    char entry[512] = "", cmd[64] = "Mount " WORK "/AMIPI603";
    uint32_t sectors;
    if (boot_mounted()) return 1;
    if (port[0x14 / 4] != 0x41505344 || !(port[0x24 / 4] & 4) || !(sectors = port[0x48 / 4])) {
        say("This firmware does not give AmigaOS the card's boot partition (AmiPi603 0.2.6 or newer needed).", NULL);
        return 0;
    }
    add(entry, sizeof entry, "Device = amigappc-sd.device\nUnit = 1\nFlags = 0\nSurfaces = 1\nBlocksPerTrack = 1\n"
        "SectorSize = 512\nReserved = 0\nLowCyl = 0\nHighCyl = ");
    add_num(entry, sizeof entry, sectors - 1);
    add(entry, sizeof entry, "\nFileSystem = L:CrossDOSFileSystem\nStackSize = 16384\nPriority = 5\nGlobVec = -1\n"
        "DosType = " DOSTYPE "\nBuffers = 32\nBufMemType = 0\nMount = 1\n");
    if (!save(WORK "/AMIPI603", (uint8_t *)entry, str_len(entry))) return 0;
    shell(cmd);
    for (int i = 0; i < 50 && !boot_mounted(); i++) IDOS->Delay(IDOS, 5);
    if (!boot_mounted() || !exists(BOOT)) {
        say("The boot partition did not mount (amigappc-sd.device 1.6 or newer needed: update the drivers first, "
            "then switch the Amiga off and on).", NULL);
        return 0;
    }
    return 1;
}

static int update_firmware(const char *dir, const char *tag)
{
    static const char *const needed[] = { BOOT "config.txt", BOOT "AmiPi603.img", BOOT "rom-bppc.bin",
                                          BOOT "overlays/emu68.dtbo" };
    char path[160];
    uint8_t *img, *dtbo, *mini, *rom, *fresh;
    size_t img_n = 0, dtbo_n = 0, mini_n = 0, rom_n = 0;
    int ok = 0;
    if (!boot_mount()) return 0;
    for (unsigned i = 0; i < 4; i++)
        if (!exists(needed[i])) { say("Not an AmiPi603 boot partition, missing ", needed[i]); return 0; }
    if (!exists(BOOT "start4.elf")) {
        say("This card does not start the Pi (no start4.elf: network boot?). Firmware left alone.", NULL);
        return 0;
    }
    path[0] = 0; img = load(add(add(path, sizeof path, dir), sizeof path, "/AmiPi603.img"), &img_n);
    path[0] = 0; dtbo = load(add(add(path, sizeof path, dir), sizeof path, "/emu68.dtbo"), &dtbo_n);
    path[0] = 0; mini = load(add(add(path, sizeof path, dir), sizeof path, "/minirom.bin"), &mini_n);
    rom = load(BOOT "rom-bppc.bin", &rom_n);
    fresh = rom ? alloc(rom_n) : NULL;
    if (!img || !dtbo || !mini || !rom || !fresh) say("Cannot read the new or the old firmware files.", NULL);
    else if (!new_rom(rom, rom_n, mini, mini_n, fresh)) say("rom-bppc.bin or minirom.bin is not an AmiPi603 file.", NULL);
    else {
        say("Writing AmiPi603.img ...", NULL);
        ok = replace(BOOT "AmiPi603.img", img, img_n);
        if (ok) { say("Writing overlays/emu68.dtbo ...", NULL); ok = replace(BOOT "overlays/emu68.dtbo", dtbo, dtbo_n); }
        if (ok) { say("Writing rom-bppc.bin (Kickstart and Wi-Fi files kept) ...", NULL); ok = replace(BOOT "rom-bppc.bin", fresh, rom_n); }
        /* One card for the Pi 4 and the Pi 5 (0.3.0 on): the Pi 5 kernel too, when the card and the release have it */
        path[0] = 0; add(add(path, sizeof path, dir), sizeof path, "/AmiPi603-pi5.img");
        if (ok && exists(path) && exists(BOOT "AmiPi603-pi5.img")) {
            size_t pi5_n = 0;
            uint8_t *pi5 = load(path, &pi5_n);
            say("Writing AmiPi603-pi5.img ...", NULL);
            ok = pi5 && replace(BOOT "AmiPi603-pi5.img", pi5, pi5_n);
            IExec->FreeVec(IExec, pi5);
        }
        if (ok) ok = save(BOOT "AmiPi603.ver", (const uint8_t *)tag, str_len(tag));
        IDOS->FlushVolume(IDOS, BOOT);
    }
    IExec->FreeVec(IExec, img); IExec->FreeVec(IExec, dtbo); IExec->FreeVec(IExec, mini); IExec->FreeVec(IExec, rom); IExec->FreeVec(IExec, fresh);
    return ok;
}

/* The release's own script installs the drivers, the programs or both. A release without AmiPi603.req
   (before 0.3.1) has one script for everything, without PART. */
static int update_system(const char *dir, const char *tag, int drv, int app, int parted)
{
    BPTR lock = IDOS->Lock(IDOS, dir, SHARED_LOCK), old;
    int32 rc;
    if (!lock) return 0;
    old = IDOS->SetCurrentDir(IDOS, lock);
    rc = shell(!parted || (drv && app) ? "Execute Update-AmiPi603" : drv ? "Execute Update-AmiPi603 PART=DRIVERS"
                                                                        : "Execute Update-AmiPi603 PART=APPS");
    IDOS->SetCurrentDir(IDOS, old);
    IDOS->UnLock(IDOS, lock);
    if (rc) return 0;
    if (drv) IDOS->SetVar(IDOS, "AmiPi603/drivers", tag, -1, GVF_GLOBAL_ONLY | GVF_SAVE_VAR);
    return 1;
}

/* The count of working updates: one small download from the release that was installed, on the run after it */
static void confirm_previous(void)
{
    char tag[32], url[200] = "https://github.com/" REPO "/releases/download/";
    size_t n;
    uint8_t *got;
    if (IDOS->GetVar(IDOS, "AmiPi603/Pending", tag, sizeof tag, GVF_GLOBAL_ONLY) <= 1) return;
    add(add(add(add(url, sizeof url, tag), sizeof url, "/ok-"), sizeof url, tag + 1), sizeof url, ".txt");
    got = fetch(url, &n, "*/*");
    IExec->FreeVec(IExec, got);
    IDOS->DeleteVar(IDOS, "AmiPi603/Pending", GVF_GLOBAL_ONLY | GVF_SAVE_VAR);
}

/* A register of the firmware's monitor port (0x00f70400), 0 on firmware without it */
static uint32_t monitor(uint32_t offset)
{
    volatile uint32_t *port = (volatile uint32_t *)0x00f70400;
    return port[0] == 0x41504d4e ? port[offset / 4] : 0;
}

/* "pal" or "ntsc": as asked, from the firmware's Paula clock, from an earlier answer, or asked now; NULL: cancelled */
static const char *video_standard(int32 pal, int32 ntsc)
{
    char saved[8] = "";
    const uint32_t clock = monitor(0x80);
    if (pal || ntsc) return pal ? "pal" : "ntsc";
    if (clock == 3546895) return "pal";
    if (clock == 3579545) return "ntsc";
    if (IDOS->GetVar(IDOS, "AmiPi603/Standard", saved, sizeof saved, GVF_GLOBAL_ONLY) > 0
        && (mem_eq(saved, "pal", 4) || mem_eq(saved, "ntsc", 5)))
        return saved[0] == 'p' ? "pal" : "ntsc";
    switch (ask("Is this Amiga PAL or NTSC?\n(The release zips differ in the Paula clock of the HDMI sound.)", "PAL|NTSC|Cancel")) {
    case 1: IDOS->SetVar(IDOS, "AmiPi603/Standard", "pal", -1, GVF_GLOBAL_ONLY | GVF_SAVE_VAR); return "pal";
    case 2: IDOS->SetVar(IDOS, "AmiPi603/Standard", "ntsc", -1, GVF_GLOBAL_ONLY | GVF_SAVE_VAR); return "ntsc";
    default: return NULL;
    }
}

/* ---- what is installed and what is the newest release */

static struct release rel;
static const char *mode;                /* "pal" or "ntsc" */
static char firmware[32], drivers[32];
static char program_name[PROGRAMS][32] = { "AmiPi603Update", "PiMon", "PiWiFi", "wifistatus", "Install-Amelinium" };
static char program_path[PROGRAMS][64] = { "SYS:Utilities/AmiPi603Update", "SYS:Utilities/PiMon", "SYS:Utilities/PiWiFi", "SYS:C/wifistatus",
                                           "SYS:Utilities/Install-Amelinium" };
static int program_count = 5;
static char have[PROGRAMS][16], there[PROGRAMS][16];    /* installed (from the file's $VER) and in the release; "" if none */
static int force;                       /* FORCE: install just what was asked, whatever the release needs */
static int ready;                       /* rel is valid */

static void installed(void)
{
    const uint32_t release = monitor(0x84);
    size_t n;
    firmware[0] = drivers[0] = 0;
    for (int i = 0; i < program_count; i++) {
        uint8_t *file = load(program_path[i], &n);
        have[i][0] = 0;
        if (file) file_version(file, n, have[i], sizeof have[i]);
        IExec->FreeVec(IExec, file);
    }
    add(firmware, sizeof firmware, "unknown");
    add(drivers, sizeof drivers, "unknown");
    if (release) {
        firmware[0] = 0;
        add_num(add(add_num(add(add_num(add(firmware, sizeof firmware, "v"), sizeof firmware, release >> 16 & 255),
            sizeof firmware, "."), sizeof firmware, release >> 8 & 255), sizeof firmware, "."), sizeof firmware, release & 255);
    } else if (boot_mounted()) {        /* never Lock AMIPI603: unmounted: DOS would ask for the volume */
        uint8_t *v = load(BOOT "AmiPi603.ver", &n);
        if (v && n && n < sizeof firmware) { firmware[0] = 0; add(firmware, sizeof firmware, (char *)v); }
        IExec->FreeVec(IExec, v);
    }
    IDOS->GetVar(IDOS, "AmiPi603/drivers", drivers, sizeof drivers, GVF_GLOBAL_ONLY);
}

/* The release in dir needs more than was asked for: say what, and settle what is done. Returns the parts to
   update (P_ bits), 0 to do nothing. */
static unsigned settle(unsigned wanted, const struct needs *needs)
{
    const unsigned more = also_needed(wanted, needs, version_number(firmware), version_number(drivers));
    char text[400] = "";
    int answer;
    if (!more) return wanted;
    add(add(add(text, sizeof text, "Release "), sizeof text, rel.tag), sizeof text, ": ");
    add(text, sizeof text, wanted & P_APPS ? "its programs" : wanted & P_DRIVERS ? "its drivers" : "its firmware");
    add(text, sizeof text, more == (P_FIRMWARE | P_DRIVERS) ? " need newer firmware and drivers" :
                           more == P_FIRMWARE ? " need newer firmware" : " need newer drivers");
    add(add(add(add(add(text, sizeof text, " than the installed ones (firmware "), sizeof text, firmware), sizeof text,
        ", drivers "), sizeof text, drivers), sizeof text, ").");
    say(text, NULL);
    if (force) { say("FORCE: installing only what was asked.", NULL); return wanted; }
    if (out) {
        say(more & P_FIRMWARE ? "Run AmiPi603Update ALL to update everything, or add FORCE." :
                                "Run AmiPi603Update DRIVERS APPS to update both, or add FORCE.", NULL);
        return 0;
    }
    add(text, sizeof text, more & P_FIRMWARE ? "\n\nUpdate the firmware and the drivers too?\n(Without them the new parts may do less, or not work.)"
                                             : "\n\nUpdate the drivers too?\n(Without them the new programs may do less.)");
    answer = ask(text, "Update those too|Only what I chose|Cancel");
    return answer == 1 ? wanted | more : answer == 2 ? wanted : 0;
}

/* Network, the newest release (or the one named by tag) and the installed versions. 0: no usable release. */
static int prepare(const char *tag, int32 pal, int32 ntsc)
{
    char url[160] = "https://api.github.com/repos/" REPO "/releases";
    uint8_t *json;
    size_t n;
    ready = 0;
    installed();
    if (!mode && !(mode = video_standard(pal, ntsc))) return 0;
    if (!tls && !net_open()) return 0;
    confirm_previous();
    if (tag) add(add(url, sizeof url, "/tags/"), sizeof url, tag);
    else add(url, sizeof url, "?per_page=1");
    say("Asking GitHub for the newest release ...", NULL);
    json = fetch(url, &n, "application/vnd.github+json");
    ready = json && parse_release((char *)json, n, mode, &rel);
    IExec->FreeVec(IExec, json);
    for (int i = 0; i < PROGRAMS; i++) there[i][0] = 0;
    if (ready && rel.req_url[0]) {      /* the versions of its programs, before anything big is downloaded */
        char hex[65];
        uint8_t *req = fetch(rel.req_url, &n, "application/octet-stream");
        if (req) {
            sha_of(req, n, hex);
            if (mem_eq(hex, rel.req_digest, 64)) {
                static char names[PROGRAMS][32], versions[PROGRAMS][16], paths[PROGRAMS][64];
                const int count = parse_programs((const char *)req, n, names, versions, paths);
                if (count) {            /* the release's list replaces the one known so far */
                    mem_copy(program_name, names, sizeof names);
                    mem_copy(program_path, paths, sizeof paths);
                    mem_copy(there, versions, sizeof versions);
                    program_count = count;
                    installed();
                }
            }
            IExec->FreeVec(IExec, req);
        }
    }
    if (!ready) say("No usable release found.", NULL);
    return ready;
}

/* Download, check and unpack the release; then the parts asked for (programs: a mask of the ones to install).
   1 if all that was asked worked. */
static int perform(int fw, int drv, unsigned programs)
{
    int app = programs != 0;
    struct needs needs = { 0, 0, 0 };
    int parted = 0;
    char dir[96] = WORK "/", zipname[160] = WORK "/", hex[65];
    uint8_t *zip;
    size_t n;
    int ok;
    say("Downloading ", rel.zip);
    zip = fetch(rel.url, &n, "application/octet-stream");
    if (!zip) return 0;
    sha_of(zip, n, hex);
    if (!mem_eq(hex, rel.digest, 64)) {
        IExec->FreeVec(IExec, zip);
        say("The download does not match the SHA-256 GitHub gives for it. Nothing changed.", NULL);
        return 0;
    }
    IDOS->CreateDir(IDOS, WORK);
    add(zipname, sizeof zipname, rel.zip);
    ok = save(zipname, zip, n);
    IExec->FreeVec(IExec, zip);
    if (ok) {
        char cmd[240] = "xadUnFile ";
        add(add(add(cmd, sizeof cmd, zipname), sizeof cmd, " " WORK "/"), sizeof cmd, " OVERWRITE QUIET");
        ok = shell(cmd) == 0;
    }
    add(add(add(add(dir, sizeof dir, "AmiPi603-"), sizeof dir, rel.version), sizeof dir, "-"), sizeof dir, mode);
    if (!ok || !exists(dir)) { say("Cannot unpack the release.", NULL); return 0; }
    say("Release checked (SHA-256) and unpacked.", NULL);
    {
        char name[128] = "";
        size_t length = 0;
        uint8_t *req = load(add(add(name, sizeof name, dir), sizeof name, "/AmiPi603.req"), &length);
        unsigned parts;
        if (req) { parse_needs((const char *)req, length, &needs); parted = 1; IExec->FreeVec(IExec, req); }
        if (app && !drv && !parted) {
            say("This release has no separate programs: they come with its drivers. Nothing changed.", NULL);
            return 0;
        }
        parts = fw || drv || app ? settle((fw ? P_FIRMWARE : 0) | (drv ? P_DRIVERS : 0) | (app ? P_APPS : 0), &needs) : 0;
        if ((fw || drv || app) && !parts) { say("Nothing changed.", NULL); return 0; }
        fw = (parts & P_FIRMWARE) != 0; drv = (parts & P_DRIVERS) != 0; app = (parts & P_APPS) != 0;
    }
    /* The script installs the programs it finds in the folder: the ones not chosen go from this working copy */
    for (int i = 0; app && i < program_count; i++)
        if (!(programs >> i & 1)) {
            char name[128] = "";
            IDOS->Delete(IDOS, add(add(add(name, sizeof name, dir), sizeof name, "/"), sizeof name, program_name[i]));
        }
    if (drv || app) {
        say(drv && app ? "Updating the drivers and the programs ..." : drv ? "Updating the drivers ..." : "Updating the programs ...", NULL);
        if (!update_system(dir, rel.tag, drv, app, parted)) { say("The update of the system files failed.", NULL); ok = 0; }
    }
    if (fw && ok) {
        say("Updating the firmware on the card ...", NULL);
        if (!update_firmware(dir, rel.tag)) { say("The firmware was not updated; the old files are in place.", NULL); ok = 0; }
    }
    if ((fw || drv) && ok) {
        IDOS->SetVar(IDOS, "AmiPi603/Pending", rel.tag, -1, GVF_GLOBAL_ONLY | GVF_SAVE_VAR);
        say("Done. Switch the Amiga off and on to use the new version.", NULL);
    } else if (app && ok) say("Done. The programs are new from their next start; no restart is needed.", NULL);
    else if (fw || drv || app) say("The update did not complete. Nothing half written was left in use.", NULL);
    return ok;
}

/* ---- the window */

enum { LOG_LINES = 6, LOG_CHARS = 80, HEAD = 3, BUTTONS = 5, B_FIRMWARE = 1, B_DRIVERS, B_APPS, B_ALL, B_QUIT, B_CHECK = 10 };
static struct Window *win;
static struct Gadget *check[PROGRAMS];
static char log_text[LOG_LINES][LOG_CHARS + 1];
static int text_left, text_top, line_h, table_top, log_top, text_w, col_name, col_have, col_there;

/* One line of text in its own cleared box */
static void put(int x, int y, int w, const char *s)
{
    struct RastPort *rp = win->RPort;
    struct TextExtent te;
    IGraphics->SetAPen(IGraphics, rp, 0);
    IGraphics->RectFill(IGraphics, rp, x, y, x + w - 1, y + line_h - 1);
    IGraphics->SetAPen(IGraphics, rp, 1);
    IGraphics->SetDrMd(IGraphics, rp, JAM1);
    IGraphics->Move(IGraphics, rp, x, y + rp->TxBaseline);
    IGraphics->Text(IGraphics, rp, s, IGraphics->TextFit(IGraphics, rp, s, str_len(s), &te, NULL, 1, w, line_h + 1));
}

static void draw(void)
{
    char line[HEAD][LOG_CHARS + 1] = { "Newest release: ", "Installed firmware: ", "Installed drivers: " };
    const int right = text_left + text_w;
    if (ready) add(add(add(add(line[0], sizeof line[0], rel.tag), sizeof line[0], " ("), sizeof line[0], mode), sizeof line[0], ")");
    else add(line[0], sizeof line[0], "not known yet");
    add(line[1], sizeof line[1], firmware);
    add(line[2], sizeof line[2], drivers);
    for (int i = 0; i < HEAD; i++) put(text_left, text_top + i * line_h, text_w, line[i]);
    put(col_name, table_top, col_have - col_name, "Program");
    put(col_have, table_top, col_there - col_have, "Installed");
    put(col_there, table_top, right - col_there, "On GitHub");
    for (int i = 0; i < PROGRAMS; i++) {
        const int y = table_top + (i + 1) * line_h;
        if (i >= program_count) { put(col_name, y, right - col_name, ""); continue; }
        put(col_name, y, col_have - col_name, program_name[i]);
        put(col_have, y, col_there - col_have, have[i][0] ? have[i] : exists(program_path[i]) ? "no version" : "not installed");
        put(col_there, y, right - col_there, !ready ? "" : there[i][0] ? there[i] : "-");
    }
    for (int i = 0; i < LOG_LINES; i++) put(text_left, log_top + i * line_h, text_w, log_text[i]);
}

/* Tick the programs that are newer in the release; the user changes the ticks as they like */
static void mark(void)
{
    const unsigned mask = newer_programs(program_count, have, there);
    for (int i = 0; i < PROGRAMS; i++) {    /* the boxes of the empty lines cannot be ticked */
        struct TagItem tags[] = { { GTCB_Checked, mask >> i & 1 }, { GA_Disabled, i >= program_count }, { TAG_DONE, 0 } };
        IGadTools->GT_SetGadgetAttrsA(IGadTools, check[i], win, NULL, tags);
    }
}
static unsigned ticked(void)
{
    unsigned mask = 0;
    for (int i = 0; i < program_count; i++) if (check[i]->Flags & GFLG_SELECTED) mask |= 1u << i;
    return mask;
}

static void say(const char *a, const char *b)
{
    if (win) {
        for (int i = 1; i < LOG_LINES; i++) mem_copy(log_text[i - 1], log_text[i], LOG_CHARS + 1);
        log_text[LOG_LINES - 1][0] = 0;
        add(log_text[LOG_LINES - 1], LOG_CHARS + 1, a);
        if (b) add(log_text[LOG_LINES - 1], LOG_CHARS + 1, b);
        draw();
    } else if (out) {
        IDOS->FPuts(IDOS, out, a);
        if (b) IDOS->FPuts(IDOS, out, b);
        IDOS->FPuts(IDOS, out, "\n");
        IDOS->FFlush(IDOS, out);
    }
}

static void busy(int on)
{
    struct TagItem tags[] = { { on ? WA_BusyPointer : TAG_DONE, TRUE }, { TAG_DONE, 0 } };
    IIntuition->SetWindowPointerA(IIntuition, win, tags);
}

static int gui(void)
{
    static const char *const labels[BUTTONS] = { "Update firmware", "Update drivers", "Update ticked", "Update all", "Quit" };
    struct Screen *scr = IIntuition->LockPubScreen(IIntuition, NULL);
    struct Gadget *list = NULL, *g;
    struct NewGadget ng = { 0 };
    struct TagItem none[] = { { TAG_DONE, 0 } }, scaled[] = { { GTCB_Scaled, TRUE }, { TAG_DONE, 0 } };
    APTR vi;
    int quit = 0, bw, bh, width, height;
    if (!scr) return 0;
    vi = IGadTools->GetVisualInfoA(IGadTools, scr, none);
    line_h = scr->RastPort.TxHeight + 3;
    bw = IGraphics->TextLength(IGraphics, &scr->RastPort, "Update programs", 15) + 24;
    bh = scr->RastPort.TxHeight + 10;
    text_w = BUTTONS * bw + (BUTTONS - 1) * 8;
    if (text_w < 64 * scr->RastPort.TxWidth) text_w = 64 * scr->RastPort.TxWidth;
    text_left = scr->WBorLeft + 10;
    text_top = scr->WBorTop + scr->RastPort.TxHeight + 1 + 8;
    table_top = text_top + HEAD * line_h + 8;
    col_name = text_left + line_h + 4 + 8;
    col_have = col_name + 18 * scr->RastPort.TxWidth;
    col_there = col_have + 16 * scr->RastPort.TxWidth;
    log_top = table_top + (1 + PROGRAMS) * line_h + 8 + bh + 10;
    width = text_left + text_w + 10 + scr->WBorRight;
    height = log_top + LOG_LINES * line_h + 8 + scr->WBorBottom;
    g = IGadTools->CreateContext(IGadTools, &list);
    ng.ng_VisualInfo = vi;
    ng.ng_TextAttr = scr->Font;
    ng.ng_TopEdge = table_top + (1 + PROGRAMS) * line_h + 8;
    ng.ng_Width = (text_w - (BUTTONS - 1) * 8) / BUTTONS;
    ng.ng_Height = bh;
    for (int i = 0; i < BUTTONS && g; i++) {
        ng.ng_LeftEdge = text_left + i * (ng.ng_Width + 8);
        ng.ng_GadgetText = (STRPTR)labels[i];
        ng.ng_GadgetID = i + 1;
        g = IGadTools->CreateGadgetA(IGadTools, BUTTON_KIND, g, &ng, none);
    }
    ng.ng_GadgetText = NULL;
    ng.ng_LeftEdge = text_left;
    ng.ng_Width = line_h + 4;
    ng.ng_Height = line_h - 1;
    for (int i = 0; i < PROGRAMS && g; i++) {
        ng.ng_TopEdge = table_top + (1 + i) * line_h;
        ng.ng_GadgetID = B_CHECK + i;
        g = check[i] = IGadTools->CreateGadgetA(IGadTools, CHECKBOX_KIND, g, &ng, scaled);
    }
    if (vi && g) {
        struct TagItem tags[] = {
            { WA_Title, (uint32)"AmiPi603 Update" }, { WA_PubScreen, (uint32)scr },
            { WA_Left, (scr->Width - width) / 2 }, { WA_Top, (scr->Height - height) / 2 },
            { WA_Width, width }, { WA_Height, height }, { WA_Gadgets, (uint32)list },
            { WA_DragBar, TRUE }, { WA_DepthGadget, TRUE }, { WA_CloseGadget, TRUE }, { WA_Activate, TRUE },
            { WA_SmartRefresh, TRUE }, { WA_RMBTrap, TRUE },
            { WA_IDCMP, IDCMP_CLOSEWINDOW | IDCMP_REFRESHWINDOW | BUTTONIDCMP }, { TAG_DONE, 0 } };
        win = IIntuition->OpenWindowTagList(IIntuition, NULL, tags);
    }
    if (win) {
        IGraphics->SetFont(IGraphics, win->RPort, scr->RastPort.Font);
        IGadTools->GT_RefreshWindow(IGadTools, win, NULL);
        installed();
        draw();
        busy(1);
        if (prepare(NULL, 0, 0)) say("Ready. Tick the programs you want and choose what to update.", NULL);
        mark();
        busy(0);
        draw();
        while (!quit) {
            struct IntuiMessage *m;
            IExec->WaitPort(IExec, win->UserPort);
            while (!quit && (m = IGadTools->GT_GetIMsg(IGadTools, win->UserPort))) {
                const uint32 class = m->Class;
                const int id = class == IDCMP_GADGETUP ? ((struct Gadget *)m->IAddress)->GadgetID : 0;
                IGadTools->GT_ReplyIMsg(IGadTools, m);
                if (class == IDCMP_CLOSEWINDOW || id == B_QUIT) quit = 1;
                else if (class == IDCMP_REFRESHWINDOW) {
                    IGadTools->GT_BeginRefresh(IGadTools, win);
                    draw();
                    IGadTools->GT_EndRefresh(IGadTools, win, TRUE);
                } else if (id == B_APPS && !ticked()) say("No program is ticked.", NULL);
                else if (id && id < B_CHECK) {
                    busy(1);
                    if (ready || prepare(NULL, 0, 0))
                        perform(id == B_FIRMWARE || id == B_ALL, id == B_DRIVERS || id == B_ALL,
                                id == B_ALL ? ALL_PROGRAMS : id == B_APPS ? ticked() : 0);
                    installed();
                    mark();
                    busy(0);
                    draw();
                    /* clicks made while it worked are not for a second update */
                    while ((m = IGadTools->GT_GetIMsg(IGadTools, win->UserPort))) IGadTools->GT_ReplyIMsg(IGadTools, m);
                }
            }
        }
        IIntuition->CloseWindow(IIntuition, win);
        win = NULL;
    }
    IGadTools->FreeGadgets(IGadTools, list);
    IGadTools->FreeVisualInfo(IGadTools, vi);
    IIntuition->UnlockPubScreen(IIntuition, NULL, scr);
    return 1;
}

int32 _start(STRPTR args, int32 length, struct ExecBase *sys)
{
    enum { A_FIRMWARE, A_DRIVERS, A_ALL, A_CHECK, A_PAL, A_NTSC, A_TAG, A_DOWNLOAD, A_APPS, A_FORCE, A_PROGRAM, A_COUNT };
    struct Process *me;
    struct WBStartup *wb = NULL;
    struct Library *dos, *intuition, *gadtools, *graphics;
    struct RDArgs *rd = NULL;
    int32 arg[A_COUNT] = { 0 }, rc = 20;
    (void)args; (void)length;
    IExec = (struct ExecIFace *)sys->MainInterface;
    me = (struct Process *)IExec->FindTask(IExec, NULL);
    if (!me->pr_CLI) { IExec->WaitPort(IExec, &me->pr_MsgPort); wb = (struct WBStartup *)IExec->GetMsg(IExec, &me->pr_MsgPort); }
    dos = IExec->OpenLibrary(IExec, "dos.library", 53);
    intuition = IExec->OpenLibrary(IExec, "intuition.library", 50);
    gadtools = IExec->OpenLibrary(IExec, "gadtools.library", 50);
    graphics = IExec->OpenLibrary(IExec, "graphics.library", 50);
    IDOS = dos ? (struct DOSIFace *)IExec->GetInterface(IExec, dos, "main", 1, NULL) : NULL;
    IIntuition = intuition ? (struct IntuitionIFace *)IExec->GetInterface(IExec, intuition, "main", 1, NULL) : NULL;
    IGadTools = gadtools ? (struct GadToolsIFace *)IExec->GetInterface(IExec, gadtools, "main", 1, NULL) : NULL;
    IGraphics = graphics ? (struct GraphicsIFace *)IExec->GetInterface(IExec, graphics, "main", 1, NULL) : NULL;
    if (IDOS && IIntuition && IGadTools && IGraphics) {
        nil = IDOS->Open(IDOS, "NIL:", MODE_NEWFILE);
        if (!wb) {
            out = IDOS->Output(IDOS);
            rd = IDOS->ReadArgs(IDOS, "FIRMWARE/S,DRIVERS/S,ALL/S,CHECK/S,PAL/S,NTSC/S,TAG/K,DOWNLOAD/S,APPS/S,FORCE/S,PROGRAM/K", arg, NULL);
            if (!rd) IDOS->PrintFault(IDOS, IDOS->IoErr(IDOS), "AmiPi603Update");
        }
        force = arg[A_FORCE] != 0;
        if (wb || (rd && !arg[A_FIRMWARE] && !arg[A_DRIVERS] && !arg[A_APPS] && !arg[A_ALL] && !arg[A_CHECK] && !arg[A_DOWNLOAD] && !arg[A_TAG] && !arg[A_PROGRAM])) {
            out = 0;
            rc = gui() ? 0 : 10;
        } else if (rd) {            /* from a Shell with a job named: no window */
            rc = 10;
            if (prepare((const char *)arg[A_TAG], arg[A_PAL], arg[A_NTSC])) {
                const int fw = arg[A_FIRMWARE] || arg[A_ALL], drv = arg[A_DRIVERS] || arg[A_ALL];
                unsigned programs = arg[A_APPS] || arg[A_ALL] ? ALL_PROGRAMS : 0;
                int known = !arg[A_PROGRAM];
                char text[160] = "Newest release: ";
                for (int i = 0; i < program_count && arg[A_PROGRAM]; i++) {      /* PROGRAM=PiWiFi: that one only */
                    const char *a = (const char *)arg[A_PROGRAM], *b = program_name[i];
                    while (*a && (*a | 32) == (*b | 32)) { a++; b++; }
                    if (!*a && !*b) { programs |= 1u << i; known = 1; }
                }
                add(add(add(add(add(add(add(text, sizeof text, rel.tag), sizeof text, " ("), sizeof text, mode), sizeof text,
                    ")\nInstalled firmware: "), sizeof text, firmware), sizeof text, "\nInstalled drivers: "), sizeof text, drivers);
                say(text, NULL);
                for (int i = 0; i < program_count; i++) {
                    text[0] = 0;
                    add(add(add(add(text, sizeof text, program_name[i]), sizeof text, ": installed "), sizeof text,
                        have[i][0] ? have[i] : exists(program_path[i]) ? "no version" : "not installed"), sizeof text, ", on GitHub ");
                    say(text, there[i][0] ? there[i] : "-");
                }
                if (!known) say("No such program: ", (const char *)arg[A_PROGRAM]);
                rc = known && (arg[A_CHECK] || perform(fw, drv, programs)) ? 0 : 10;
            }
        }
        if (rd) IDOS->FreeArgs(IDOS, rd);
        if (tls) IAmiSSL->SSL_CTX_free(IAmiSSL, tls);
        if (IAmiSSL) IAmiSSLMaster->CloseAmiSSL(IAmiSSLMaster);
        if (nil) IDOS->Close(IDOS, nil);
    }
    if (IGraphics) IExec->DropInterface(IExec, (struct Interface *)IGraphics);
    if (IGadTools) IExec->DropInterface(IExec, (struct Interface *)IGadTools);
    if (IIntuition) IExec->DropInterface(IExec, (struct Interface *)IIntuition);
    if (IDOS) IExec->DropInterface(IExec, (struct Interface *)IDOS);
    IExec->CloseLibrary(IExec, graphics);
    IExec->CloseLibrary(IExec, gadtools);
    IExec->CloseLibrary(IExec, intuition);
    IExec->CloseLibrary(IExec, dos);
    if (wb) { IExec->Forbid(IExec); IExec->ReplyMsg(IExec, (struct Message *)wb); }
    return rc;
}
#endif
