/*
 * Chipone CO5300 AMOLED driver IC + 480x480 panel
 *
 * Host interface: QSPI (CO5300 datasheet V0.01, 2023-07-24):
 *   - command write: instruction 0x02, address {0x00, CMD, 0x00}, parameters, all on 1 line;
 *   - pixel write:   instruction 0x32, address 0x002C00 (RAMWR) / 0x003C00 (RAMWRC), 1 line,
 *                    then pixel data on 4 lines;
 *   - command read:  instruction 0x03, address {0x00, CMD, 0x00} on 1 line, the IC answers on
 *                    SIO0 (3-wire), no dummy cycles, read clock period >= 100 ns.
 *
 * GRAM is kept in picture coordinates (as seen on the glass). MADCTL maps a memory window
 * address to the picture: MV (0x20) exchanges the address axes, MX / MY mirror the column /
 * row, and "mount-flip-y" mirrors the row once more (a panel mounted the other way up). With
 * the defaults (no MV/MX/MY, mount-flip-y off) MADCTL 0x00 is an upright picture; the vendor
 * BSP's 0xA0 (MV|MY) therefore shows it turned a quarter turn, as on the board.
 *
 * A virtual scanner walks the picture along one axis at the refresh rate and presents each
 * line as it passes, so a write that overtakes the scan shows up as a tear exactly like on a
 * real panel. On the board, with the picture upright (MADCTL 0x00), the scan runs along the
 * picture rows, top to bottom: horizontal bands written top-down at the scan speed do not
 * tear. That is the default here. "scan-columns" walks the columns left to right instead
 * (the old orientation: horizontal bands tore along a diagonal, and only stripes sent right
 * to left helped); "scan-reverse" flips the direction (x = W-1 first, or y = H-1). TE follows
 * the scanner (vertical blanking, or one line at STESL when set).
 *
 * Model assumptions (see PLAN.md, phase 1):
 *   - MADCTL 0x00 gives an upright picture (the vendor BSP programs 0xA0);
 *   - the scan runs along the picture rows by default, y = 0 first, and Get Scan Line (0x45)
 *     returns the line index along the scan axis, 480.. during the blanking lines;
 *   - blanking lasts "vblank-lines" line periods, refresh is "refresh-mhz" milli-Hz.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include <math.h>
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "ui/console.h"
#include "hw/amoled216/co5300.h"

OBJECT_DECLARE_SIMPLE_TYPE(Co5300State, CO5300)

#define W               CO5300_WIDTH
#define H               CO5300_HEIGHT
#define SCAN_CHUNK      16          /* lines presented per scanner step */
#define READ_MAX_HZ     10000000u   /* read clock period >= 100 ns */

#define INSTR_WRITE     0x02
#define INSTR_READ      0x03
#define INSTR_PIXELS    0x32

#define MADCTL_MY       0x80
#define MADCTL_MX       0x40
#define MADCTL_MV       0x20
#define MADCTL_BGR      0x08
#define CTRLD_BCTRL     0x20

struct Co5300State {
    EspQspiDevice parent_obj;

    QemuConsole *con;
    QEMUTimer *scan_timer;
    qemu_irq te;

    /* properties */
    uint32_t refresh_mhz;
    uint32_t vblank_lines;
    bool mount_flip_y;
    bool scan_columns;          /* scan along columns (left to right) instead of rows */
    bool scan_reverse;          /* scan the axis in reverse: x = W-1 first, or y = H-1 */
    uint32_t size;              /* host window side in pixels: the picture is resampled to it */
    /* Resampling to the window: output pixel o (either axis) = sum of source pixels
     * tap_first[o] + k, k < tap_n[o], weighted by tap_w[o * MAX_TAPS + k] / TAP_ONE */
    uint16_t *tap_first;
    uint8_t *tap_n;
    uint16_t *tap_w;

    /* pins */
    bool cs_low;
    bool in_reset;

    /* registers */
    uint8_t page;
    uint16_t sc, ec, sp, ep;
    uint16_t px, py;            /* memory pointer (logical column/row) */
    uint8_t madctl;
    uint8_t colmod;
    uint8_t dbv;
    uint8_t ctrl_display;
    uint8_t acl;
    uint8_t color_enh;
    uint8_t hbm;
    uint8_t spi_mode;
    bool sleeping;
    bool display_on;
    bool idle;
    bool inverted;
    bool all_off;
    bool all_on;
    bool te_on;
    uint8_t te_mode;
    uint16_t te_line;
    uint8_t carry[3];           /* bytes of a pixel split across transactions */
    uint8_t carry_n;

    uint32_t *gram;             /* picture coordinates, x8r8g8b8 */
    uint32_t *shown;            /* what the scanner presented */

    /*
     * Tear detection. A memory write (RAMWR 0x2C and the RAMWRC continuations after it) tears
     * when, within one scan pass, it puts pixels both behind the scan line (already presented:
     * they show next pass) and ahead of it (still to present: they show in this pass) — the
     * pass then shows part of the new picture and part of the old one. Behind/ahead is
     * measured along the scan axis: the column index when "scan-columns", the picture row
     * otherwise, reversed with "scan-reverse". Works for partial updates.
     */
    bool write_behind;
    bool write_ahead;
    bool pass_torn;
    bool answers_reads;
    /* Lines of the write being processed behind / ahead of the scan (UINT32_MAX: none) */
    uint32_t behind_y, ahead_y;
    /* The lines that first made the pass torn, kept for the pass-end report */
    uint32_t torn_behind, torn_ahead;
    uint64_t torn;

    /* scanner */
    int64_t line_ns;
    uint32_t total_lines;
    int64_t frame_start_ns;
    uint32_t presented;         /* next line to present in the current pass */
    bool te_level;

    uint64_t frames;
    uint64_t pixels_written;
    uint64_t transactions;
    uint64_t rejected;
    uint32_t pixel_clk_hz;      /* SCLK of the last pixel transaction */
    uint64_t ui_updates;        /* host window refreshes that carried new rows */
    bool warned_read_clk;
    bool warned_cs;

    /* Surface rows changed since the UI last refreshed (picture rows) */
    uint32_t dirty_y0;
    uint32_t dirty_y1;
    /* Picture rows touched by the lines presented during the current scan pass, copied to the
     * window when the pass ends: the host window refreshes at its own times, so copying rows
     * as the scan passes would show a seam between two frames for a whole window refresh (a
     * tear the panel never shows to the eye at 60 Hz). A presented column touches every row. */
    uint32_t pass_y0, pass_y1;
};

/* ---------- presentation ---------- */

static uint32_t shade(Co5300State *s, uint32_t px)
{
    if (s->inverted) {
        px = ~px & 0xFFFFFF;
    }
    if (s->idle) {
        /* Idle mode: 8 colours, one bit per channel */
        px = (px & 0x800000 ? 0xFF0000 : 0) | (px & 0x8000 ? 0xFF00 : 0) | (px & 0x80 ? 0xFF : 0);
    }
    if (s->ctrl_display & CTRLD_BCTRL) {
        const uint32_t k = s->dbv;
        px = ((((px >> 16) & 0xFF) * k / 255) << 16) | ((((px >> 8) & 0xFF) * k / 255) << 8) |
             ((px & 0xFF) * k / 255);
    }
    return px;
}

/*
 * Area-weighted resampling: an output pixel takes each source pixel in proportion to how much
 * of it it covers. Any scale, up or down: no uneven columns (integer spans) and no dropped
 * detail. Weights are fixed point, TAP_ONE = 1.0.
 */
#define MAX_TAPS    (W / 64 + 2)
#define TAP_ONE     1024

static void taps_init(Co5300State *s)
{
    g_free(s->tap_first);
    g_free(s->tap_n);
    g_free(s->tap_w);
    s->tap_first = g_new0(uint16_t, s->size);
    s->tap_n = g_new0(uint8_t, s->size);
    s->tap_w = g_new0(uint16_t, s->size * MAX_TAPS);
    const double k = (double)W / s->size;   /* source pixels per output pixel */
    for (uint32_t o = 0; o < s->size; o++) {
        const double a = o * k, b = (o + 1) * k;
        const uint32_t first = (uint32_t)a, last = MIN((uint32_t)ceil(b), W);
        uint16_t *w = &s->tap_w[o * MAX_TAPS];
        uint32_t n = 0, sum = 0;
        for (uint32_t i = first; i < last && n < MAX_TAPS; i++, n++) {
            const double cover = MIN(b, i + 1.0) - MAX(a, (double)i);
            w[n] = (uint16_t)(cover / k * TAP_ONE + 0.5);
            sum += w[n];
        }
        /* Rounding: make the weights add up to exactly 1 (on the biggest tap) */
        uint32_t big = 0;
        for (uint32_t i = 1; i < n; i++) {
            big = w[i] > w[big] ? i : big;
        }
        w[big] += TAP_ONE - sum;
        s->tap_first[o] = first;
        s->tap_n[o] = n;
    }
}

/*
 * Copy picture rows y0..y1-1 to the console surface, scaled to the window size. The UI is
 * told from gfx_update, at its own refresh rate: pushing every scanner step into the UI would
 * redraw the host window hundreds of times per second with the BQL held.
 */
static void blit_rows(Co5300State *s, uint32_t y0, uint32_t y1)
{
    if (!s->con || y0 >= y1) {
        return;
    }
    DisplaySurface *surf = qemu_console_surface(s->con);
    uint32_t *fb = surface_data(surf);
    const uint32_t stride = surface_stride(surf) / 4;
    /* Output rows that take anything from source rows y0..y1-1 */
    const uint32_t oy0 = y0 * s->size / H;
    const uint32_t oy1 = MIN(s->size, (y1 * s->size + H - 1) / H);

    for (uint32_t oy = oy0; oy < oy1; oy++) {
        const uint16_t *wy = &s->tap_w[oy * MAX_TAPS];
        uint32_t *row = fb + oy * stride;
        for (uint32_t ox = 0; ox < s->size; ox++) {
            const uint16_t *wx = &s->tap_w[ox * MAX_TAPS];
            uint32_t r = 0, g = 0, b = 0;
            for (uint32_t ty = 0; ty < s->tap_n[oy]; ty++) {
                const uint32_t *src = s->shown + (s->tap_first[oy] + ty) * W + s->tap_first[ox];
                for (uint32_t tx = 0; tx < s->tap_n[ox]; tx++) {
                    const uint32_t w = wy[ty] * wx[tx], p = src[tx];
                    r += ((p >> 16) & 0xFF) * w;
                    g += ((p >> 8) & 0xFF) * w;
                    b += (p & 0xFF) * w;
                }
            }
            const uint32_t half = TAP_ONE * TAP_ONE / 2;
            row[ox] = ((r + half) / (TAP_ONE * TAP_ONE)) << 16 | ((g + half) / (TAP_ONE * TAP_ONE)) << 8 |
                      ((b + half) / (TAP_ONE * TAP_ONE));
        }
    }
    s->dirty_y0 = MIN(s->dirty_y0, oy0);
    s->dirty_y1 = MAX(s->dirty_y1, oy1);
}

/* Number of lines in one scan pass along the scan axis */
static uint32_t scan_len(Co5300State *s)
{
    return s->scan_columns ? W : H;
}

/*
 * The scanner passes lines l0..l1-1 of the pass: those columns (or rows) now show the GRAM
 * content in the current mode. Line index 0 is the first line the scan reaches, so it maps to
 * x = 0 or y = 0, or to the last column/row with "scan-reverse".
 */
static void present_lines(Co5300State *s, uint32_t l0, uint32_t l1)
{
    const bool dark = s->in_reset || s->sleeping || !s->display_on || s->all_off;
    const uint32_t len = scan_len(s);

    if (l0 >= l1 || l0 >= len) {
        return;
    }
    l1 = MIN(l1, len);
    if (s->scan_columns) {
        const uint32_t x0 = s->scan_reverse ? W - l1 : l0;
        const uint32_t x1 = s->scan_reverse ? W - l0 : l1;
        for (uint32_t x = x0; x < x1; x++) {
            for (uint32_t y = 0; y < H; y++) {
                const uint32_t px = s->gram[y * W + x];
                s->shown[y * W + x] = dark ? 0 : s->all_on ? shade(s, 0xFFFFFF) : shade(s, px);
            }
        }
        /* A column spans the whole picture: the host window blit covers every row */
        s->pass_y0 = 0;
        s->pass_y1 = H;
    } else {
        const uint32_t y0 = s->scan_reverse ? H - l1 : l0;
        const uint32_t y1 = s->scan_reverse ? H - l0 : l1;
        for (uint32_t y = y0; y < y1; y++) {
            uint32_t *dst = s->shown + y * W;
            const uint32_t *src = s->gram + y * W;
            for (uint32_t x = 0; x < W; x++) {
                dst[x] = dark ? 0 : s->all_on ? shade(s, 0xFFFFFF) : shade(s, src[x]);
            }
        }
        s->pass_y0 = MIN(s->pass_y0, y0);
        s->pass_y1 = MAX(s->pass_y1, y1);
    }
}

static void blit_pass(Co5300State *s)
{
    if (s->pass_y0 < s->pass_y1) {
        blit_rows(s, s->pass_y0, s->pass_y1);
    }
    s->pass_y0 = H;
    s->pass_y1 = 0;
}

static uint32_t current_line(Co5300State *s, int64_t now)
{
    return (now - s->frame_start_ns) / s->line_ns;
}

static bool te_should_be_high(Co5300State *s, uint32_t line)
{
    if (!s->te_on || s->sleeping || s->in_reset) {
        return false;
    }
    if (s->te_line) {
        return line == s->te_line;
    }
    return line >= scan_len(s);
}

/* Bring the scanner up to `now`: present passed lines, roll frames, drive TE, re-arm the timer */
static void scan_advance(Co5300State *s)
{
    const int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    const int64_t frame_ns = s->line_ns * s->total_lines;
    const uint32_t len = scan_len(s);

    if (now - s->frame_start_ns >= frame_ns) {
        present_lines(s, s->presented, len);
        blit_pass(s);
        if (s->pass_torn) {
            s->torn++;
            /* Where and when, to find the frame in the firmware log */
            fprintf(stderr, "co5300: torn pass at %" PRId64 " ms: lines written behind the scan (e.g. %u) "
                    "and ahead of it (e.g. %u)\n", now / 1000000, s->torn_behind, s->torn_ahead);
        }
        s->pass_torn = s->write_behind = s->write_ahead = false;
        s->behind_y = s->ahead_y = UINT32_MAX;
        const int64_t n = (now - s->frame_start_ns) / frame_ns;
        s->frames += n;
        s->frame_start_ns += n * frame_ns;
        s->presented = 0;
    }
    const uint32_t line = current_line(s, now);
    const uint32_t upto = MIN(line, len);
    present_lines(s, s->presented, upto);
    s->presented = MAX(s->presented, upto);

    const bool te = te_should_be_high(s, line);
    if (te != s->te_level) {
        s->te_level = te;
        qemu_set_irq(s->te, te);
    }

    /* Next event: the next line chunk, a TE edge or the end of the frame */
    uint32_t next = line < len ? MIN(line + SCAN_CHUNK, len) : s->total_lines;
    if (s->te_line && line < s->te_line) {
        next = MIN(next, s->te_line);
    } else if (s->te_line && line == s->te_line) {
        next = MIN(next, (uint32_t)s->te_line + 1);
    }
    timer_mod(s->scan_timer, s->frame_start_ns + (int64_t)next * s->line_ns);
}

static void scan_timer_cb(void *opaque)
{
    scan_advance(CO5300(opaque));
}

/* ---------- GRAM ---------- */

/* Picture pixel for a memory-window address: MADCTL MV exchanges the address axes, MX / MY
 * mirror the column / row, and "mount-flip-y" mirrors the row once more (a panel mounted the
 * other way up). With the defaults the map is the identity, so MADCTL 0x00 shows an upright
 * picture; the vendor BSP's 0xA0 (MV|MY) turns it a quarter turn. */
static void picture_xy(Co5300State *s, uint32_t px, uint32_t py, uint32_t *x, uint32_t *y)
{
    uint32_t u = px, v = py;
    if (s->madctl & MADCTL_MV) {
        const uint32_t t = u;
        u = v;
        v = t;
    }
    *x = (s->madctl & MADCTL_MX) ? W - 1 - u : u;
    *y = (!!(s->madctl & MADCTL_MY) ^ s->mount_flip_y) ? H - 1 - v : v;
}

static void store_pixel(Co5300State *s, uint32_t rgb)
{
    if (s->px < W && s->py < H) {
        uint32_t x, y;
        picture_xy(s, s->px, s->py, &x, &y);
        /* Line index of the pixel along the scan axis, 0 = first line the scan reaches */
        const uint32_t line = s->scan_columns ? (s->scan_reverse ? W - 1 - x : x)
                                              : (s->scan_reverse ? H - 1 - y : y);
        if (s->madctl & MADCTL_BGR) {
            rgb = ((rgb & 0xFF) << 16) | (rgb & 0xFF00) | ((rgb >> 16) & 0xFF);
        }
        s->gram[y * W + x] = rgb;
        if (line < s->presented) {
            s->write_behind = true;
            s->behind_y = line;
        } else {
            s->write_ahead = true;
            s->ahead_y = line;
        }
        if (!s->pass_torn && s->write_behind && s->write_ahead) {
            /* The lines that made this pass torn: behind_y/ahead_y are per write */
            s->pass_torn = true;
            s->torn_behind = s->behind_y;
            s->torn_ahead = s->ahead_y;
        }
        s->pixels_written++;
    }
    if (++s->px > s->ec) {
        s->px = s->sc;
        if (++s->py > s->ep) {
            s->py = s->sp;
        }
    }
}

static uint32_t bytes_per_pixel(Co5300State *s)
{
    return (s->colmod & 0x7) == 5 ? 2 : 3;
}

static uint32_t decode_pixel(Co5300State *s, const uint8_t *b)
{
    switch (s->colmod & 0x7) {
    case 5: {
        const uint32_t p = (b[0] << 8) | b[1];
        const uint32_t r = (p >> 11) & 0x1F, g = (p >> 5) & 0x3F, bl = p & 0x1F;
        return ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (bl << 3 | bl >> 2);
    }
    case 6:
        return ((b[0] & 0xFC) << 16) | ((b[1] & 0xFC) << 8) | (b[2] & 0xFC);
    default:
        return (b[0] << 16) | (b[1] << 8) | b[2];
    }
}

static void write_pixels(Co5300State *s, const uint8_t *data, uint32_t len)
{
    const uint32_t bpp = bytes_per_pixel(s);
    uint32_t i = 0;

    /* Bring the scanner up to now, so that rows written behind it wait for the next pass */
    scan_advance(s);
    while (s->carry_n && i < len) {
        s->carry[s->carry_n++] = data[i++];
        if (s->carry_n == bpp) {
            store_pixel(s, decode_pixel(s, s->carry));
            s->carry_n = 0;
        }
    }
    for (; i + bpp <= len; i += bpp) {
        store_pixel(s, decode_pixel(s, data + i));
    }
    for (; i < len; i++) {
        s->carry[s->carry_n++] = data[i];
    }
}

static uint32_t read_pixel_bytes(Co5300State *s, uint8_t *out)
{
    uint32_t x, y;
    picture_xy(s, s->px, s->py, &x, &y);
    const uint32_t rgb = (s->px < W && s->py < H) ? s->gram[y * W + x] : 0;
    const uint32_t r = (rgb >> 16) & 0xFF, g = (rgb >> 8) & 0xFF, b = rgb & 0xFF;

    if (++s->px > s->ec) {
        s->px = s->sc;
        if (++s->py > s->ep) {
            s->py = s->sp;
        }
    }
    if ((s->colmod & 0x7) == 5) {
        const uint16_t p = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
        out[0] = p >> 8;
        out[1] = p & 0xFF;
        return 2;
    }
    out[0] = r;
    out[1] = g;
    out[2] = b;
    return 3;
}

/* ---------- commands ---------- */

static void chip_reset(Co5300State *s)
{
    s->page = 0;
    s->sc = 0;
    s->ec = W - 1;
    s->sp = 0;
    s->ep = H - 1;
    s->px = 0;
    s->py = 0;
    s->madctl = 0;
    s->colmod = 0x77;
    s->dbv = 0;
    s->ctrl_display = 0x28;
    s->acl = 0;
    s->color_enh = 0;
    s->hbm = 0;
    s->spi_mode = 0;
    s->sleeping = true;
    s->display_on = false;
    s->idle = false;
    s->inverted = false;
    s->all_off = false;
    s->all_on = false;
    s->te_on = false;
    s->te_mode = 0;
    s->te_line = 0;
    s->carry_n = 0;
}

static void set_window(uint16_t *start, uint16_t *end, const uint8_t *d, uint32_t len, uint16_t limit,
                       const char *name)
{
    if (len < 4) {
        qemu_log_mask(LOG_GUEST_ERROR, "co5300: %s needs 4 parameters, got %u\n", name, len);
        return;
    }
    const uint16_t a = (d[0] << 8) | d[1];
    const uint16_t b = (d[2] << 8) | d[3];
    if (a > b || b >= limit) {
        qemu_log_mask(LOG_GUEST_ERROR, "co5300: %s %u..%u outside 0..%u\n", name, a, b, limit - 1);
    }
    /* The controller writes 2 pixels per clock: windows start even and end odd */
    if ((a & 1) || !(b & 1)) {
        qemu_log_mask(LOG_GUEST_ERROR, "co5300: %s %u..%u must start even and end odd\n", name, a, b);
    }
    *start = MIN(a, limit - 1);
    *end = MIN(MAX(a, b), limit - 1);
}

static void command(Co5300State *s, uint8_t cmd, const uint8_t *d, uint32_t len)
{
    if (cmd == 0xFE) {
        s->page = len ? d[0] : 0;
        return;
    }
    if (s->page != 0) {
        /* Manufacturer command pages (panel tuning): accepted, no visible effect */
        return;
    }

    switch (cmd) {
    case 0x00: break;
    case 0x01: chip_reset(s); break;
    case 0x10: s->sleeping = true; break;
    case 0x11: s->sleeping = false; break;
    case 0x12:
        qemu_log_mask(LOG_UNIMP, "co5300: partial display mode is not modelled\n");
        break;
    case 0x13: break;
    case 0x20: s->inverted = false; break;
    case 0x21: s->inverted = true; break;
    case 0x22: s->all_off = true; s->all_on = false; break;
    case 0x23: s->all_on = true; s->all_off = false; break;
    case 0x28: s->display_on = false; break;
    case 0x29: s->display_on = true; s->all_on = s->all_off = false; break;
    case 0x2A: set_window(&s->sc, &s->ec, d, len, W, "CASET"); break;
    case 0x2B: set_window(&s->sp, &s->ep, d, len, H, "PASET"); break;
    case 0x2C:
        s->write_behind = s->write_ahead = false;
        s->behind_y = s->ahead_y = UINT32_MAX;
        s->px = s->sc;
        s->py = s->sp;
        s->carry_n = 0;
        write_pixels(s, d, len);
        break;
    case 0x3C:
        write_pixels(s, d, len);
        break;
    case 0x30:
    case 0x31:
        break;
    case 0x34: s->te_on = false; break;
    case 0x35: s->te_on = true; s->te_mode = len ? d[0] & 1 : 0; break;
    case 0x36: s->madctl = len ? d[0] : 0; break;
    case 0x38: s->idle = false; break;
    case 0x39: s->idle = true; break;
    case 0x3A: s->colmod = len ? d[0] : 0x77; break;
    case 0x44: s->te_line = len >= 2 ? (((d[0] << 8) | d[1]) % s->total_lines) : 0; break;
    case 0x4F:
        if (len && (d[0] & 1)) {
            s->sleeping = true;
        }
        break;
    case 0x51: s->dbv = len ? d[0] : 0; break;
    case 0x53: s->ctrl_display = len ? d[0] : 0; break;
    case 0x55: s->acl = len ? d[0] : 0; break;
    case 0x58: s->color_enh = len ? d[0] : 0; break;
    case 0x63: s->hbm = len ? d[0] : 0; break;
    case 0xC4: s->spi_mode = len ? d[0] : 0; break;
    default:
        qemu_log_mask(LOG_UNIMP, "co5300: command 0x%02x is not modelled\n", cmd);
        break;
    }
    /* Mode changes take effect from the row being scanned now */
    scan_advance(s);
}

static void read_command(Co5300State *s, uint8_t cmd, uint8_t *out, uint32_t len)
{
    const int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint8_t r[4] = { 0 };
    uint32_t n = 1;

    scan_advance(s);
    if (!s->answers_reads) {
        /* The Waveshare 2.16 board: the panel never drives SIO0, the pull-up reads 0xFF */
        memset(out, 0xFF, len);
        return;
    }
    switch (cmd) {
    case 0x04: r[0] = 0x33; r[1] = 0x11; r[2] = 0x00; n = 3; break;
    case 0x0A:
        r[0] = (s->sleeping ? 0 : 0x80) | (s->idle ? 0x40 : 0) | (s->sleeping ? 0 : 0x10) | 0x08 |
               (s->display_on ? 0x04 : 0);
        break;
    case 0x0B: r[0] = s->madctl; break;
    case 0x0C: r[0] = s->colmod; break;
    case 0x0D: r[0] = s->inverted ? 0x20 : 0; break;
    case 0x0E: r[0] = (s->te_on ? 0x80 : 0) | (s->te_mode ? 0x40 : 0); break;
    case 0x0F: r[0] = 0; break;
    case 0x45: {
        const uint16_t line = s->sleeping ? 0 : current_line(s, now);
        r[0] = line >> 8;
        r[1] = line & 0xFF;
        n = 2;
        break;
    }
    case 0x52: r[0] = s->dbv; break;
    case 0x54: r[0] = s->ctrl_display; break;
    case 0x56: r[0] = s->acl; break;
    case 0x59: r[0] = s->color_enh; break;
    case 0xDA: r[0] = 0x33; break;
    case 0xDB: r[0] = 0x10; break;
    case 0xDC: r[0] = 0x00; break;
    case 0x2E:
        s->px = s->sc;
        s->py = s->sp;
        /* fall through */
    case 0x3E:
        for (uint32_t i = 0; i < len;) {
            uint8_t px[3];
            const uint32_t k = read_pixel_bytes(s, px);
            for (uint32_t j = 0; j < k && i < len; j++) {
                out[i++] = px[j];
            }
        }
        return;
    default:
        qemu_log_mask(LOG_UNIMP, "co5300: read of 0x%02x is not modelled\n", cmd);
        return;
    }
    memcpy(out, r, MIN(n, len));
}

static void co5300_transfer(EspQspiDevice *dev, const EspQspiXfer *x)
{
    Co5300State *s = CO5300(dev);
    const uint8_t cmd = (x->addr >> 8) & 0xFF;
    const uint32_t mosi_len = x->mosi_bits / 8;
    const uint32_t miso_len = x->miso_bits / 8;

    if (s->in_reset) {
        s->rejected++;
        return;
    }
    if (!s->cs_low) {
        if (!s->warned_cs) {
            qemu_log_mask(LOG_GUEST_ERROR, "co5300: transaction while CS is high, ignored\n");
            s->warned_cs = true;
        }
        s->rejected++;
        return;
    }
    if (x->cmd_bits != 8 || x->cmd_lines != 1 || x->addr_bits != 24 || x->addr_lines != 1 ||
        (x->addr & 0xFF00FF)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "co5300: bad framing: instr %u bits/%u lines, addr 0x%06x %u bits/%u lines\n",
                      x->cmd_bits, x->cmd_lines, x->addr, x->addr_bits, x->addr_lines);
        s->rejected++;
        return;
    }

    switch (x->cmd) {
    case INSTR_WRITE:
        if (mosi_len && x->mosi_lines != 1) {
            qemu_log_mask(LOG_GUEST_ERROR, "co5300: 0x02 parameters must be on 1 line\n");
            s->rejected++;
            return;
        }
        command(s, cmd, x->mosi, mosi_len);
        break;
    case INSTR_PIXELS:
        if ((cmd != 0x2C && cmd != 0x3C) || (mosi_len && x->mosi_lines != 4)) {
            qemu_log_mask(LOG_GUEST_ERROR, "co5300: 0x32 needs RAMWR/RAMWRC and 4-line data (cmd 0x%02x, %u lines)\n",
                          cmd, x->mosi_lines);
            s->rejected++;
            return;
        }
        s->pixel_clk_hz = x->clk_hz;
        command(s, cmd, x->mosi, mosi_len);
        break;
    case INSTR_READ:
        if (!miso_len) {
            break;
        }
        if (x->clk_hz > READ_MAX_HZ && !s->warned_read_clk) {
            qemu_log_mask(LOG_GUEST_ERROR, "co5300: read at %u Hz, datasheet minimum period is 100 ns\n",
                          x->clk_hz);
            s->warned_read_clk = true;
        }
        if (!x->three_wire || x->miso_lines != 1 || x->dummy_cycles) {
            /* The IC drives SIO0 right after the address: anything else samples garbage */
            qemu_log_mask(LOG_GUEST_ERROR,
                          "co5300: read must be 3-wire on SIO0 without dummy (3wire=%d lines=%u dummy=%u)\n",
                          x->three_wire, x->miso_lines, x->dummy_cycles);
            s->rejected++;
            return;
        }
        read_command(s, cmd, x->miso, miso_len);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR, "co5300: unknown instruction 0x%02x\n", x->cmd);
        s->rejected++;
        return;
    }
    s->transactions++;
}

/* ---------- pins ---------- */

static void co5300_cs(void *opaque, int n, int level)
{
    Co5300State *s = CO5300(opaque);

    s->cs_low = !level;
    if (level) {
        s->warned_cs = false;
    }
}

static void co5300_reset_pin(void *opaque, int n, int level)
{
    Co5300State *s = CO5300(opaque);

    if (!level) {
        s->in_reset = true;
    } else if (s->in_reset) {
        s->in_reset = false;
        chip_reset(s);
    }
    scan_advance(s);
}

/* ---------- public helpers ---------- */

void co5300_get_stats(DeviceState *dev, Co5300Stats *out)
{
    Co5300State *s = CO5300(dev);

    scan_advance(s);
    out->frames = s->frames;
    out->pixels_written = s->pixels_written;
    out->transactions = s->transactions;
    out->rejected = s->rejected;
    out->scanline = current_line(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    out->sleeping = s->sleeping;
    out->display_on = s->display_on;
    out->brightness = s->dbv;
    out->pixel_clk_hz = s->pixel_clk_hz;
    out->ui_updates = s->ui_updates;
    out->torn = s->torn;
}

bool co5300_save_ppm(DeviceState *dev, const char *path, Error **errp)
{
    Co5300State *s = CO5300(dev);
    g_autofree uint8_t *buf = g_malloc(W * H * 3);
    g_autofree char *header = g_strdup_printf("P6\n%d %d\n255\n", W, H);
    g_autoptr(GString) out = g_string_new(header);

    scan_advance(s);
    for (uint32_t i = 0; i < W * H; i++) {
        buf[i * 3] = s->shown[i] >> 16;
        buf[i * 3 + 1] = s->shown[i] >> 8;
        buf[i * 3 + 2] = s->shown[i];
    }
    g_string_append_len(out, (const char *)buf, W * H * 3);
    GError *err = NULL;
    if (!g_file_set_contents(path, out->str, out->len, &err)) {
        error_setg(errp, "co5300: cannot write %s: %s", path, err->message);
        g_error_free(err);
        return false;
    }
    return true;
}

/* ---------- QOM ---------- */

static void co5300_invalidate(void *opaque)
{
    Co5300State *s = CO5300(opaque);

    blit_rows(s, 0, H);
}

static void co5300_gfx_update(void *opaque)
{
    Co5300State *s = CO5300(opaque);

    scan_advance(s);
    if (s->dirty_y0 < s->dirty_y1) {
        dpy_gfx_update(s->con, 0, s->dirty_y0, s->size, s->dirty_y1 - s->dirty_y0);
        s->ui_updates++;
    }
    s->dirty_y0 = s->size;
    s->dirty_y1 = 0;
}

static const GraphicHwOps co5300_gfx_ops = {
    .invalidate = co5300_invalidate,
    .gfx_update = co5300_gfx_update,
};

/* Host window side in pixels: the picture is resampled to size x size */
static void set_size(Co5300State *s, uint32_t size)
{
    s->size = size;
    taps_init(s);
    if (s->con) {
        dpy_gfx_replace_surface(s->con, qemu_create_displaysurface(s->size, s->size));
        blit_rows(s, 0, H);
    }
}

bool co5300_set_window(DeviceState *dev, uint32_t size, Error **errp)
{
    if (size < 64 || size > 8 * W) {
        error_setg(errp, "window must be 64..%d", 8 * W);
        return false;
    }
    set_size(CO5300(dev), size);
    return true;
}

static void co5300_realize(DeviceState *dev, Error **errp)
{
    Co5300State *s = CO5300(dev);

    if (!s->refresh_mhz || s->size < 64 || s->size > 8 * W) {
        error_setg(errp, "co5300: refresh-mhz must be > 0 and size 64..%d", 8 * W);
        return;
    }
    set_size(s, s->size);
    s->total_lines = scan_len(s) + s->vblank_lines;
    s->line_ns = (int64_t)NANOSECONDS_PER_SECOND * 1000 / s->refresh_mhz / s->total_lines;
    s->gram = g_new0(uint32_t, W * H);
    s->shown = g_new0(uint32_t, W * H);
    s->scan_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, scan_timer_cb, s);
    s->con = graphic_console_init(dev, 0, &co5300_gfx_ops, s);
    dpy_gfx_replace_surface(s->con, qemu_create_displaysurface(s->size, s->size));
    s->dirty_y0 = 0;
    s->dirty_y1 = s->size;
    chip_reset(s);
}

static void co5300_reset_hold(Object *obj, ResetType type)
{
    Co5300State *s = CO5300(obj);

    chip_reset(s);
    s->in_reset = false;
    s->te_level = false;
    qemu_irq_lower(s->te);
    s->frame_start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->presented = 0;
    s->pass_torn = s->write_behind = s->write_ahead = false;
    s->behind_y = s->ahead_y = UINT32_MAX;
    timer_mod(s->scan_timer, s->frame_start_ns + s->line_ns);
}

static void co5300_init(Object *obj)
{
    Co5300State *s = CO5300(obj);

    qdev_init_gpio_in_named(DEVICE(obj), co5300_cs, CO5300_GPIO_CS, 1);
    qdev_init_gpio_in_named(DEVICE(obj), co5300_reset_pin, CO5300_GPIO_RESET, 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->te, CO5300_GPIO_TE, 1);
}

static Property co5300_properties[] = {
    DEFINE_PROP_UINT32("refresh-mhz", Co5300State, refresh_mhz, 60000),
    DEFINE_PROP_UINT32("vblank-lines", Co5300State, vblank_lines, 18),
    DEFINE_PROP_BOOL("mount-flip-y", Co5300State, mount_flip_y, false),
    /* The board scans the picture rows top to bottom (MADCTL 0x00: horizontal bands written
     * top-down at the scan speed do not tear) */
    DEFINE_PROP_BOOL("scan-columns", Co5300State, scan_columns, false),
    DEFINE_PROP_BOOL("scan-reverse", Co5300State, scan_reverse, false),
    /* Off like the real board (no read path to the panel); on: the CO5300 datasheet behaviour */
    DEFINE_PROP_BOOL("answers-reads", Co5300State, answers_reads, false),
    DEFINE_PROP_UINT32("size", Co5300State, size, W),
    DEFINE_PROP_END_OF_LIST(),
};

static void co5300_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    EspQspiDeviceClass *qc = ESP_QSPI_DEVICE_CLASS(klass);

    dc->realize = co5300_realize;
    dc->user_creatable = false;
    rc->phases.hold = co5300_reset_hold;
    qc->transfer = co5300_transfer;
    device_class_set_props(dc, co5300_properties);
}

static const TypeInfo co5300_info = {
    .name = TYPE_CO5300,
    .parent = TYPE_ESP_QSPI_DEVICE,
    .instance_size = sizeof(Co5300State),
    .instance_init = co5300_init,
    .class_init = co5300_class_init,
};

static void co5300_register_types(void)
{
    type_register_static(&co5300_info);
}

type_init(co5300_register_types)
