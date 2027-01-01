#include "lights_proto.h"

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void z(uint8_t *p, unsigned n)
{
    for (unsigned i = 0; i < n; i++) p[i] = 0;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int lights_parse_color(const char *s, uint8_t rgb[3])
{
    if (!s) return -1;
    if (streq(s, "off")) { z(rgb, 3); return 0; }
    if (s[0] == '#') s++;
    for (int i = 0; i < 6; i++) if (hexval(s[i]) < 0) return -1;
    if (s[6]) return -1;
    for (int i = 0; i < 3; i++) rgb[i] = (uint8_t)((hexval(s[i * 2]) << 4) | hexval(s[i * 2 + 1]));
    return 1;
}

void lights_aura_gen1(uint8_t out[LIGHTS_AURA_REPORT_SIZE])
{
    z(out, LIGHTS_AURA_REPORT_SIZE);
    out[0] = 0xEC; out[1] = 0x52; out[2] = 0x53; out[4] = 0x01;
}

void lights_aura_effect(uint8_t out[LIGHTS_AURA_REPORT_SIZE], uint8_t channel, uint8_t mode)
{
    z(out, LIGHTS_AURA_REPORT_SIZE);
    out[0] = 0xEC; out[1] = 0x35; out[2] = channel; out[5] = mode;
}

void lights_aura_direct(uint8_t out[LIGHTS_AURA_REPORT_SIZE], uint8_t channel,
                        uint8_t start, uint8_t count, const uint8_t rgb[3])
{
    if (count > 20) count = 20;
    z(out, LIGHTS_AURA_REPORT_SIZE);
    out[0] = 0xEC; out[1] = 0x40; out[2] = channel | 0x80;
    out[3] = start; out[4] = count;
    for (uint8_t i = 0; i < count && i < 20; i++) {
        out[5 + i * 3] = rgb[0]; out[6 + i * 3] = rgb[1]; out[7 + i * 3] = rgb[2];
    }
}

static uint8_t razer_crc(const uint8_t *p)
{
    uint8_t c = 0;
    for (unsigned i = 3; i < 89; i++) c ^= p[i];
    return c;
}

void lights_razer_report(uint8_t out[LIGHTS_RAZER_REPORT_SIZE], uint8_t transaction,
                         uint8_t command_class, uint8_t command_id,
                         const uint8_t *args, uint8_t count)
{
    z(out, LIGHTS_RAZER_REPORT_SIZE);
    out[0] = 0;                 /* report ID, filled by the transport when needed */
    out[2] = transaction;
    out[6] = count;
    out[7] = command_class;
    out[8] = command_id;
    for (uint8_t i = 0; i < count && i < 80; i++) out[9 + i] = args[i];
    out[89] = razer_crc(out);
}

void lights_razer_mode(uint8_t out[LIGHTS_RAZER_REPORT_SIZE], uint8_t mode,
                       const uint8_t rgb[3])
{
    if (mode == LIGHTS_MODE_OFF) {
        uint8_t arg = 0;
        lights_razer_report(out, 0x3F, 0x03, 0x0A, &arg, 1);
    } else if (mode == LIGHTS_MODE_SPECTRUM) {
        uint8_t arg = 4;
        lights_razer_report(out, 0x3F, 0x03, 0x0A, &arg, 1);
    } else if (mode == LIGHTS_MODE_RAINBOW) {
        uint8_t arg = 1;
        lights_razer_report(out, 0x3F, 0x03, 0x0A, &arg, 1);
    } else if (mode == LIGHTS_MODE_BREATHING) {
        uint8_t args[8] = { 0x03, 0x01, rgb[0], rgb[1], rgb[2], 0, 0, 0 };
        lights_razer_report(out, 0x3F, 0x03, 0x0A, args, sizeof args);
    } else {
        uint8_t args[4] = { 0x06, rgb[0], rgb[1], rgb[2] };
        lights_razer_report(out, 0x3F, 0x03, 0x0A, args, sizeof args);
    }
}

void lights_instant_color(uint8_t out[LIGHTS_INSTANT_REPORT_SIZE], const uint8_t rgb[3], uint8_t slot)
{
    z(out, LIGHTS_INSTANT_REPORT_SIZE);
    out[0] = 0x07; out[1] = 0x14;
    uint8_t r = 0xF - rgb[0] / 16, g = 0xF - rgb[1] / 16, b = 0xF - rgb[2] / 16;
    out[2] = (uint8_t)((slot << 4) | (g & 0xF));
    out[3] = (uint8_t)((r << 4) | (b & 0xF));
}

void lights_instant_mode(uint8_t out[LIGHTS_INSTANT_REPORT_SIZE], uint8_t mode,
                         uint8_t speed, uint8_t brightness, uint8_t direction)
{
    z(out, LIGHTS_INSTANT_REPORT_SIZE);
    out[0] = 0x07; out[1] = 0x13; out[2] = 0xFF;
    out[3] = (uint8_t)((mode << 4) | (speed & 0xF));
    out[4] = (uint8_t)((direction << 4) | 0xB);
    out[5] = (uint8_t)(0xF - (brightness & 0xF));
    out[6] = mode & 0xF0;
}

static void semico_checksum(uint8_t *p)
{
    uint16_t sum = 0;
    for (unsigned i = 3; i < 64; i++) sum = (uint16_t)(sum + p[i]);
    p[1] = (uint8_t)sum; p[2] = (uint8_t)(sum >> 8);
}

void lights_semico_parameter(uint8_t out[LIGHTS_SEMICO_REPORT_SIZE], uint8_t parameter,
                             const uint8_t *data, uint8_t count)
{
    z(out, LIGHTS_SEMICO_REPORT_SIZE);
    out[0] = 0x04; out[3] = 0x06; out[4] = count; out[5] = parameter;
    for (uint8_t i = 0; i < count && i < 56; i++) out[8 + i] = data[i];
    semico_checksum(out);
}

void lights_semico_mode(uint8_t out[LIGHTS_SEMICO_REPORT_SIZE], uint8_t mode,
                        uint8_t brightness, uint8_t speed, const uint8_t rgb[3])
{
    uint8_t data[8] = { mode, brightness, speed, 0, 0, rgb[0], rgb[1], rgb[2] };
    lights_semico_parameter(out, 0, data, sizeof data);
}
