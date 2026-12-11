// SPDX-License-Identifier: GPL-3.0-or-later
/* Waze navigation visual extractor for BMW iDrive 7 MGU (modelled after
 * JustAnotherPU/waze-hud and extended with CarPlay ETA pill extraction,
 * out-of-the-box Roboto-calibrated OCR + icon geometry, and 1632x720
 * FullView scaling).
 *
 * Reads:
 *   1. Center-screen CarPlay Waze Turn Card & bottom-left ETA Pill via
 *      ScreenGrab (/usr/bin/winston-grabber --screen=center).
 *   2. Decoded cluster Waze video stream (I420 atlas) for the white junction
 *      arrow ahead of the chevron (MapArrowReader) and the cyan route ribbon
 *      (RouteTrace).
 *
 * Outputs a structured WazeNavReading snapshot written atomically to
 * /run/waze-on-cluster/waze_nav.json for Cockpit+ (`id7_cockpit_plus`).
 */
#ifndef WOC_WAZE_NAV_VISION_H
#define WOC_WAZE_NAV_VISION_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace woc {

struct GrayImg {
    int w = 0;
    int h = 0;
    std::vector<uint8_t> px;

    GrayImg() = default;
    GrayImg(int w_, int h_, uint8_t fill = 0) : w(w_), h(h_), px((size_t)w_ * h_, fill) {}
    bool empty() const { return w <= 0 || h <= 0 || px.empty(); }
};

struct RgbROI {
    int w = 0;
    int h = 0;
    /* Interleaved RGB (3 bytes/px) so chroma checks distinguish Waze monochrome
     * turn cards & frosted ETA pills from Google Maps / Apple Maps banners. */
    std::vector<uint8_t> rgb;

    RgbROI() = default;
    RgbROI(int w_, int h_) : w(w_), h(h_), rgb((size_t)w_ * h_ * 3, 0) {}
    bool empty() const { return w <= 0 || h <= 0 || rgb.empty(); }
    GrayImg to_luma() const;
};

struct ScreenCropPair {
    RgbROI top;   /* Top-left CarPlay card band (0..740, 0..265 on 1920x720) */
    RgbROI bot;   /* Bottom-left CarPlay ETA pill band (0..740, 555..720 on 1920x720) */
    bool valid() const { return !top.empty() && !bot.empty(); }
};

struct TurnCardReading {
    bool valid = false;
    bool night_card = true;
    std::string maneuver;   /* straight, slight_left, left, sharp_left, uturn_left, ..., roundabout_1..9, arrive, keep_left/right */
    int roundabout_exit = 0;
    std::string distance;   /* e.g. "450 m", "1.2 km", "500 ft", "0.3 mi" */
    int dist_m = -1;
    std::string road;       /* street name */
    std::string shield;     /* highway shield badge if recognized, e.g. "A4", "E411" */
    float icon_score = 0.0f;
    float dist_score = 0.0f;

    bool operator==(const TurnCardReading &o) const {
        return valid == o.valid && maneuver == o.maneuver &&
               roundabout_exit == o.roundabout_exit && distance == o.distance &&
               dist_m == o.dist_m && road == o.road && shield == o.shield;
    }
    bool operator!=(const TurnCardReading &o) const { return !(*this == o); }
};

struct EtaCardReading {
    bool valid = false;
    std::string eta_text;   /* "HH:MM" 24-hour arrival clock */
    int eta_hour = -1;
    int eta_min = -1;
    int remain_sec = -1;    /* remaining duration in seconds, -1 unknown */
    int remain_m = -1;      /* remaining distance in meters, -1 unknown */
    float score = 0.0f;

    bool operator==(const EtaCardReading &o) const {
        return valid == o.valid && eta_text == o.eta_text &&
               remain_sec == o.remain_sec && remain_m == o.remain_m;
    }
    bool operator!=(const EtaCardReading &o) const { return !(*this == o); }
};

struct MapArrowReading {
    bool found = false;
    std::string maneuver;   /* turn direction read from white arrow on cluster map */
    float angle_deg = 0.0f;
    int cx = 0;
    int cy = 0;
};

struct GeoRouteReading {
    bool found = false;
    bool seed_covered = false;
    bool passed = false;
    int bend_x = 0;
    int bend_y = 0;
    std::string bend_side;  /* "", "left", "right" */
    float bend_angle = 0.0f;
    int arc = 0;
    float conf = 0.0f;
    int dist_px = 0;
};

struct WazeNavSnapshot {
    int64_t ts_ms = 0;
    bool live = false;
    bool someip_guided = false;
    bool route = false;
    bool card_visible = false;
    int capture_state = 0;
    uint64_t capture_frames = 0;
    int64_t capture_age_ms = -1;
    std::string source;     /* "card", "hold", "map", "" */
    TurnCardReading card;
    EtaCardReading eta;
    MapArrowReading map_arrow;
    GeoRouteReading geo;
};

struct NamedTemplate {
    std::string label;
    GrayImg img;
};

/* Template bank holding built-in Apache-2.0 Roboto digit/letter templates
 * plus optional user-supplied PGM templates from hud_templates_dir. */
class WazeTemplates {
public:
    WazeTemplates();
    int load_dir(const std::string &dir, std::string *report = nullptr);

    const std::vector<NamedTemplate> &ext_icons() const { return ext_icons_; }
    const std::vector<NamedTemplate> &ext_dists() const { return ext_dists_; }
    const std::vector<NamedTemplate> &ext_strs() const { return ext_strs_; }

    char match_char(const GrayImg &glyph, const char *allowed, float *out_score,
                    float cap_ratio = 1.0f) const;

private:
    struct CharTpl {
        char ch = 0;
        bool tall = true;
        int w = 0;
        int h = 0;
        float rel_h = 1.0f;
        std::vector<float> vec;        /* 16x20 stretched normalized intensities */
        std::vector<float> aspect_vec; /* 16x20 aspect-preserving centered intensities */
    };

    void init_builtin();
    static std::vector<float> normalize_vec(const GrayImg &g, int tw = 16, int th = 20);
    static std::vector<float> normalize_aspect_vec(const GrayImg &g, int tw = 16, int th = 20);

    std::vector<CharTpl> dist_tpls_;
    std::vector<CharTpl> road_tpls_;
    std::vector<NamedTemplate> ext_icons_;
    std::vector<NamedTemplate> ext_dists_;
    std::vector<NamedTemplate> ext_strs_;
};

/* Parse a recognized distance string (e.g. "450 m", "1.2 km", "500 ft",
 * "0,5 mi") into canonical form and meters. Returns false if invalid. */
bool parse_waze_distance(const std::string &raw, std::string *formatted_out, int *meters_out);

/* Parse ETA Row 1 clock ("7:08 arrival", "19:45", "11:30 PM") into HH:MM 24h. */
bool parse_waze_eta_clock(const std::string &raw, std::string *hhmm_out, int *hour_out, int *min_out);

/* Parse ETA Row 2 duration & distance ("39 min · 11 km", "1 h 12 min · 84 km"). */
void parse_waze_eta_remaining(const std::string &raw, int *remain_sec_out, int *remain_m_out);

/* Classify a Waze turn card maneuver icon (white/dark foreground over card bg). */
std::string classify_waze_icon(const GrayImg &icon_norm, const WazeTemplates &tpls,
                               int *roundabout_exit_out, float *score_out,
                               const GrayImg *icon_mid_gray = nullptr);

/* Read CarPlay Waze Turn Card from an RGB or Gray crop (auto-locates dark/light
 * monochrome banner, extracts icon, distance, shield, street name). */
TurnCardReading read_waze_turn_card_rgb(const RgbROI &roi, const WazeTemplates &tpls);
TurnCardReading read_waze_turn_card_gray(const GrayImg &roi, const WazeTemplates &tpls);

/* Read CarPlay Waze bottom-left ETA pill from an RGB or Gray crop. */
EtaCardReading read_waze_eta_card_rgb(const RgbROI &roi, const WazeTemplates &tpls);
EtaCardReading read_waze_eta_card_gray(const GrayImg &roi, const WazeTemplates &tpls);

/* Read Waze's white turn arrow painted ahead of the chevron on the cluster map I420 Y plane. */
MapArrowReading read_waze_map_arrow(const uint8_t *y_plane, int w, int h);

/* Trace Waze's cyan route ribbon ahead of the chevron on an I420/yuv_atlas frame. */
GeoRouteReading trace_waze_cluster_route(const uint8_t *atlas, int w, int h);

/* Async center-screen grabber spawning /usr/bin/winston-grabber on MGU.
 * Never throws; degrades cleanly when winston-grabber is absent. */
class WazeScreenGrab {
public:
    WazeScreenGrab(std::string fifo_path = "/run/waze-on-cluster/grab.bgra",
                   int fps = 4,
                   std::string grabber_bin = "/usr/bin/winston-grabber");
    ~WazeScreenGrab();

    void set_enabled(bool on);
    bool running() const { return running_.load(); }
    int state() const { return state_.load(); }
    bool take(ScreenCropPair *out);

private:
    void worker();

    std::string fifo_path_;
    int fps_;
    std::string bin_path_;
    std::atomic<bool> wanted_{false};
    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};
    std::atomic<int> state_{0};
    std::thread th_;
    std::mutex mu_;
    ScreenCropPair latest_;
    bool has_new_ = false;
    bool logged_missing_ = false;
};

/* Orchestrates ScreenGrab + Card/ETA readers + Cluster MapArrow/RouteTrace
 * + 2-frame debounce + 3s card hold, producing compact JSON for Cockpit+. */
class WazeNavExtractor {
public:
    WazeNavExtractor(bool enabled = true, int grab_fps = 4,
                     const std::string &templates_dir = "/var/opt/waze-on-cluster/hud-templates",
                     const std::string &grab_fifo = "/run/waze-on-cluster/grab.bgra");
    ~WazeNavExtractor();

    void set_templates_dir(const std::string &dir);
    void update_cluster_frame(const uint8_t *atlas, int w, int h, int64_t now_ms);
    void tick(bool live, bool someip_guided, int64_t now_ms);

    std::string status_json(int64_t now_ms) const;
    WazeNavSnapshot snapshot() const { return snap_; }

private:
    bool enabled_;
    int64_t last_grab_ms_ = -1;
    int64_t last_map_ms_ = -1;
    uint64_t capture_frames_ = 0;
    int64_t card_hold_until_ms_ = 0;

    WazeTemplates tpls_;
    WazeScreenGrab grab_;

    /* 2-frame debounce state */
    TurnCardReading pending_card_;
    int card_agree_ = 0;
    TurnCardReading held_card_;

    EtaCardReading pending_eta_;
    int eta_agree_ = 0;

    int miss_card_streak_ = 0;
    bool route_confirmed_ = false;
    int64_t route_confirmed_until_ms_ = 0;
    WazeNavSnapshot snap_;
};

std::string serialize_waze_nav_json(const WazeNavSnapshot &s);

}  // namespace woc

#endif
