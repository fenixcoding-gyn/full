// SPDX-License-Identifier: GPL-3.0-or-later
/* Self-contained host tests for waze_nav_vision (compiled into waze-on-cluster make test). */
#include "waze_nav_vision.h"
#include "card_font.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace woc;

static int failures = 0;

static void ok(const char *name, bool cond)
{
    std::printf("%-4s %s\n", cond ? "ok" : "FAIL", name);
    if (!cond) failures++;
}

static void draw_str_roboto(GrayImg *dst, const CardFont &f, const std::string &s, int x0, int baseline_y, uint8_t fg = 255)
{
    int x = x0;
    for (unsigned char ch : s) {
        if (ch == ' ') { x += f.px / 3; continue; }
        const CardGlyph *g = card_glyph(f, ch);
        if (!g) { x += f.px / 3; continue; }
        for (int gy = 0; gy < g->h; gy++) {
            for (int gx = 0; gx < g->w; gx++) {
                uint8_t c = card_glyph_px(f, *g, gx, gy);
                if (c < 30) continue;
                int px = x + g->x + gx, py = baseline_y + g->y + gy;
                if (px >= 0 && px < dst->w && py >= 0 && py < dst->h) {
                    int val = (fg * c) / 255;
                    dst->px[py * dst->w + px] = (uint8_t)std::max<int>(dst->px[py * dst->w + px], val);
                }
            }
        }
        x += (g->adv16 + 8) / 16;
    }
}

static void draw_thick_line(GrayImg *g, int x0, int y0, int x1, int y1, int rad, uint8_t v = 255)
{
    int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0)) + 1;
    for (int i = 0; i <= steps; i++) {
        float t = (float)i / steps;
        int cx = (int)std::lround(x0 + (x1 - x0) * t);
        int cy = (int)std::lround(y0 + (y1 - y0) * t);
        for (int dy = -rad; dy <= rad; dy++) {
            for (int dx = -rad; dx <= rad; dx++) {
                if (dx * dx + dy * dy > rad * rad) continue;
                int px = cx + dx, py = cy + dy;
                if (px >= 0 && px < g->w && py >= 0 && py < g->h)
                    g->px[py * g->w + px] = std::max(g->px[py * g->w + px], v);
            }
        }
    }
}

static void draw_synthetic_arrow(GrayImg *g, const std::string &kind)
{
    int w = g->w, h = g->h;
    int cx = w / 2, bot = h - 10;
    if (kind == "straight") {
        draw_thick_line(g, cx, bot, cx, 12, 4);
        draw_thick_line(g, cx, 10, cx - 12, 24, 3);
        draw_thick_line(g, cx, 10, cx + 12, 24, 3);
    } else if (kind == "left") {
        draw_thick_line(g, cx + 12, bot, cx + 12, h / 2 - 4, 4);
        draw_thick_line(g, cx + 12, h / 2 - 4, 12, h / 2 - 4, 4);
        draw_thick_line(g, 10, h / 2 - 4, 22, h / 2 - 14, 3);
        draw_thick_line(g, 10, h / 2 - 4, 22, h / 2 + 6, 3);
    } else if (kind == "right") {
        draw_thick_line(g, cx - 12, bot, cx - 12, h / 2 - 4, 4);
        draw_thick_line(g, cx - 12, h / 2 - 4, w - 12, h / 2 - 4, 4);
        draw_thick_line(g, w - 10, h / 2 - 4, w - 22, h / 2 - 14, 3);
        draw_thick_line(g, w - 10, h / 2 - 4, w - 22, h / 2 + 6, 3);
    } else if (kind == "slight_left") {
        draw_thick_line(g, cx + 10, bot, cx + 10, h * 55 / 100, 4);
        draw_thick_line(g, cx + 10, h * 55 / 100, cx - 16, 16, 4);
        draw_thick_line(g, cx - 16, 16, cx - 2, 18, 3);
    } else if (kind == "sharp_right") {
        draw_thick_line(g, 20, bot, 20, 20, 4);
        draw_thick_line(g, 20, 20, w - 14, h - 18, 4);
        draw_thick_line(g, w - 14, h - 18, w - 16, h - 32, 3);
    } else if (kind == "uturn_left") {
        draw_thick_line(g, w - 18, bot, w - 18, 22, 4);
        draw_thick_line(g, w - 18, 22, 20, 22, 4);
        draw_thick_line(g, 20, 22, 20, bot - 8, 4);
        draw_thick_line(g, 20, bot - 4, 12, bot - 16, 3);
        draw_thick_line(g, 20, bot - 4, 28, bot - 16, 3);
    } else if (kind == "roundabout_1") {
        int r = 20;
        for (int deg = 0; deg < 360; deg += 4) {
            double a = deg * 3.14159265 / 180.0;
            int px = (int)std::lround(cx + r * std::cos(a));
            int py = (int)std::lround(h * 45 / 100 + r * std::sin(a));
            draw_thick_line(g, px, py, px, py, 3, (deg <= 120 || deg >= 250) ? 255 : 95);
        }
        draw_thick_line(g, cx, bot, cx, h * 45 / 100 + r, 3, 255);
        draw_thick_line(g, cx + r, h * 45 / 100, w - 8, h * 45 / 100, 4, 255);
    } else if (kind.compare(0, 14, "roundabout_num") == 0) {
        int r = 20;
        int rcy = h / 2 - 4;
        for (int deg = 0; deg < 360; deg += 2) {
            double a = deg * 3.14159265 / 180.0;
            int px = (int)std::lround(cx + r * std::cos(a));
            int py = (int)std::lround(rcy + r * std::sin(a));
            /* Match Waze CarPlay shaded circular ring (bright white arc + dimmer grey segments) */
            uint8_t col = ((deg >= 25 && deg <= 75) || (deg >= 195 && deg <= 240)) ? 75 : 245;
            draw_thick_line(g, px, py, px, py, 2, col);
        }
        std::string d = (kind.size() > 15) ? kind.substr(15) : "1";
        const CardFont &df = card_font_road();
        const CardGlyph *dg = card_glyph(df, (uint8_t)d[0]);
        int dw = dg ? (dg->adv16 + 8) / 16 : 8;
        int dh = dg ? dg->h : 14;
        draw_str_roboto(g, df, d, cx - dw / 2, rcy + dh / 2, 255);
    } else if (kind == "arrive") {
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 4; c++)
                if ((r + c) % 2 == 0)
                    draw_thick_line(g, 20 + c * 12, 16 + r * 12, 24 + c * 12, 20 + r * 12, 4, 255);
    }
}

static RgbROI make_card_scene(const std::string &kind, const std::string &dist, const std::string &road,
                              bool night, bool google_green = false)
{
    RgbROI roi(740, 265);
    /* Map background around card */
    for (size_t i = 0; i < roi.rgb.size(); i += 3) {
        roi.rgb[i] = 40; roi.rgb[i + 1] = 85; roi.rgb[i + 2] = 95;
    }
    int bx0 = 132, by0 = 16, bw = 538, bh = 186;
    uint8_t br = google_green ? 15 : (night ? 0 : 250);
    uint8_t bg = google_green ? 95 : (night ? 0 : 250);
    uint8_t bb = google_green ? 52 : (night ? 0 : 250);
    for (int y = by0; y < by0 + bh; y++) {
        for (int x = bx0; x < bx0 + bw; x++) {
            size_t o = ((size_t)y * roi.w + x) * 3;
            roi.rgb[o] = br; roi.rgb[o + 1] = bg; roi.rgb[o + 2] = bb;
        }
    }

    GrayImg icon(92, 92, 0);
    draw_synthetic_arrow(&icon, kind);
    for (int y = 0; y < icon.h; y++) {
        for (int x = 0; x < icon.w; x++) {
            uint8_t v = icon.px[y * icon.w + x];
            if (v > 20) {
                int px = bx0 + 20 + x, py = by0 + 12 + y;
                size_t o = ((size_t)py * roi.w + px) * 3;
                uint8_t c = night ? v : (uint8_t)(255 - v);
                roi.rgb[o] = c; roi.rgb[o + 1] = c; roi.rgb[o + 2] = c;
            }
        }
    }

    GrayImg txt(400, 140, 0);
    draw_str_roboto(&txt, card_font_distance(), dist, 4, 48, 255);
    draw_str_roboto(&txt, card_font_road(), road, 4, 118, 255);
    for (int y = 0; y < txt.h; y++) {
        for (int x = 0; x < txt.w; x++) {
            uint8_t v = txt.px[y * txt.w + x];
            if (v > 20) {
                int px = bx0 + 124 + x, py = by0 + 20 + y;
                if (px >= roi.w || py >= roi.h) continue;
                size_t o = ((size_t)py * roi.w + px) * 3;
                int fg = night ? v : (255 - v);
                int cur = roi.rgb[o];
                int val = night ? std::max(cur, fg) : std::min(cur, fg);
                roi.rgb[o] = roi.rgb[o + 1] = roi.rgb[o + 2] = (uint8_t)val;
            }
        }
    }
    return roi;
}

static RgbROI make_eta_scene(const std::string &line1, const std::string &line2, bool night, bool google_green = false)
{
    RgbROI roi(740, 165);
    /* Left dock 0..120 + frosted ETA card 132..670 */
    for (int y = 0; y < roi.h; y++) {
        for (int x = 0; x < roi.w; x++) {
            size_t o = ((size_t)y * roi.w + x) * 3;
            if (x < 120) { roi.rgb[o] = 28; roi.rgb[o + 1] = 36; roi.rgb[o + 2] = 44; }
            else if (google_green) { roi.rgb[o] = 24; roi.rgb[o + 1] = 128; roi.rgb[o + 2] = 56; }
            else if (night) { roi.rgb[o] = 38; roi.rgb[o + 1] = 74; roi.rgb[o + 2] = 68; }
            else { roi.rgb[o] = 235; roi.rgb[o + 1] = 238; roi.rgb[o + 2] = 242; }
        }
    }
    GrayImg txt(500, 120, 0);
    draw_str_roboto(&txt, card_font_distance(), line1, 10, 42, 255);
    draw_str_roboto(&txt, card_font_road(), line2, 10, 92, 255);
    for (int y = 0; y < txt.h; y++) {
        for (int x = 0; x < txt.w; x++) {
            uint8_t v = txt.px[y * txt.w + x];
            if (v > 25) {
                int px = 148 + x, py = 32 + y;
                if (px >= roi.w || py >= roi.h) continue;
                size_t o = ((size_t)py * roi.w + px) * 3;
                if (night) {
                    roi.rgb[o] = std::max<uint8_t>(roi.rgb[o], v);
                    roi.rgb[o + 1] = std::max<uint8_t>(roi.rgb[o + 1], v);
                    roi.rgb[o + 2] = std::max<uint8_t>(roi.rgb[o + 2], v);
                } else {
                    uint8_t d = (uint8_t)(255 - v);
                    roi.rgb[o] = std::min<uint8_t>(roi.rgb[o], d);
                    roi.rgb[o + 1] = std::min<uint8_t>(roi.rgb[o + 1], d);
                    roi.rgb[o + 2] = std::min<uint8_t>(roi.rgb[o + 2], d);
                }
            }
        }
    }
    return roi;
}

static void write_bgra_frame(const std::string &path, const RgbROI &top, const RgbROI &bot)
{
    std::vector<uint8_t> bgra((size_t)1920 * 720 * 4, 0);
    for (int y = 0; y < top.h; y++) {
        for (int x = 0; x < top.w; x++) {
            size_t si = ((size_t)y * top.w + x) * 3;
            size_t di = ((size_t)y * 1920 + x) * 4;
            bgra[di + 0] = top.rgb[si + 2];
            bgra[di + 1] = top.rgb[si + 1];
            bgra[di + 2] = top.rgb[si + 0];
            bgra[di + 3] = 255;
        }
    }
    for (int y = 0; y < bot.h; y++) {
        for (int x = 0; x < bot.w; x++) {
            size_t si = ((size_t)y * bot.w + x) * 3;
            size_t di = ((size_t)(555 + y) * 1920 + x) * 4;
            bgra[di + 0] = bot.rgb[si + 2];
            bgra[di + 1] = bot.rgb[si + 1];
            bgra[di + 2] = bot.rgb[si + 0];
            bgra[di + 3] = 255;
        }
    }
    std::ofstream ofs(path.c_str(), std::ios::binary);
    ofs.write(reinterpret_cast<const char *>(bgra.data()), (std::streamsize)bgra.size());
}

int main()
{
    WazeTemplates tpls;

    std::string fmt;
    int m = -1;
    ok("distance parser handles m/km/ft/mi and comma",
       parse_waze_distance("450 m", &fmt, &m) && fmt == "450 m" && m == 450 &&
       parse_waze_distance("1,4km", &fmt, &m) && fmt == "1.4 km" && m == 1400 &&
       parse_waze_distance("500ft", &fmt, &m) && fmt == "500 ft" && m == 152 &&
       parse_waze_distance("0.5 mi", &fmt, &m) && fmt == "0.5 mi" && m == 805 &&
       !parse_waze_distance("07 m", &fmt, &m));

    std::string hhmm;
    int hr = -1, mn = -1;
    ok("ETA clock parser handles 24h and 12h AM/PM",
       parse_waze_eta_clock("7:08 arrival", &hhmm, &hr, &mn) && hhmm == "07:08" && hr == 7 && mn == 8 &&
       parse_waze_eta_clock("19:45 przyjazd", &hhmm, &hr, &mn) && hhmm == "19:45" &&
       parse_waze_eta_clock("2:15 PM", &hhmm, &hr, &mn) && hhmm == "14:15");

    int rsec = -1, rm = -1;
    parse_waze_eta_remaining("1 h 25 min 142 km", &rsec, &rm);
    ok("ETA remaining parser handles hours+min and km", rsec == 5100 && rm == 142000);

    const char *kinds[] = {"straight", "left", "right", "slight_left", "sharp_right", "uturn_left", "roundabout_1", "arrive"};
    int icon_ok = 0;
    for (int night = 0; night < 2; night++) {
        for (const char *k : kinds) {
            RgbROI scene = make_card_scene(k, "450 m", "Main St", night == 1);
            TurnCardReading r = read_waze_turn_card_rgb(scene, tpls);
            if (r.valid && r.maneuver == k && r.distance == "450 m" && r.dist_m == 450) icon_ok++;
            else std::printf("   mismatch night=%d want=%s got valid=%d man=%s dist=%s\n",
                             night, k, (int)r.valid, r.maneuver.c_str(), r.distance.c_str());
        }
    }
    ok("turn card reads all maneuvers + 450 m day & night", icon_ok == 16);

    TurnCardReading gcard = read_waze_turn_card_rgb(make_card_scene("right", "300 m", "Test", true, true), tpls);
    ok("green Google Maps top banner is rejected by Waze reader", !gcard.valid);

    EtaCardReading en = read_waze_eta_card_rgb(make_eta_scene("07:08", "39 min 11 km", true), tpls);
    if (!(en.valid && en.eta_text == "07:08" && en.remain_sec == 2340 && en.remain_m == 11000)) {
        std::printf("   ETA night got valid=%d text='%s' sec=%d m=%d\n",
                    (int)en.valid, en.eta_text.c_str(), en.remain_sec, en.remain_m);
    }
    ok("ETA night pill reads 07:08 + 39 min + 11 km",
       en.valid && en.eta_text == "07:08" && en.remain_sec == 2340 && en.remain_m == 11000);

    EtaCardReading ed = read_waze_eta_card_rgb(make_eta_scene("19:45", "1 h 12 min 48 km", false), tpls);
    ok("ETA day pill reads 19:45 + 72 min + 48 km",
       ed.valid && ed.eta_text == "19:45" && ed.remain_sec == 4320 && ed.remain_m == 48000);

    EtaCardReading eg = read_waze_eta_card_rgb(make_eta_scene("14:20", "15 min 8 km", true, true), tpls);
    ok("green Google Maps bottom ETA pill is rejected", !eg.valid);

    /* Thick rounded SF Pro-style colon dots where lower dot edge grazes mid1 row */
    {
        RgbROI esf = make_eta_scene("14:32", "18 min 9.4 km", true);
        int col_x0 = -1, col_x1 = -1;
        for (int x = 148 + 30; x < 148 + 75; x++) {
            int col_hits = 0;
            for (int y = 32 + 12; y < 32 + 48; y++) {
                if (esf.rgb[((size_t)y * esf.w + x) * 3] > 200) col_hits++;
            }
            if (col_hits > 0 && col_hits <= 13) {
                if (col_x0 < 0) col_x0 = x;
                col_x1 = x;
            } else if (col_x0 >= 0 && col_x1 - col_x0 <= 6) {
                break;
            } else {
                col_x0 = -1;
            }
        }
        int mid_y = 32 + 34;
        if (col_x0 >= 0) {
            for (int x = col_x0; x <= col_x1; x++) {
                int p = (mid_y * esf.w + x) * 3;
                esf.rgb[p] = esf.rgb[p + 1] = esf.rgb[p + 2] = 248;
            }
        }
        EtaCardReading er = read_waze_eta_card_rgb(esf, tpls);
        ok("ETA pill accepts SF Pro-style rounded colon with 1px middle border edge",
           col_x0 >= 0 && er.valid && er.eta_text == "14:32");
    }

    /* Narrow translucent Day & Night ETA pills over bright/contrasting map regions + Polish "u celu" */
    {
        auto make_narrow_translucent_eta = [&](bool night, const std::string &l1, const std::string &l2) -> RgbROI {
            RgbROI roi(740, 165);
            for (int y = 0; y < roi.h; y++) {
                for (int x = 0; x < roi.w; x++) {
                    size_t o = ((size_t)y * roi.w + x) * 3;
                    if (x < 112) {
                        roi.rgb[o] = 18; roi.rgb[o + 1] = 20; roi.rgb[o + 2] = 26;
                    } else if (x >= 132 && x < 445 && y >= 24 && y < 142) {
                        bool road = (std::abs((y - 24) - (x - 210) / 2) <= 10);
                        uint8_t br = night ? (road ? 56 : 26) : (road ? 250 : 228);
                        uint8_t bg = night ? (road ? 68 : 30) : (road ? 250 : 232);
                        uint8_t bb = night ? (road ? 92 : 36) : (road ? 252 : 236);
                        roi.rgb[o] = br; roi.rgb[o + 1] = bg; roi.rgb[o + 2] = bb;
                    } else if (night) {
                        bool park = x >= 445;
                        roi.rgb[o] = park ? 35 : 95; roi.rgb[o + 1] = park ? 120 : 135; roi.rgb[o + 2] = park ? 90 : 165;
                    } else {
                        roi.rgb[o] = 152; roi.rgb[o + 1] = 178; roi.rgb[o + 2] = 148;
                    }
                }
            }
            GrayImg txt(400, 120, 0);
            draw_str_roboto(&txt, card_font_distance(), l1, 10, 42, 255);
            draw_str_roboto(&txt, card_font_road(), l2, 10, 90, 255);
            for (int y = 0; y < txt.h; y++) {
                for (int x = 0; x < txt.w; x++) {
                    uint8_t v = txt.px[y * txt.w + x];
                    if (v > 25) {
                        int px = 146 + x, py = 28 + y;
                        if (px >= 445 || py >= roi.h) continue;
                        size_t o = ((size_t)py * roi.w + px) * 3;
                        if (night) {
                            roi.rgb[o] = std::max<uint8_t>(roi.rgb[o], v);
                            roi.rgb[o + 1] = std::max<uint8_t>(roi.rgb[o + 1], v);
                            roi.rgb[o + 2] = std::max<uint8_t>(roi.rgb[o + 2], v);
                        } else {
                            uint8_t d = (uint8_t)(255 - v);
                            roi.rgb[o] = std::min<uint8_t>(roi.rgb[o], d);
                            roi.rgb[o + 1] = std::min<uint8_t>(roi.rgb[o + 1], d);
                            roi.rgb[o + 2] = std::min<uint8_t>(roi.rgb[o + 2], d);
                        }
                    }
                }
            }
            return roi;
        };
        EtaCardReading rn = read_waze_eta_card_rgb(make_narrow_translucent_eta(true, "09:45 u celu", "12 min 4,9 km"), tpls);
        EtaCardReading rd = read_waze_eta_card_rgb(make_narrow_translucent_eta(false, "09:45 u celu", "12 min 4,9 km"), tpls);
        ok("narrow translucent Day & Night ETA pills over textured map read 09:45 u celu + 12 min 4.9 km",
           rn.valid && rn.eta_text == "09:45" && rn.remain_sec == 720 && rn.remain_m == 4900 &&
           rd.valid && rd.eta_text == "09:45" && rd.remain_sec == 720 && rd.remain_m == 4900);
    }

    /* Cluster map route + arrow at 1632x720 FullView scale (1.5x 1088x480) */
    {
        int W = 1632, H = 720;
        std::vector<uint8_t> atlas((size_t)W * (H + H / 2), 40);
        std::fill(atlas.begin() + (size_t)W * H, atlas.end(), 128);
        /* Paint cyan route going up center x=816 from y=460 to y=200 then curving right to x=960 */
        auto paint_cyan = [&](int x, int y, int r) {
            for (int dy = -r; dy <= r; dy++)
                for (int dx = -r; dx <= r; dx++) {
                    int px = x + dx, py = y + dy;
                    if (px < 0 || py < 0 || px >= W || py >= H) continue;
                    atlas[(size_t)py * W + px] = 175;
                    size_t uv_row = (size_t)H + (size_t)(py / 2);
                    atlas[uv_row * W + (size_t)(px / 2)] = 180;
                    atlas[uv_row * W + (size_t)(W / 2 + px / 2)] = 42;
                }
        };
        for (int y = 460; y >= 210; y -= 2) paint_cyan(816, y, 8);
        for (int x = 816; x <= 960; x += 2) paint_cyan(x, 210, 8);
        GeoRouteReading gr = trace_waze_cluster_route(atlas.data(), W, H);
        ok("1632x720 scaled RouteTrace detects cyan route bend right", gr.found && gr.bend_side == "right" && !gr.passed);
    }

    /* Waze purple/violet route ribbon on daytime cluster map (Y~77, U~207, V~137) */
    {
        int W = 1632, H = 720;
        std::vector<uint8_t> atlas((size_t)W * (H + H / 2), 210);
        std::fill(atlas.begin() + (size_t)W * H, atlas.end(), 128);
        auto paint_purple = [&](int x, int y, int r) {
            for (int dy = -r; dy <= r; dy++)
                for (int dx = -r; dx <= r; dx++) {
                    int px = x + dx, py = y + dy;
                    if (px < 0 || py < 0 || px >= W || py >= H) continue;
                    atlas[(size_t)py * W + px] = 77;
                    size_t uv_row = (size_t)H + (size_t)(py / 2);
                    atlas[uv_row * W + (size_t)(px / 2)] = 207;
                    atlas[uv_row * W + (size_t)(W / 2 + px / 2)] = 137;
                }
        };
        for (int y = 460; y >= 210; y -= 2) paint_purple(816, y, 8);
        for (int x = 816; x >= 660; x -= 2) paint_purple(x, 210, 8);
        GeoRouteReading gp = trace_waze_cluster_route(atlas.data(), W, H);
        ok("1632x720 scaled RouteTrace detects purple/violet Waze daytime route left", gp.found && gp.bend_side == "left" && !gp.passed);
    }

    /* Scrolling CarPlay UI without valid distance / ETA remaining must be rejected */
    {
        TurnCardReading no_dist = read_waze_turn_card_rgb(make_card_scene("left", "Scroll UI", "Podcast", true), tpls);
        ok("CarPlay dark UI card without numeric turn distance is rejected", !no_dist.valid);

        EtaCardReading clock_only = read_waze_eta_card_rgb(make_eta_scene("19:27", "Now Playing", true), tpls);
        ok("CarPlay clock-only bottom card parses no remaining duration/distance",
           !clock_only.valid || (clock_only.remain_sec < 0 && clock_only.remain_m < 0));

        /* Full WazeNavExtractor rejects clock-only bottom frame when neither cluster route nor Turn Card is active */
        std::string tmp_fifo = "/tmp/woc_idle_gate_" + std::to_string((int)getpid()) + ".fifo";
        std::string tmp_sh = "/tmp/woc_idle_gate_" + std::to_string((int)getpid()) + ".sh";
        std::string tmp_bgra = "/tmp/woc_idle_gate_" + std::to_string((int)getpid()) + ".bgra";
        RgbROI c_no_dist = make_card_scene("left", "Scroll UI", "Podcast", true);
        RgbROI e_clock_only = make_eta_scene("19:27", "Now Playing", true);
        write_bgra_frame(tmp_bgra, c_no_dist, e_clock_only);
        {
            std::ofstream sfs(tmp_sh.c_str());
            sfs << "#!/bin/sh\nFIFO=\"\"; for a in \"$@\"; do FIFO=\"$a\"; done\n"
                << "cat " << tmp_bgra << " > \"$FIFO\" 2>/dev/null\nexec sleep 5\n";
        }
        ::chmod(tmp_sh.c_str(), 0755);
        WazeScreenGrab ig(tmp_fifo, 4, tmp_sh);
        ig.set_enabled(true);
        ScreenCropPair ip;
        bool igot = false;
        for (int i = 0; i < 40; i++) { if (ig.take(&ip)) { igot = true; break; } usleep(50000); }
        ig.set_enabled(false);
        ::unlink(tmp_fifo.c_str()); ::unlink(tmp_sh.c_str()); ::unlink(tmp_bgra.c_str());
        TurnCardReading rc = igot ? read_waze_turn_card_rgb(ip.top, tpls) : TurnCardReading();
        EtaCardReading re = igot ? read_waze_eta_card_rgb(ip.bot, tpls) : EtaCardReading();
        ok("idle CarPlay scroll frame yields no valid Turn Card and no ETA remaining data",
           igot && !rc.valid && (!re.valid || (re.remain_sec < 0 && re.remain_m < 0)));

        TurnCardReading bold_street = read_waze_turn_card_rgb(make_card_scene("uturn_left", "350 m", "Okopowa", true), tpls);
        ok("turn card reads street name cleanly alongside distance",
           bold_street.valid && bold_street.maneuver == "uturn_left" && bold_street.dist_m == 350 && bold_street.road == "Okopowa");

        TurnCardReading rb_n1 = read_waze_turn_card_rgb(make_card_scene("roundabout_num_1", "320 m", "Zielona", true), tpls);
        TurnCardReading rb_n3 = read_waze_turn_card_rgb(make_card_scene("roundabout_num_3", "30 m", "Jakuszyce", true), tpls);
        TurnCardReading rb_d2 = read_waze_turn_card_rgb(make_card_scene("roundabout_num_2", "180 m", "Krakow", false), tpls);
        ok("Waze numbered-ring roundabout icons detect exit digits 1..3 in day and night cards",
           rb_n1.valid && rb_n1.maneuver == "roundabout_1" && rb_n1.roundabout_exit == 1 && rb_n1.dist_m == 320 &&
           rb_n3.valid && rb_n3.maneuver == "roundabout_3" && rb_n3.roundabout_exit == 3 && rb_n3.dist_m == 30 &&
           rb_d2.valid && rb_d2.maneuver == "roundabout_2" && rb_d2.roundabout_exit == 2 && rb_d2.dist_m == 180);
    }

    /* MapArrow white junction arrow on 1632x720 */
    {
        int W = 1632, H = 720;
        std::vector<uint8_t> yplane((size_t)W * H, 45);
        GrayImg crop(100, 100, 0);
        draw_synthetic_arrow(&crop, "left");
        for (int y = 0; y < 100; y++)
            for (int x = 0; x < 100; x++)
                if (crop.px[y * 100 + x] > 180)
                    yplane[(size_t)(300 + y) * W + (766 + x)] = 250;
        MapArrowReading mr = read_waze_map_arrow(yplane.data(), W, H);
        ok("1632x720 scaled MapArrow reads white junction arrow left", mr.found && mr.maneuver == "left");
    }

    WazeNavSnapshot snap;
    snap.live = true;
    snap.route = true;
    snap.card_visible = true;
    snap.source = "card";
    snap.card.valid = true;
    snap.card.maneuver = "left";
    snap.card.distance = "80 m";
    snap.card.dist_m = 80;
    snap.eta.valid = true;
    snap.eta.eta_text = "07:08";
    snap.eta.eta_hour = 7;
    snap.eta.eta_min = 8;
    snap.eta.remain_sec = 2340;
    snap.eta.remain_m = 11000;
    std::string j = serialize_waze_nav_json(snap);
    ok("waze_nav.json serialization includes maneuver, dist_m, eta_text, remain_sec, remain_m",
       j.find("\"maneuver\":\"left\"") != std::string::npos &&
       j.find("\"dist_m\":80") != std::string::npos &&
       j.find("\"eta_text\":\"07:08\"") != std::string::npos &&
       j.find("\"remain_sec\":2340") != std::string::npos &&
       j.find("\"remain_m\":11000") != std::string::npos);

    /* Live WazeScreenGrab posix_spawn + XDG_RUNTIME_DIR + O_RDWR FIFO + BGRA crop integration */
    {
        int pid_id = (int)getpid();
        std::string pfx = "/tmp/woc_grab_test_" + std::to_string(pid_id);
        std::string fifo_p = pfx + ".fifo";
        std::string frame_p = pfx + ".bgra";
        std::string env_p = pfx + ".env";
        std::string script_p = pfx + ".sh";

        RgbROI top_scene = make_card_scene("left", "450 m", "Main St", true);
        RgbROI bot_scene = make_eta_scene("07:08", "39 min 11 km", true);
        write_bgra_frame(frame_p, top_scene, bot_scene);
        {
            std::ofstream sfs(script_p.c_str());
            sfs << "#!/bin/sh\n"
                << "env > " << env_p << "\n"
                << "FIFO=\"\"; for a in \"$@\"; do FIFO=\"$a\"; done\n"
                << "cat " << frame_p << " > \"$FIFO\" 2>/dev/null\n"
                << "exec sleep 5\n";
        }
        ::chmod(script_p.c_str(), 0755);

        WazeScreenGrab grab(fifo_p, 4, script_p);
        grab.set_enabled(true);
        ScreenCropPair pair;
        bool got_pair = false;
        for (int i = 0; i < 40; i++) {
            if (grab.take(&pair)) { got_pair = true; break; }
            usleep(50000);
        }
        int grab_st = grab.state();
        grab.set_enabled(false);
        for (int i = 0; i < 30 && grab.state() != 0; i++) usleep(50000);
        int stopped_st = grab.state();

        /* Re-enabling after SOME/IP yields must spawn a fresh grabber and deliver another frame cleanly. */
        grab.set_enabled(true);
        ScreenCropPair pair2;
        bool got_pair2 = false;
        for (int i = 0; i < 40; i++) {
            if (grab.take(&pair2)) { got_pair2 = true; break; }
            usleep(50000);
        }
        int restart_st = grab.state();
        grab.set_enabled(false);

        std::string env_txt;
        {
            std::ifstream ifs(env_p.c_str());
            env_txt.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
        }
        TurnCardReading gc = got_pair ? read_waze_turn_card_rgb(pair.top, tpls) : TurnCardReading();
        EtaCardReading ge = got_pair ? read_waze_eta_card_rgb(pair.bot, tpls) : EtaCardReading();
        TurnCardReading gc2 = got_pair2 ? read_waze_turn_card_rgb(pair2.top, tpls) : TurnCardReading();
        ok("WazeScreenGrab passes XDG_RUNTIME_DIR, captures BGRA FIFO frame & decodes Turn Card + ETA",
           got_pair && grab_st == 6 &&
           env_txt.find("XDG_RUNTIME_DIR=") != std::string::npos &&
           gc.valid && gc.maneuver == "left" && gc.dist_m == 450 &&
           ge.valid && ge.eta_text == "07:08" && ge.remain_sec == 2340 && ge.remain_m == 11000);
        ok("WazeScreenGrab stops cleanly (state=0) and resumes capture when re-enabled",
           stopped_st == 0 && got_pair2 && restart_st == 6 && gc2.valid && gc2.dist_m == 450);

        ::unlink(fifo_p.c_str());
        ::unlink(frame_p.c_str());
        ::unlink(env_p.c_str());
        ::unlink(script_p.c_str());
    }

    std::printf(failures ? "%d FAILED\n" : "all waze_nav_vision tests passed\n", failures);
    return failures ? 1 : 0;
}
