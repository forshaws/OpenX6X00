/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Georgie Boy, the built-in theme of the CB-radio LCD (georgie_panel.c): Amber Trey's screen (theme_amber.inc, its
 *  layout and its buttons) with the glass in one of seven backlight colours, chosen on the MFK (the colour step of its
 *  press cycle) and kept in Settings (p_gb_color). Included at the end of theme.c, as theme_amber.inc, and kept out
 *  of its lists: theme.c only calls in here (builtin_index, use_builtin, theme_list), its index is the one after
 *  Amber Trey's. Selected by name, as every theme. theme_amber is on with it, so what Amber Trey does to the
 *  screen it does here, and the Georgie Boy panel is drawn in place of the amber one.
 */

bool theme_georgie;

/* The seven backlights: orange, yellow, ice, green, blue, aqua, magenta */
static const uint32_t gb_glass[7] = {0xf5a03a, 0xf3ee4a, 0xa8e8f2, 0x8ee85a, 0x4f86e0, 0x4fd8d8, 0xe060e0};

int georgie_color(void);   /* georgie_panel.c: the saved colour, 0 before the settings are there */
bool georgie_neg(void);    /* georgie_panel.c: the negative screen, the colour on black */

uint32_t theme_georgie_glass(int color) {
    return gb_glass[color < 0 || color > 6 ? 0 : color];
}

/* A colour of Amber Trey's table put on the new glass: where it lies between Amber Trey's glass and ink
 * (t, negative for the lighter ones) the same place between the new glass and the ink. */
static uint32_t gb_remap(uint32_t c, uint32_t glass, bool neg) {
    static const int ga[3] = {0xe8, 0xb0, 0x4c}, ia[3] = {0x1e, 0x16, 0x08};
    /* the negative screen: the glass is black and the ink is the colour, the same places between them */
    const int        gn[3] = {neg ? 0 : glass >> 16 & 0xff, neg ? 0 : glass >> 8 & 0xff, neg ? 0 : glass & 0xff},
                     in[3] = {neg ? glass >> 16 & 0xff : 0x1a, neg ? glass >> 8 & 0xff : 0x12, neg ? glass & 0xff : 0x06};
    int              num = 0, den = 0, ch[3] = {c >> 16 & 0xff, c >> 8 & 0xff, c & 0xff};

    for (int k = 0; k < 3; k++) {
        num += (ch[k] - ga[k]) * (ia[k] - ga[k]);
        den += (ia[k] - ga[k]) * (ia[k] - ga[k]);
    }
    float    t   = den ? (float)num / den : 0;
    uint32_t out = 0;

    for (int k = 0; k < 3; k++) {
        int v = (int)(gn[k] + t * (in[k] - gn[k]) + 0.5f);

        out = out << 8 | (uint32_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
    return out;
}

/* use_builtin(b): true when b is this theme, applied; every other theme turns theme_georgie off */
bool theme_georgie_use(int b) {
    theme_georgie = b == B_COUNT + 1;
    if (!theme_georgie) return false;

    uint32_t glass = theme_georgie_glass(georgie_color());

    theme_amber_use(B_COUNT);   /* Amber Trey's table and shape (turns theme_amber on) */
    for (int i = 0; i < TC_COUNT; i++) {
        if (i == TC_saver || i == TC_saver_head || i == TC_saver_bg) continue;   /* the rain stays as it is */
        colors[i] = gb_remap(colors[i], glass, georgie_neg());
    }
    for (int i = 0; i < theme_shape.waterfall_n; i++) theme_shape.waterfall[i] = gb_remap(theme_shape.waterfall[i], glass, georgie_neg());
    snprintf(theme_shape.name, sizeof(theme_shape.name), "%s", THEME_GEORGIE_NAME);
    return true;
}
