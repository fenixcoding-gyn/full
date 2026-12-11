// SPDX-License-Identifier: GPL-3.0-or-later
/* Standalone host vision probe for the simulator (bench/server.js & tests).
 * Compiles directly against native/waze_nav/src/waze_nav_vision.cpp + bench/waze_shim/. */
#include "waze_nav_vision.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace woc;

namespace {

std::string json_str(const std::string &s)
{
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back((char)c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c >= 0x20) {
            out.push_back((char)c);
        }
    }
    out.push_back('"');
    return out;
}

/* Synthesize a genuine 1088x480 I420 cluster-map YUV frame for C++ read_waze_map_arrow +
 * trace_waze_cluster_route testing during simulated backgrounded-CarPlay video playback. */
std::vector<uint8_t> build_synthetic_cluster_yuv(const std::string &mode)
{
    const int W = 1088, H = 480;
    const size_t y_sz = (size_t)W * H;
    const size_t u_sz = (size_t)(W / 2) * (H / 2);
    /* I420 / atlas layout matching waze_nav_vision.cpp lines 1558-1560:
     * UV rows start right after Y (stride = W, left half U, right half V). */
    std::vector<uint8_t> yuv((size_t)(H + H / 2) * W, 24);
    for (size_t r = 0; r < (size_t)H / 2; r++) {
        uint8_t *row = yuv.data() + ((size_t)H + r) * W;
        std::memset(row, 128, W);
    }
    (void)y_sz;
    (void)u_sz;

    auto set_y = [&](int x, int y, uint8_t v) {
        if (x >= 0 && y >= 0 && x < W && y < H)
            yuv[(size_t)y * W + x] = v;
    };
    auto set_yuv = [&](int x, int y, uint8_t yy, uint8_t uu, uint8_t vv) {
        if (x < 0 || y < 0 || x >= W || y >= H) return;
        yuv[(size_t)y * W + x] = yy;
        size_t uv_row = (size_t)H + (size_t)(y / 2);
        yuv[uv_row * W + (size_t)(x / 2)] = uu;
        yuv[uv_row * W + (size_t)(W / 2 + x / 2)] = vv;
    };
    auto draw_thick_cyan = [&](int x0, int y0, int x1, int y1, int rad) {
        int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0)) + 1;
        for (int s = 0; s <= steps; s++) {
            float t = steps > 0 ? (float)s / steps : 0.0f;
            int cx = (int)std::lround(x0 + (x1 - x0) * t);
            int cy = (int)std::lround(y0 + (y1 - y0) * t);
            for (int dy = -rad; dy <= rad; dy++) {
                for (int dx = -rad; dx <= rad; dx++) {
                    if (dx * dx + dy * dy <= rad * rad)
                        set_yuv(cx + dx, cy + dy, 185, 212, 42);
                }
            }
        }
    };
    auto draw_thick_y = [&](int x0, int y0, int x1, int y1, int rad) {
        int steps = std::max(std::abs(x1 - x0), std::abs(y1 - y0)) + 1;
        for (int s = 0; s <= steps; s++) {
            float t = steps > 0 ? (float)s / steps : 0.0f;
            int cx = (int)std::lround(x0 + (x1 - x0) * t);
            int cy = (int)std::lround(y0 + (y1 - y0) * t);
            for (int dy = -rad; dy <= rad; dy++) {
                for (int dx = -rad; dx <= rad; dx++) {
                    if (dx * dx + dy * dy <= rad * rad)
                        set_y(cx + dx, cy + dy, 248);
                }
            }
        }
    };

    /* Forward car-ahead cyan route stem (y=316..140, bend at y=140). */
    if (mode == "approach_left" || mode == "approach_right" || mode == "straight") {
        draw_thick_cyan(544, 316, 544, 140, 10);
        if (mode == "approach_left") {
            draw_thick_cyan(544, 140, 410, 140, 10);
            /* Map junction arrow inside read_waze_map_arrow ROI (x: 364..724, y: 180..278) */
            draw_thick_y(562, 266, 562, 212, 5);
            draw_thick_y(562, 212, 502, 212, 5);
            draw_thick_y(518, 198, 496, 212, 4);
            draw_thick_y(518, 226, 496, 212, 4);
        } else if (mode == "approach_right") {
            draw_thick_cyan(544, 140, 678, 140, 10);
            draw_thick_y(526, 266, 526, 212, 5);
            draw_thick_y(526, 212, 586, 212, 5);
            draw_thick_y(570, 198, 592, 212, 4);
            draw_thick_y(570, 226, 592, 212, 4);
        } else {
            draw_thick_cyan(544, 140, 544, 48, 10);
        }
    } else if (mode == "passed") {
        /* Immediate turn right at the chevron (dy_m <= 36 && eff_dx_m >= 24) -> geo.passed=true */
        draw_thick_cyan(544, 304, 544, 286, 8);
        draw_thick_cyan(544, 286, 678, 286, 8);
    }
    return yuv;
}

struct StreamTracker {
    WazeNavSnapshot snap;
    TurnCardReading pending_card;
    TurnCardReading held_card;
    int card_agree = 0;
    int64_t card_hold_until_ms = 0;
    int miss_card_streak = 0;
    EtaCardReading pending_eta;
    int eta_agree = 0;

    void reset()
    {
        snap = WazeNavSnapshot();
        pending_card = TurnCardReading();
        held_card = TurnCardReading();
        card_agree = 0;
        card_hold_until_ms = 0;
        miss_card_streak = 0;
        pending_eta = EtaCardReading();
        eta_agree = 0;
    }

    void process(int64_t ts_ms, const RgbROI &top, const RgbROI &bot, bool single_shot,
                 bool live, bool someip_guided, const std::string &yuv_mode,
                 const WazeTemplates &tpls, TurnCardReading *raw_card_out,
                 EtaCardReading *raw_eta_out)
    {
        snap.ts_ms = ts_ms;
        snap.live = live;
        snap.someip_guided = someip_guided;

        if (!yuv_mode.empty() && yuv_mode != "none") {
            std::vector<uint8_t> yuv = build_synthetic_cluster_yuv(yuv_mode);
            snap.map_arrow = read_waze_map_arrow(yuv.data(), 1088, 480);
            snap.geo = trace_waze_cluster_route(yuv.data(), 1088, 480);
        } else {
            snap.map_arrow = MapArrowReading();
            snap.geo = GeoRouteReading();
        }

        TurnCardReading c = read_waze_turn_card_rgb(top, tpls);
        EtaCardReading e = read_waze_eta_card_rgb(bot, tpls);
        if (raw_card_out) *raw_card_out = c;
        if (raw_eta_out) *raw_eta_out = e;

        if (single_shot) {
            if (c.valid) {
                held_card = c;
                card_hold_until_ms = ts_ms + 3000;
                snap.card = c;
                snap.card_visible = true;
                snap.source = "card";
                pending_card = c;
                card_agree = 2;
                miss_card_streak = 0;
            } else {
                snap.card = TurnCardReading();
                snap.card_visible = false;
                snap.source = snap.map_arrow.found ? "map" : "";
            }
            if (e.valid) {
                snap.eta = e;
                pending_eta = e;
                eta_agree = 2;
            } else {
                snap.eta = EtaCardReading();
            }
        } else {
            if (c.valid) {
                miss_card_streak = 0;
                if (c == pending_card) card_agree++;
                else { pending_card = c; card_agree = 1; }
                if (card_agree >= 2) {
                    held_card = c;
                    card_hold_until_ms = ts_ms + 3000;
                    snap.card = c;
                    snap.card_visible = true;
                    snap.source = "card";
                }
            } else {
                miss_card_streak++;
                if (miss_card_streak >= 2) snap.card_visible = false;
                if (held_card.valid && ts_ms <= card_hold_until_ms) {
                    snap.card = held_card;
                    snap.source = "hold";
                } else {
                    snap.card = TurnCardReading();
                    snap.source = snap.map_arrow.found ? "map" : "";
                }
            }

            if (e.valid) {
                /* Require 2-frame agreement on the arrival clock so changing/noisy remaining min/km in video never starves ETA */
                if (pending_eta.valid && e.eta_text == pending_eta.eta_text) eta_agree++;
                else { pending_eta = e; eta_agree = 1; }
                if (eta_agree >= 2) {
                    if (e.remain_sec < 0) {
                        if (pending_eta.valid && pending_eta.eta_text == e.eta_text && pending_eta.remain_sec >= 0)
                            e.remain_sec = pending_eta.remain_sec;
                        else if (snap.eta.valid && snap.eta.eta_text == e.eta_text)
                            e.remain_sec = snap.eta.remain_sec;
                    }
                    if (e.remain_m < 0) {
                        if (pending_eta.valid && pending_eta.eta_text == e.eta_text && pending_eta.remain_m >= 0)
                            e.remain_m = pending_eta.remain_m;
                        else if (snap.eta.valid && snap.eta.eta_text == e.eta_text)
                            e.remain_m = snap.eta.remain_m;
                    }
                    snap.eta = e;
                }
            } else if (!snap.card_visible && !snap.geo.found && !snap.map_arrow.found) {
                if (miss_card_streak_exceeded()) snap.eta = EtaCardReading();
            }
        }

        snap.route = snap.card.valid || snap.eta.valid || snap.geo.found ||
                     snap.geo.seed_covered || snap.map_arrow.found;
    }

    bool miss_card_streak_exceeded() const
    {
        return miss_card_streak >= 8 && !snap.geo.seed_covered;
    }
};

}  // namespace

int main()
{
    WazeTemplates tpls;
    StreamTracker tracker;

    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        if (line == "QUIT") break;

        std::istringstream is(line);
        std::string cmd;
        is >> cmd;
        if (cmd == "RESET") {
            tracker.reset();
            std::cout << "{\"ok\":true}\n" << std::flush;
            continue;
        }
        if (cmd != "FRAME") {
            std::cout << "{\"error\":\"unknown command\"}\n" << std::flush;
            continue;
        }

        int64_t ts_ms = 0;
        int tw = 0, th = 0, bw = 0, bh = 0;
        int single_shot = 1, live = 1, someip_guided = 0, reset_flag = 0;
        std::string yuv_mode = "none";
        is >> ts_ms >> tw >> th >> bw >> bh >> single_shot >> live >> someip_guided >> yuv_mode >> reset_flag;
        if (tw <= 0 || th <= 0 || bw <= 0 || bh <= 0 || tw > 1920 || th > 720 || bw > 1920 || bh > 720) {
            std::cout << "{\"error\":\"bad dims\"}\n" << std::flush;
            continue;
        }

        RgbROI top(tw, th);
        RgbROI bot(bw, bh);
        if (!std::cin.read(reinterpret_cast<char *>(top.rgb.data()), (std::streamsize)top.rgb.size()) ||
            !std::cin.read(reinterpret_cast<char *>(bot.rgb.data()), (std::streamsize)bot.rgb.size())) {
            break;
        }

        if (reset_flag || single_shot) tracker.reset();

        TurnCardReading raw_card;
        EtaCardReading raw_eta;
        tracker.process(ts_ms, top, bot, single_shot != 0, live != 0, someip_guided != 0,
                        yuv_mode, tpls, &raw_card, &raw_eta);

        std::ostringstream out;
        out << "{\"snapshot\":" << serialize_waze_nav_json(tracker.snap)
            << ",\"raw_card\":{\"valid\":" << (raw_card.valid ? "true" : "false")
            << ",\"night\":" << (raw_card.night_card ? "true" : "false")
            << ",\"maneuver\":" << json_str(raw_card.maneuver)
            << ",\"exit\":" << raw_card.roundabout_exit
            << ",\"distance\":" << json_str(raw_card.distance)
            << ",\"dist_m\":" << raw_card.dist_m
            << ",\"road\":" << json_str(raw_card.road)
            << ",\"shield\":" << json_str(raw_card.shield)
            << ",\"icon_score\":" << raw_card.icon_score
            << ",\"dist_score\":" << raw_card.dist_score
            << "},\"raw_eta\":{\"valid\":" << (raw_eta.valid ? "true" : "false")
            << ",\"eta_text\":" << json_str(raw_eta.eta_text)
            << ",\"remain_sec\":" << raw_eta.remain_sec
            << ",\"remain_m\":" << raw_eta.remain_m
            << ",\"score\":" << raw_eta.score
            << "}}\n";
        std::cout << out.str() << std::flush;
    }
    return 0;
}
