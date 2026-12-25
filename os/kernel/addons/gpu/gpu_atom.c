/* gpu_atom.c -- the VBIOS and its ATOM data tables, read only.
 *
 * The test laptop boots in legacy BIOS mode, so the system BIOS has copied the
 * APU's video BIOS to the legacy shadow at 0xC0000 (there is no ACPI VFCT
 * table, which only UEFI firmware publishes, and an APU has no ROM BAR).
 * Raven's VBIOS is "atomfirmware": a ROM header at [0x48], whose master
 * data table lists the tables read here (layouts from AMD's atomfirmware.h,
 * MIT licensed: firmware_info v3, lcd_info v2.1, vram_usagebyfirmware v2.1,
 * gpio_pin_lut v2.1, display_object_info v1.4, dce_info v4.1,
 * integratedsysteminfo v1.11).  Every offset is bounds-checked against the
 * ROM's length.  Also the EDID decoder (the EDID comes over DP AUX). */
#include "gpu_int.h"

static uint32_t b8(uint32_t o) { return o < g.bios_len ? g.bios[o] : 0; }
static uint32_t b16(uint32_t o) { return o + 1 < g.bios_len ? get_le16(g.bios + o) : 0; }
static uint32_t b32(uint32_t o) { return o + 3 < g.bios_len ? get_le32(g.bios + o) : 0; }

/* printable ROM text at o (at most cap-1 chars, trailing spaces cut) */
static void bstr(char *dst, int cap, uint32_t o)
{
    int n = 0;
    while (n < cap - 1 && o + n < g.bios_len && g.bios[o + n] >= ' ' && g.bios[o + n] < 0x7F) {
        dst[n] = (char)g.bios[o + n];
        n++;
    }
    while (n && dst[n - 1] == ' ') n--;
    dst[n] = 0;
}

static uint32_t find_str(const char *s, uint32_t from, uint32_t to)
{
    uint32_t n = (uint32_t)strlen(s);
    for (uint32_t o = from; o + n <= to && o + n <= g.bios_len; o++)
        if (!memcmp(g.bios + o, s, n)) return o;
    return 0;
}

int gpu_bios_read(void)
{
    const uint8_t *r = (const uint8_t *)(uintptr_t)0xC0000;
    if (gpu_fail_here("vbios") || r[0] != 0x55 || r[1] != 0xAA) {
        gi("vbios: no option ROM at the legacy shadow 0xc0000");
        return -ENOENT;
    }
    uint32_t len = (uint32_t)r[2] * 512, pcir = get_le16(r + 0x18);
    if (len < 0x1000 || len > 0x20000) len = 0x10000;
    if (pcir + 8 > len || memcmp(r + pcir, "PCIR", 4) ||
        get_le16(r + pcir + 4) != 0x1002 || get_le16(r + pcir + 6) != g.pd->device) {
        gi("vbios: the ROM at 0xc0000 is not this GPU's (PCIR %04x:%04x)", get_le16(r + pcir + 4),
           get_le16(r + pcir + 6));
        return -ENOENT;
    }
    g.bios = r;
    g.bios_len = len;
    g.atom_hdr = (uint16_t)b16(0x48);
    if (memcmp(r + g.atom_hdr + 4, "ATOM", 4)) {
        gi("vbios: %u KiB at 0xc0000 but no ATOM header", len >> 10);
        g.bios = 0;
        return -ENOENT;
    }
    /* the part number: the first of the strings at [0x6e] (atom.c) */
    uint32_t so = b16(0x6E);
    if (b8(0x2F) && so && so < len) bstr(g.bios_pn, sizeof g.bios_pn, so);
    uint32_t v = find_str("ATOMBIOSBK-AMD", 3, g.atom_hdr);
    if (v) bstr(g.bios_ver, sizeof g.bios_ver, v + 18);
    /* the date at 0x50: "MM/DD/YY HH:MM" */
    g.bios_date[0] = '2'; g.bios_date[1] = '0';
    g.bios_date[2] = (char)b8(0x56); g.bios_date[3] = (char)b8(0x57); g.bios_date[4] = '-';
    g.bios_date[5] = (char)b8(0x50); g.bios_date[6] = (char)b8(0x51); g.bios_date[7] = '-';
    g.bios_date[8] = (char)b8(0x53); g.bios_date[9] = (char)b8(0x54); g.bios_date[10] = 0;
    g.data_tbl = (uint16_t)b16(g.atom_hdr + 0x20);   /* masterdatatable_offset */
    gi("vbios: %u KiB at legacy shadow 0xc0000, ATOM header %x (v%u.%u), part \"%s\", version \"%s\", date %s",
       len >> 10, g.atom_hdr, b8(g.atom_hdr + 2), b8(g.atom_hdr + 3), g.bios_pn, g.bios_ver, g.bios_date);
    return 0;
}

/* the offset of data table i (in the master list, after its 4-byte header) */
static uint32_t dtab(int i, uint32_t *frev, uint32_t *crev)
{
    uint32_t o = b16(g.data_tbl + 4 + 2 * (uint32_t)i);
    if (!o || o + 4 > g.bios_len) return 0;
    *frev = b8(o + 2);
    *crev = b8(o + 3);
    return o;
}

/* atom_dtd_format at o */
static void dtd(struct gpu_mode *m, uint32_t o)
{
    m->clk_khz = b16(o) * 10;
    m->ha = (uint16_t)b16(o + 2); m->hbl = (uint16_t)b16(o + 4);
    m->va = (uint16_t)b16(o + 6); m->vbl = (uint16_t)b16(o + 8);
    m->hso = (uint16_t)b16(o + 10); m->hsw = (uint16_t)b16(o + 12);
    m->vso = (uint16_t)b16(o + 14); m->vsw = (uint16_t)b16(o + 16);
}

static uint32_t mode_hz100(const struct gpu_mode *m)
{
    uint64_t t = (uint64_t)(m->ha + m->hbl) * (m->va + m->vbl);
    return t ? (uint32_t)((uint64_t)m->clk_khz * 100000 / t) : 0;
}

static void log_mode(const char *what, const struct gpu_mode *m)
{
    uint32_t hz = mode_hz100(m);
    gi("%s: %ux%u @ %u.%02u Hz, pixel clock %u kHz, h %u+%u (sync +%u w%u), v %u+%u (sync +%u w%u)", what,
       m->ha, m->va, hz / 100, hz % 100, m->clk_khz, m->ha, m->hbl, m->hso, m->hsw, m->va, m->vbl, m->vso, m->vsw);
}

static const char *conn_name(uint32_t id)
{
    switch (id & 0xFF) {
    case 0x14: return "eDP";
    case 0x13: return "DisplayPort";
    case 0x0C: return "HDMI-A";
    case 0x0D: return "HDMI-B";
    case 0x0E: return "LVDS";
    case 0x05: return "VGA";
    case 0x01: case 0x02: return "DVI-I";
    case 0x03: case 0x04: return "DVI-D";
    }
    return "connector";
}

static const char *enc_name(uint32_t id)
{
    switch (id & 0xFF) {
    case 0x1E: return "UNIPHY";
    case 0x20: return "UNIPHY1";
    case 0x21: return "UNIPHY2";
    case 0x25: return "UNIPHY3";
    }
    return "encoder";
}

/* gpio_pin_lut: the register of the pin with this id, or 0 */
static uint32_t gpio_reg(uint32_t id)
{
    uint32_t fr, cr, o = dtab(12, &fr, &cr);
    if (!o) return 0;
    uint32_t n = (b16(o) - 4) / 8;
    for (uint32_t i = 0; i < n && i < 64; i++)
        if (b8(o + 4 + 8 * i + 6) == id) return b32(o + 4 + 8 * i);
    return 0;
}

static void display_paths(void)
{
    uint32_t fr, cr, o = dtab(22, &fr, &cr);
    if (!o) return;
    uint32_t n = b8(o + 6);
    gi("atom: display_object_info v%u.%u, %u paths, devices %04x", fr, cr, n, b16(o + 4));
    for (uint32_t i = 0; i < n && i < 8; i++) {
        uint32_t p = o + 8 + 16 * i;
        uint32_t conn = b16(p), rec = b16(p + 2), enc = b16(p + 4), tag = b16(p + 12);
        char extra[96];
        int el = 0;
        extra[0] = 0;
        int aux = -1;
        /* the connector's records: I2C/AUX line and hot-plug pin */
        for (uint32_t r = o + rec, k = 0; rec && k < 16 && r + 2 <= g.bios_len; k++) {
            uint32_t t = b8(r), sz = b8(r + 1);
            if (t == 0xFF || sz < 2) break;
            if (t == 1) {                              /* ATOM_I2C_RECORD */
                uint32_t id = b8(r + 2), reg = gpio_reg(id);
                if (reg >= DC_GPIO_DDC1_A && reg < DC_GPIO_DDC1_A + 6 * DDC_STRIDE && !((reg - DC_GPIO_DDC1_A) % DDC_STRIDE))
                    aux = (int)((reg - DC_GPIO_DDC1_A) / DDC_STRIDE);
                el += ksnprintf(extra + el, sizeof extra - (size_t)el, ", i2c id %02x (gpio reg %x -> aux %d)", id, reg, aux);
            } else if (t == 2) {                       /* ATOM_HPD_INT_RECORD */
                el += ksnprintf(extra + el, sizeof extra - (size_t)el, ", hpd pin %02x", b8(r + 2));
                if ((b16(p) & 0xFF) == 0x14) g.edp_hpd = (int)b8(r + 2);
            } else if (t == 3) {                       /* ATOM_CONNECTOR_CAP_RECORD */
                el += ksnprintf(extra + el, sizeof extra - (size_t)el, ", caps %x", b16(r + 2));
            }
            if (el >= (int)sizeof extra) el = (int)sizeof extra - 1;
            r += sz;
        }
        if ((conn & 0xFF) == 0x14 && aux >= 0) g.edp_aux = aux;
        gi("atom: path %u: %s (%04x) <- %s %c (%04x), device tag %04x%s", i, conn_name(conn), conn,
           enc_name(enc), 'A' + (int)((enc >> 8) & 0xF) - 1, enc, tag, extra);
    }
}

void gpu_atom_parse(void)
{
    uint32_t fr, cr, o;
    if (!g.data_tbl) return;
    if ((o = dtab(4, &fr, &cr)) != 0) {                         /* firmwareinfo */
        g.fw_rev = b32(o + 4);
        g.fw_cap = b32(o + 16);
        gi("atom: firmware_info v%u.%u: revision %08x, boot sclk %u MHz mclk %u MHz, caps %08x, bios scratch at %x, mc base %x%08x",
           fr, cr, g.fw_rev, b32(o + 8) / 100, b32(o + 12) / 100, g.fw_cap, b32(o + 24), b32(o + 40), b32(o + 44));
    }
    if ((o = dtab(6, &fr, &cr)) != 0) {                         /* lcd_info */
        dtd(&g.lcd, o + 4);
        g.lcd_ok = g.lcd.ha && g.lcd.va;
        g.lcd_bpc = (uint8_t)b8(o + 51);
        g.bl_min = (uint8_t)b8(o + 56); g.bl_max = (uint8_t)b8(o + 57); g.bl_boot = (uint8_t)b8(o + 58);
        gi("atom: lcd_info v%u.%u: panel bpc code %u, edp config caps %02x, max link rate %02x (%u Mb/s per lane) x%u lanes%s, backlight min %u max %u boot %u, misc %04x",
           fr, cr, g.lcd_bpc, b8(o + 52), b8(o + 53), b8(o + 53) * 270, b8(o + 54) & 31,
           b8(o + 54) & 0x80 ? " (enhanced framing)" : "", g.bl_min, g.bl_max, g.bl_boot, b16(o + 36));
        if (g.lcd_ok) log_mode("atom: panel native mode", &g.lcd);
    }
    if ((o = dtab(11, &fr, &cr)) != 0) {                        /* vram_usagebyfirmware */
        g.vram_fw_start_kb = b32(o + 4);
        g.vram_fw_kb = b16(o + 8);
        gi("atom: vram_usagebyfirmware v%u.%u: firmware keeps %u KiB at %u KiB, driver %u KiB",
           fr, cr, g.vram_fw_kb, g.vram_fw_start_kb, b16(o + 10));
    }
    if ((o = dtab(27, &fr, &cr)) != 0)                          /* dce_info */
        gi("atom: dce_info v%u.%u: caps %08x, boot dispclk %u MHz, refclk %u kHz, dp phy refclk %u kHz, pipes %u (vbios %u), plls %u, phys %u, aux %u",
           fr, cr, b32(o + 4), b32(o + 8) / 100, b16(o + 12) * 10, b16(o + 36) * 10, b8(o + 42), b8(o + 43),
           b8(o + 44), b8(o + 45), b8(o + 46));
    if ((o = dtab(30, &fr, &cr)) != 0) {                        /* integratedsysteminfo */
        g.bl_pwm_hz = (uint16_t)b16(o + 40);
        gi("atom: integrated_system_info v%u.%u: vbios misc %08x, gpu caps %08x, system config %08x, memory type %u x%u channels, backlight pwm %u Hz, min level %u",
           fr, cr, b32(o + 4), b32(o + 8), b32(o + 12), b8(o + 42), b8(o + 43), g.bl_pwm_hz, b8(o + 51));
    }
    if ((o = dtab(15, &fr, &cr)) != 0) gi("atom: powerplay_info v%u.%u (%u bytes)", fr, cr, b16(o));
    display_paths();
    gi("atom: eDP panel on aux channel %d, hpd pin %d", g.edp_aux, g.edp_hpd);
}

/* ------------------------------------------------------------ EDID */
static void edid_text(char *dst, const uint8_t *s)
{
    int n = 0;
    while (n < 13 && s[n] != 0x0A && s[n] >= ' ' && s[n] < 0x7F) { dst[n] = (char)s[n]; n++; }
    while (n && dst[n - 1] == ' ') n--;
    dst[n] = 0;
}

void gpu_edid_parse(void)
{
    const uint8_t *e = g.edid;
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++) sum = (uint8_t)(sum + e[i]);
    if (get_le32(e) != 0xFFFFFF00u || get_le32(e + 4) != 0x00FFFFFFu || sum) {
        gi("edid: bad header or checksum (%02x %02x .. sum %02x)", e[0], e[1], sum);
        return;
    }
    uint16_t m = (uint16_t)(e[8] << 8 | e[9]);
    g.panel_mfg[0] = (char)('A' - 1 + ((m >> 10) & 31));
    g.panel_mfg[1] = (char)('A' - 1 + ((m >> 5) & 31));
    g.panel_mfg[2] = (char)('A' - 1 + (m & 31));
    g.panel_mfg[3] = 0;
    g.panel_prod = (uint16_t)get_le16(e + 10);
    for (int d = 0; d < 4; d++) {
        const uint8_t *x = e + 54 + 18 * d;
        if (x[0] || x[1]) {                             /* a detailed timing */
            if (d == 0) {
                struct gpu_mode *t = &g.edid_mode;
                t->clk_khz = (uint32_t)get_le16(x) * 10;
                t->ha = (uint16_t)(x[2] | (x[4] & 0xF0) << 4); t->hbl = (uint16_t)(x[3] | (x[4] & 0x0F) << 8);
                t->va = (uint16_t)(x[5] | (x[7] & 0xF0) << 4); t->vbl = (uint16_t)(x[6] | (x[7] & 0x0F) << 8);
                t->hso = (uint16_t)(x[8] | (x[11] & 0xC0) << 2); t->hsw = (uint16_t)(x[9] | (x[11] & 0x30) << 4);
                t->vso = (uint16_t)(x[10] >> 4 | (x[11] & 0x0C) << 2); t->vsw = (uint16_t)((x[10] & 15) | (x[11] & 3) << 4);
            }
        } else if (x[3] == 0xFC) {
            edid_text(g.panel_name, x + 5);
        } else if (x[3] == 0xFE) {
            if (!g.panel_text[0]) edid_text(g.panel_text, x + 5);
            else if (!g.panel_name[0]) edid_text(g.panel_name, x + 5);
        }
    }
    g.edid_ok = 1;
    gi("edid: v%u.%u, manufacturer %s, product %04x, serial %08x, made week %u of %u, %u x %u cm, %u extension blocks",
       e[18], e[19], g.panel_mfg, g.panel_prod, get_le32(e + 12), e[16], 1990 + e[17], e[21], e[22], e[126]);
    gi("edid: panel \"%s\" \"%s\", input %02x (%s, %u bpc)", g.panel_text, g.panel_name, e[20],
       e[20] & 0x80 ? "digital" : "analog", (e[20] & 0x80) && ((e[20] >> 4) & 7) ? 4 + 2 * ((e[20] >> 4) & 7) : 0);
    if (g.edid_mode.ha) log_mode("edid: native mode", &g.edid_mode);
}
