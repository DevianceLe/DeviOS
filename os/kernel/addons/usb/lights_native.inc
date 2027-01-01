/* Protocol packet construction is in lights_proto.c; this file owns the
 * DeviOS USB driver state, commands and /proc status. */
#include "ptext.h"
#include "proc.h"

enum { LIGHT_NONE = 0, LIGHT_AURA, LIGHT_RAZER, LIGHT_INSTANT, LIGHT_SEMICO };

static int light_kind_for(struct usb_dev *d, struct usb_intf *in)
{
    uint16_t vid = get_le16(d->dd + 8), pid = get_le16(d->dd + 10);
    if (vid == 0x0b05 && pid == 0x19af) return in->num == 0 || in->num == 2 ? LIGHT_AURA : LIGHT_NONE;
    if (vid == 0x1532 && pid == 0x0c00) return in->num == 0 ? LIGHT_RAZER : LIGHT_NONE;
    if (vid == 0x30fa && pid == 0x1440) return in->num == 0 ? LIGHT_INSTANT : LIGHT_NONE;
    if (vid == 0x1a2c && pid == 0x9ef4) return in->num == 1 ? LIGHT_SEMICO : LIGHT_NONE;
    return LIGHT_NONE;
}

static int light_send(struct hid *h, const uint8_t *buf, uint16_t len, int feature)
{
    if (feature) {
        return usb_control(h->d, 0x21, 0x09, (uint16_t)(0x0300 | buf[0]), h->in->num,
                           (void *)buf, len, 1000);
    }
    struct usb_ep *ep = usb_find_ep(h->d, h->in, 3, 0);
    if (ep && ep->mps) {
        uint32_t actual = 0;
        int r = usb_bulk(ep, (void *)buf, len, &actual, 1000);
        return r < 0 ? r : (int)actual;
    }
    return usb_control(h->d, 0x21, 0x09, (uint16_t)(0x0200 | buf[0]), h->in->num,
                       (void *)buf, len, 1000);
}

static uint8_t light_mode_from_string(const char *s)
{
    if (streq(s, "off")) return LIGHTS_MODE_OFF;
    if (streq(s, "static")) return LIGHTS_MODE_STATIC;
    if (streq(s, "breathing")) return LIGHTS_MODE_BREATHING;
    if (streq(s, "flashing") || streq(s, "strobe")) return LIGHTS_MODE_FLASHING;
    if (streq(s, "spectrum") || streq(s, "spectrum-cycle")) return LIGHTS_MODE_SPECTRUM;
    if (streq(s, "rainbow") || streq(s, "wave")) return LIGHTS_MODE_RAINBOW;
    if (streq(s, "chase")) return LIGHTS_MODE_CHASE;
    if (streq(s, "random") || streq(s, "random-flicker")) return LIGHTS_MODE_RANDOM;
    return 0xff;
}

static const char *light_mode_name(uint8_t mode)
{
    switch (mode) {
    case LIGHTS_MODE_OFF: return "off";
    case LIGHTS_MODE_STATIC: return "static";
    case LIGHTS_MODE_BREATHING: return "breathing";
    case LIGHTS_MODE_FLASHING: return "flashing";
    case LIGHTS_MODE_SPECTRUM: return "spectrum";
    case LIGHTS_MODE_RAINBOW: return "rainbow";
    case LIGHTS_MODE_CHASE: return "chase";
    case LIGHTS_MODE_RANDOM: return "random";
    default: return "unknown";
    }
}

static uint8_t light_instant_mode(uint8_t mode)
{
    switch (mode) {
    case LIGHTS_MODE_OFF: return 0xff;
    case LIGHTS_MODE_BREATHING: return 0x08;
    case LIGHTS_MODE_FLASHING: return 0xb8;
    case LIGHTS_MODE_SPECTRUM: return 0x06;
    case LIGHTS_MODE_RAINBOW: return 0x07;
    case LIGHTS_MODE_CHASE: return 0xba;
    case LIGHTS_MODE_RANDOM: return 0xb9;
    default: return 0x0a;
    }
}

static uint8_t light_semico_mode(uint8_t mode)
{
    switch (mode) {
    case LIGHTS_MODE_OFF: return 0;
    case LIGHTS_MODE_BREATHING: return 5;
    case LIGHTS_MODE_FLASHING: return 13;
    case LIGHTS_MODE_SPECTRUM: return 4;
    case LIGHTS_MODE_RAINBOW: return 12;
    case LIGHTS_MODE_CHASE: return 9;
    case LIGHTS_MODE_RANDOM: return 10;
    default: return 6;
    }
}

static int light_apply(struct hid *h, uint8_t mode, const uint8_t rgb[3])
{
    if (!h->light_kind || !h->light_ready) return -ENODEV;
    uint8_t p[LIGHTS_RAZER_REPORT_SIZE > LIGHTS_SEMICO_REPORT_SIZE ? LIGHTS_RAZER_REPORT_SIZE : LIGHTS_SEMICO_REPORT_SIZE];
    if (!rgb) rgb = h->light_rgb;
    int r = 0;
    switch (h->light_kind) {
    case LIGHT_AURA:
        for (uint8_t ch = 0; ch < 4; ch++) {
            lights_aura_effect(p, ch, mode);
            r = light_send(h, p, LIGHTS_AURA_REPORT_SIZE, 0);
            if (r < 0) return r;
            uint8_t black[3] = { 0, 0, 0 };
            lights_aura_direct(p, ch, 0, 1, mode == LIGHTS_MODE_OFF ? black : rgb);
            r = light_send(h, p, LIGHTS_AURA_REPORT_SIZE, 0);
            if (r < 0) return r;
        }
        break;
    case LIGHT_RAZER:
        lights_razer_mode(p, mode, rgb);
        r = light_send(h, p, LIGHTS_RAZER_REPORT_SIZE, 1);
        break;
    case LIGHT_INSTANT: {
        uint8_t im = light_instant_mode(mode);
        lights_instant_mode(p, im, 3, mode == LIGHTS_MODE_OFF ? 7 : 0, 0);
        r = light_send(h, p, LIGHTS_INSTANT_REPORT_SIZE, 1);
        if (r < 0) return r;
        for (uint8_t slot = 0; slot <= 10; slot += 2) {
            lights_instant_color(p, rgb, slot);
            r = light_send(h, p, LIGHTS_INSTANT_REPORT_SIZE, 1);
            if (r < 0) return r;
        }
        break;
    }
    case LIGHT_SEMICO: {
        uint8_t brightness = mode == LIGHTS_MODE_OFF ? 0 : h->light_level ? h->light_level : 4;
        lights_semico_mode(p, light_semico_mode(mode), brightness, 3, rgb);
        r = light_send(h, p, LIGHTS_SEMICO_REPORT_SIZE, 0);
        break;
    }
    default: return -ENODEV;
    }
    if (r >= 0) {
        h->light_mode = mode;
        h->light_rgb[0] = rgb[0]; h->light_rgb[1] = rgb[1]; h->light_rgb[2] = rgb[2];
    }
    return r < 0 ? r : 0;
}

static void light_init(struct hid *h)
{
    if (!h->light_kind || h->light_ready) return;
    h->light_mode = LIGHTS_MODE_STATIC;
    h->light_rgb[0] = 0; h->light_rgb[1] = 0; h->light_rgb[2] = 255;
    h->light_level = 4;
    if (h->light_kind == LIGHT_AURA) {
        uint8_t p[LIGHTS_AURA_REPORT_SIZE];
        lights_aura_gen1(p);
        light_send(h, p, sizeof p, 0);
        for (uint8_t ch = 0; ch < 4; ch++) {
            lights_aura_effect(p, ch, LIGHTS_MODE_STATIC);
            light_send(h, p, sizeof p, 0);
            uint8_t blue[3] = { 0, 0, 255 };
            lights_aura_direct(p, ch, 0, 1, blue);
            light_send(h, p, sizeof p, 0);
        }
    } else if (h->light_kind == LIGHT_SEMICO) {
        uint8_t p[LIGHTS_SEMICO_REPORT_SIZE] = { 4, 1, 0, 1 };
        light_send(h, p, sizeof p, 0);
    }
    h->light_ready = 1;
    klog(KLOG_INFO, "usb: %s interface %u: native lighting initialized (kind %u)", h->d->name,
         h->in->num, h->light_kind);
}

static int light_each(uint8_t mode, const uint8_t rgb[3], int keyboard_only)
{
    int found = 0, last = 0;
    for (struct usb_dev *d = usb_devs; d; d = d->next) {
        if (d->gone) continue;
        for (int i = 0; i < d->nintf; i++) {
            struct hid *h = d->intf[i].priv;
            if (!h || !h->light_kind || !h->light_ready) continue;
            if (keyboard_only && h->light_kind != LIGHT_SEMICO) continue;
            found++;
            int r = light_apply(h, mode, rgb);
            if (r < 0) last = r;
        }
    }
    return found ? last : -ENODEV;
}

int lights_usb_has_kbd(void)
{
    for (struct usb_dev *d = usb_devs; d; d = d->next) {
        if (d->gone) continue;
        for (int i = 0; i < d->nintf; i++) {
            struct hid *h = d->intf[i].priv;
            if (h && h->light_kind == LIGHT_SEMICO && h->light_ready) return 1;
        }
    }
    return 0;
}

int lights_usb_command(int argc, char **argv)
{
    if (argc == 1) {
        int n = 0;
        for (struct usb_dev *d = usb_devs; d; d = d->next) {
            if (d->gone) continue;
            for (int i = 0; i < d->nintf; i++) {
                struct hid *h = d->intf[i].priv;
                if (!h || !h->light_kind || !h->light_ready) continue;
                n++;
                p_printf("lights: %s interface %u kind %u: %s #%02x%02x%02x\n", d->name, i,
                         h->light_kind, light_mode_name(h->light_mode), h->light_rgb[0], h->light_rgb[1], h->light_rgb[2]);
            }
        }
        if (!n) { p_printf("lights: no native USB lights found\n"); return 1; }
        return 0;
    }
    if ((argc == 3 || argc == 4) && streq(argv[1], "rgb")) {
        uint8_t rgb[3];
        int c = lights_parse_color(argv[2], rgb);
        if (c < 0) { p_printf("lights: color must be RRGGBB or off\n"); return 2; }
        uint8_t mode = c ? LIGHTS_MODE_STATIC : LIGHTS_MODE_OFF;
        if (argc == 4) {
            mode = light_mode_from_string(argv[3]);
            if (mode == 0xff) { p_printf("lights: unknown effect %s\n", argv[3]); return 2; }
        }
        return light_each(mode, rgb, 0) < 0 ? 1 : 0;
    }
    if (argc == 3 && streq(argv[1], "fx")) {
        uint8_t mode = light_mode_from_string(argv[2]);
        if (mode == 0xff) { p_printf("lights: unknown effect %s\n", argv[2]); return 2; }
        return light_each(mode, 0, 0) < 0 ? 1 : 0;
    }
    if (argc == 3 && streq(argv[1], "kbd")) {
        int level = (int)kstrtol(argv[2], 0, 10);
        if (level < 0 || level > 3) { p_printf("lights: keyboard level must be 0 to 3\n"); return 2; }
        if (!lights_usb_has_kbd()) return -ENODEV;
        int r = 0;
        for (struct usb_dev *d = usb_devs; d; d = d->next) {
            if (d->gone) continue;
            for (int i = 0; i < d->nintf; i++) {
                struct hid *h = d->intf[i].priv;
                if (!h || h->light_kind != LIGHT_SEMICO || !h->light_ready) continue;
                h->light_level = level == 0 ? 0 : level == 1 ? 1 : level == 2 ? 2 : 4;
                r = light_apply(h, level ? LIGHTS_MODE_STATIC : LIGHTS_MODE_OFF, 0);
            }
        }
        return r < 0 ? 1 : 0;
    }
    p_printf("usage: lights [rgb RRGGBB|off [effect] | fx EFFECT | kbd LEVEL]\n");
    return 2;
}

static void lights_text(struct ptext *t)
{
    int n = 0, kbd_level = 3;
    uint8_t first_rgb[3] = { 0, 0, 255 };
    uint8_t first_mode = LIGHTS_MODE_STATIC;
    for (struct usb_dev *d = usb_devs; d; d = d->next) {
        if (d->gone) continue;
        for (int i = 0; i < d->nintf; i++) {
            struct hid *h = d->intf[i].priv;
            if (!h || !h->light_kind || !h->light_ready) continue;
            if (!n) {
                first_mode = h->light_mode;
                first_rgb[0] = h->light_rgb[0]; first_rgb[1] = h->light_rgb[1]; first_rgb[2] = h->light_rgb[2];
            }
            if (h->light_kind == LIGHT_SEMICO) kbd_level = h->light_level;
            n++;
            ptext_printf(t, "@lightdevice %04x:%04x %u %s %02x%02x%02x\n",
                         get_le16(d->dd + 8), get_le16(d->dd + 10), h->light_kind,
                         light_mode_name(h->light_mode), h->light_rgb[0], h->light_rgb[1], h->light_rgb[2]);
        }
    }
    if (n) ptext_printf(t, "@lighting %02x%02x%02x %s %d\n", first_rgb[0], first_rgb[1], first_rgb[2],
                        light_mode_name(first_mode), n);
    if (lights_usb_has_kbd()) ptext_printf(t, "@usb_kbd %d 3 60 1\n", kbd_level);
}

static struct ptext_file lights_file = { "/proc/lights", lights_text, 0, 0 };
