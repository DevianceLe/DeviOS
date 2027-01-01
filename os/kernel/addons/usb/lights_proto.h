#ifndef LIGHTS_PROTO_H
#define LIGHTS_PROTO_H
#include <stdint.h>

#define LIGHTS_AURA_REPORT_SIZE   65
#define LIGHTS_RAZER_REPORT_SIZE  90
#define LIGHTS_INSTANT_REPORT_SIZE 8
#define LIGHTS_SEMICO_REPORT_SIZE 64

enum lights_mode {
    LIGHTS_MODE_OFF = 0,
    LIGHTS_MODE_STATIC = 1,
    LIGHTS_MODE_BREATHING = 2,
    LIGHTS_MODE_FLASHING = 3,
    LIGHTS_MODE_SPECTRUM = 4,
    LIGHTS_MODE_RAINBOW = 5,
    LIGHTS_MODE_CHASE = 9,
    LIGHTS_MODE_RANDOM = 13
};

/* 1: a colour was parsed, 0: off, -1: invalid input. */
int lights_parse_color(const char *s, uint8_t rgb[3]);

void lights_aura_gen1(uint8_t out[LIGHTS_AURA_REPORT_SIZE]);
void lights_aura_effect(uint8_t out[LIGHTS_AURA_REPORT_SIZE], uint8_t channel, uint8_t mode);
void lights_aura_direct(uint8_t out[LIGHTS_AURA_REPORT_SIZE], uint8_t channel,
                        uint8_t start, uint8_t count, const uint8_t rgb[3]);

void lights_razer_report(uint8_t out[LIGHTS_RAZER_REPORT_SIZE], uint8_t transaction,
                         uint8_t command_class, uint8_t command_id,
                         const uint8_t *args, uint8_t count);
void lights_razer_mode(uint8_t out[LIGHTS_RAZER_REPORT_SIZE], uint8_t mode,
                       const uint8_t rgb[3]);

void lights_instant_color(uint8_t out[LIGHTS_INSTANT_REPORT_SIZE], const uint8_t rgb[3], uint8_t slot);
void lights_instant_mode(uint8_t out[LIGHTS_INSTANT_REPORT_SIZE], uint8_t mode,
                         uint8_t speed, uint8_t brightness, uint8_t direction);

/* EVision/AJAZZ-compatible keyboard parameter packet and checksum. */
void lights_semico_parameter(uint8_t out[LIGHTS_SEMICO_REPORT_SIZE], uint8_t parameter,
                             const uint8_t *data, uint8_t count);
void lights_semico_mode(uint8_t out[LIGHTS_SEMICO_REPORT_SIZE], uint8_t mode,
                        uint8_t brightness, uint8_t speed, const uint8_t rgb[3]);

#endif
