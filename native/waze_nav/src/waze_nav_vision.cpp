// SPDX-License-Identifier: GPL-3.0-or-later
/* Waze navigation visual extractor (waze_nav_vision.cpp). */
#include "waze_nav_vision.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <queue>
#include <sstream>

#include "card_font.h"
#include "log.h"

extern char **environ;

namespace woc {

namespace {

constexpr int kScreenW = 1920;
constexpr int kScreenH = 720;
constexpr int kCropW = 740;
constexpr int kTopCropH = 265;
constexpr int kBotCropY = 555;
constexpr int kBotCropH = 165; /* 555..720 */

uint8_t clamp_u8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

float ncc_vec(const std::vector<float> &a, const std::vector<float> &b)
{
    if (a.size() != b.size() || a.empty()) return -1.0f;
    double ma = 0, mb = 0;
    for (size_t i = 0; i < a.size(); i++) {
        ma += a[i];
        mb += b[i];
    }
    ma /= (double)a.size();
    mb /= (double)b.size();
    double num = 0, da = 0, db = 0;
    for (size_t i = 0; i < a.size(); i++) {
        double xa = a[i] - ma, xb = b[i] - mb;
        num += xa * xb;
        da += xa * xa;
        db += xb * xb;
    }
    return (da > 1e-6 && db > 1e-6) ? (float)(num / std::sqrt(da * db)) : -1.0f;
}

struct HoleInfo {
    int count = 0;
    float mean_cy = 0.5f;
    bool has_top_hole = false;
    bool has_bot_hole = false;
    bool has_center_hole = false;
};

HoleInfo inspect_holes_16x20(const std::vector<float> &v)
{
    HoleInfo info;
    constexpr int W = 16, H = 20;
    if ((int)v.size() != W * H) return info;
    /* Pad by 1px border outside so background flood-fill reaches all external zeros cleanly. */
    constexpr int PW = W + 2, PH = H + 2;
    uint8_t fg[PW * PH] = {0};
    uint8_t vis[PW * PH] = {0};
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            fg[(y + 1) * PW + (x + 1)] = v[y * W + x] > 0.35f ? 1 : 0;

    std::queue<int> q;
    vis[0] = 1;
    q.push(0);
    while (!q.empty()) {
        int cur = q.front();
        q.pop();
        int cx = cur % PW, cy = cur / PW;
        const int dx[4] = {-1, 1, 0, 0}, dy[4] = {0, 0, -1, 1};
        for (int k = 0; k < 4; k++) {
            int nx = cx + dx[k], ny = cy + dy[k];
            if (nx < 0 || ny < 0 || nx >= PW || ny >= PH) continue;
            int ni = ny * PW + nx;
            if (!vis[ni] && !fg[ni]) {
                vis[ni] = 1;
                q.push(ni);
            }
        }
    }

    double cy_sum = 0;
    for (int y = 1; y <= H; y++) {
        for (int x = 1; x <= W; x++) {
            int idx = y * PW + x;
            if (fg[idx] || vis[idx]) continue;
            /* Found an enclosed hole component */
            std::queue<int> hq;
            vis[idx] = 1;
            hq.push(idx);
            int area = 0;
            double sy = 0;
            while (!hq.empty()) {
                int c = hq.front();
                hq.pop();
                int hx = c % PW, hy = c / PW;
                area++;
                sy += (hy - 1);
                const int dx[4] = {-1, 1, 0, 0}, dy[4] = {0, 0, -1, 1};
                for (int k = 0; k < 4; k++) {
                    int nx = hx + dx[k], ny = hy + dy[k];
                    if (nx < 1 || ny < 1 || nx > W || ny > H) continue;
                    int ni = ny * PW + nx;
                    if (!vis[ni] && !fg[ni]) {
                        vis[ni] = 1;
                        hq.push(ni);
                    }
                }
            }
            if (area >= 4) {
                float norm_y = (float)(sy / area) / (float)(H - 1);
                info.count++;
                cy_sum += norm_y;
                if (norm_y < 0.44f) info.has_top_hole = true;
                else if (norm_y > 0.56f) info.has_bot_hole = true;
                else info.has_center_hole = true;
            }
        }
    }
    if (info.count > 0) info.mean_cy = (float)(cy_sum / info.count);
    return info;
}

bool read_pgm_file(const std::string &path, GrayImg *out)
{
    FILE *fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;
    char hdr[64];
    if (!std::fgets(hdr, sizeof hdr, fp) || std::strncmp(hdr, "P5", 2) != 0) {
        std::fclose(fp);
        return false;
    }
    int w = 0, h = 0, maxv = 0;
    auto next_token = [&]() -> std::string {
        std::string tok;
        int c;
        while ((c = std::fgetc(fp)) != EOF) {
            if (c == '#') {
                while ((c = std::fgetc(fp)) != EOF && c != '\n') {}
                continue;
            }
            if (c <= ' ') {
                if (!tok.empty()) break;
                continue;
            }
            tok.push_back((char)c);
        }
        return tok;
    };
    std::string sw = next_token(), sh = next_token(), sm = next_token();
    if (sw.empty() || sh.empty() || sm.empty()) {
        std::fclose(fp);
        return false;
    }
    w = std::atoi(sw.c_str());
    h = std::atoi(sh.c_str());
    maxv = std::atoi(sm.c_str());
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || maxv <= 0) {
        std::fclose(fp);
        return false;
    }
    GrayImg img(w, h);
    const size_t got = std::fread(img.px.data(), 1, img.px.size(), fp);
    std::fclose(fp);
    if (got != img.px.size()) return false;
    *out = std::move(img);
    return true;
}

struct Box {
    int x = 0, y = 0, w = 0, h = 0;
};

/* Segment character boxes horizontally using column foreground projections,
 * then trim each box tightly vertically. Handles multi-dot columns (':', 'i'). */
std::vector<Box> segment_line_boxes(const uint8_t *px, int stride, int x0, int y0, int x1, int y1,
                                    int thresh, int min_w = 2, int min_h = 3)
{
    std::vector<Box> boxes;
    if (x1 <= x0 || y1 <= y0) return boxes;
    int lw = x1 - x0;
    std::vector<int> col_hits(lw, 0);
    for (int x = x0; x < x1; x++) {
        for (int y = y0; y < y1; y++) {
            if (px[y * stride + x] >= thresh) col_hits[x - x0]++;
        }
    }
    int i = 0;
    while (i < lw) {
        if (col_hits[i] == 0) { i++; continue; }
        int j = i;
        while (j < lw && col_hits[j] > 0) j++;
        int bx0 = x0 + i, bx1 = x0 + j - 1;
        int by0 = y1, by1 = y0 - 1;
        for (int y = y0; y < y1; y++) {
            for (int x = bx0; x <= bx1; x++) {
                if (px[y * stride + x] >= thresh) {
                    by0 = std::min(by0, y);
                    by1 = std::max(by1, y);
                }
            }
        }
        int bw = bx1 - bx0 + 1, bh = by1 - by0 + 1;
        if (bw >= min_w && bh >= min_h)
            boxes.push_back(Box{bx0, by0, bw, bh});
        i = j;
    }
    return boxes;
}

struct RoadBox {
    Box b;
    GrayImg img;
};

/* Connected-component glyph segmentation for road names so descender tails ('j', 'g', 'y')
 * overhanging adjacent letters do not merge into neighbors, while attaching 'i'/'j' dots. */
std::vector<RoadBox> segment_road_boxes(const GrayImg &src, int thresh)
{
    std::vector<RoadBox> out;
    if (src.empty()) return out;
    const int W = src.w, H = src.h;
    std::vector<int> cid((size_t)W * H, -1);
    struct Comp {
        int x0 = 1e9, y0 = 1e9, x1 = -1, y1 = -1;
        int area = 0;
        bool merged = false;
        int merge_to = -1;
    };
    std::vector<Comp> comps;

    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int idx = y * W + x;
            if (src.px[idx] < thresh || cid[idx] >= 0) continue;
            int id = (int)comps.size();
            Comp c;
            std::queue<int> q;
            cid[idx] = id;
            q.push(idx);
            while (!q.empty()) {
                int cur = q.front();
                q.pop();
                int cx = cur % W, cy = cur / W;
                c.x0 = std::min(c.x0, cx);
                c.x1 = std::max(c.x1, cx);
                c.y0 = std::min(c.y0, cy);
                c.y1 = std::max(c.y1, cy);
                c.area++;
                for (int dy = -1; dy <= 1; dy++) {
                    for (int dx = -1; dx <= 1; dx++) {
                        int nx = cx + dx, ny = cy + dy;
                        if (nx >= 0 && ny >= 0 && nx < W && ny < H) {
                            int ni = ny * W + nx;
                            if (src.px[ni] >= thresh && cid[ni] < 0) {
                                cid[ni] = id;
                                q.push(ni);
                            }
                        }
                    }
                }
            }
            comps.push_back(c);
        }
    }

    /* Attach isolated top dots ('i', 'j') onto narrow vertical stems; discard floating
     * diacritic accents ('ó', 'ś', 'ć', 'ń', 'ź', 'ż') hovering above wide letters so they
     * degrade cleanly to base ASCII letters without inflating letter cap-height. */
    for (size_t i = 0; i < comps.size(); i++) {
        const Comp &dc = comps[i];
        int dw = dc.x1 - dc.x0 + 1, dh = dc.y1 - dc.y0 + 1;
        if (dw > 8 || dh > 8 || dc.area > 48) continue;
        float dcx = 0.5f * (dc.x0 + dc.x1);
        int best_stem = -1;
        int best_dist = 1e9;
        for (size_t j = 0; j < comps.size(); j++) {
            if (i == j || comps[j].merged) continue;
            const Comp &sc = comps[j];
            int sh = sc.y1 - sc.y0 + 1;
            if (sh < 8) continue;
            if (sc.y0 > dc.y1 - 2 && dcx >= (float)sc.x0 - 2.0f && dcx <= (float)sc.x1 + 2.0f) {
                int vdist = sc.y0 - dc.y1;
                if (vdist <= 10 && vdist < best_dist) {
                    best_dist = vdist;
                    best_stem = (int)j;
                }
            }
        }
        if (best_stem >= 0) {
            int stem_w = comps[best_stem].x1 - comps[best_stem].x0 + 1;
            int stem_h = comps[best_stem].y1 - comps[best_stem].y0 + 1;
            comps[i].merged = true;
            if (stem_w <= std::max(8, stem_h * 42 / 100)) {
                comps[i].merge_to = best_stem;
                comps[best_stem].x0 = std::min(comps[best_stem].x0, dc.x0);
                comps[best_stem].x1 = std::max(comps[best_stem].x1, dc.x1);
                comps[best_stem].y0 = std::min(comps[best_stem].y0, dc.y0);
                comps[best_stem].y1 = std::max(comps[best_stem].y1, dc.y1);
                comps[best_stem].area += dc.area;
            }
        }
    }

    /* Re-point merged pixel IDs to parent stem component */
    for (size_t p = 0; p < cid.size(); p++) {
        int id = cid[p];
        if (id >= 0 && comps[id].merge_to >= 0) cid[p] = comps[id].merge_to;
    }

    /* Reclaim unambiguous anti-aliased fringe/interior stroke pixels without bridging neighbors */
    int aa_th = std::max(72, thresh * 58 / 100);
    std::vector<int> seed_cid = cid;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int idx = y * W + x;
            if (seed_cid[idx] >= 0 || src.px[idx] < aa_th) continue;
            int owner = -1;
            bool conflict = false;
            for (int dy = -1; dy <= 1 && !conflict; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (dx == 0 && dy == 0) continue;
                    int nx = x + dx, ny = y + dy;
                    if (nx < 0 || ny < 0 || nx >= W || ny >= H) continue;
                    int nid = seed_cid[ny * W + nx];
                    if (nid < 0) continue;
                    if (owner < 0) owner = nid;
                    else if (owner != nid) { conflict = true; break; }
                }
            }
            if (!conflict && owner >= 0 && !comps[owner].merged) {
                cid[idx] = owner;
                comps[owner].x0 = std::min(comps[owner].x0, x);
                comps[owner].x1 = std::max(comps[owner].x1, x);
                comps[owner].y0 = std::min(comps[owner].y0, y);
                comps[owner].y1 = std::max(comps[owner].y1, y);
                comps[owner].area++;
            }
        }
    }

    for (size_t i = 0; i < comps.size(); i++) {
        const Comp &c = comps[i];
        if (c.merged) continue;
        int bw = c.x1 - c.x0 + 1, bh = c.y1 - c.y0 + 1;
        if (bw < 2 || bh < 3 || c.area < 4) continue;
        RoadBox rb;
        rb.b = Box{c.x0, c.y0, bw, bh};
        rb.img = GrayImg(bw, bh, 0);
        for (int yy = 0; yy < bh; yy++) {
            for (int xx = 0; xx < bw; xx++) {
                int idx = (c.y0 + yy) * W + (c.x0 + xx);
                if (cid[idx] == (int)i) rb.img.px[(size_t)yy * bw + xx] = src.px[idx];
            }
        }
        out.push_back(std::move(rb));
    }

    std::sort(out.begin(), out.end(), [](const RoadBox &a, const RoadBox &b) {
        return a.b.x != b.b.x ? a.b.x < b.b.x : a.b.y < b.b.y;
    });
    return out;
}

/* Split merged multi-glyph road components at deep column-projection valleys (bold SF Pro kerning). */
void split_wide_road_boxes(std::vector<RoadBox> *boxes, int split_thresh)
{
    if (!boxes || boxes->empty()) return;
    std::vector<int> heights;
    for (const RoadBox &rb : *boxes)
        if (rb.b.h >= 8) heights.push_back(rb.b.h);
    if (heights.empty()) return;
    std::sort(heights.begin(), heights.end());
    int cap_est = heights[heights.size() * 3 / 4];
    if (cap_est < 10) return;

    std::vector<RoadBox> res;
    auto push_trimmed_slice = [&](const RoadBox &orig, int sx0, int sx1) {
        int bw = sx1 - sx0;
        if (bw < 2) return;
        int ty0 = orig.b.h, ty1 = -1, tx0 = bw, tx1 = -1;
        for (int y = 0; y < orig.b.h; y++) {
            for (int x = 0; x < bw; x++) {
                if (orig.img.px[(size_t)y * orig.b.w + (sx0 + x)] >= 90) {
                    ty0 = std::min(ty0, y); ty1 = std::max(ty1, y);
                    tx0 = std::min(tx0, x); tx1 = std::max(tx1, x);
                }
            }
        }
        if (ty1 < ty0 || tx1 < tx0) return;
        RoadBox sub;
        sub.b = Box{orig.b.x + sx0 + tx0, orig.b.y + ty0, tx1 - tx0 + 1, ty1 - ty0 + 1};
        sub.img = GrayImg(sub.b.w, sub.b.h, 0);
        for (int y = 0; y < sub.b.h; y++) {
            std::memcpy(&sub.img.px[(size_t)y * sub.b.w],
                        &orig.img.px[(size_t)(ty0 + y) * orig.b.w + (sx0 + tx0)], (size_t)sub.b.w);
        }
        res.push_back(std::move(sub));
    };

    for (const RoadBox &rb : *boxes) {
        if (rb.b.w <= std::max(24, cap_est * 128 / 100)) {
            res.push_back(rb);
            continue;
        }
        int W = rb.b.w, H = rb.b.h;
        std::vector<int> col(W, 0);
        for (int x = 0; x < W; x++)
            for (int y = 0; y < H; y++)
                if (rb.img.px[(size_t)y * W + x] >= split_thresh) col[x]++;

        int cur = 0;
        int min_part = std::max(4, cap_est * 24 / 100);
        while (W - cur > std::max(24, cap_est * 128 / 100)) {
            int search_l = cur + min_part;
            int search_r = W - min_part;
            int best_x = -1, best_val = 1e9;
            for (int x = search_l; x < search_r; x++) {
                int lpeak = 0, rpeak = 0;
                for (int k = std::max(cur, x - cap_est); k < x; k++) lpeak = std::max(lpeak, col[k]);
                for (int k = x + 1; k < std::min(W, x + cap_est); k++) rpeak = std::max(rpeak, col[k]);
                int drop = std::min(lpeak, rpeak) - col[x];
                if (col[x] <= std::max(3, cap_est * 40 / 100) && drop >= std::max(4, cap_est * 22 / 100)) {
                    if (col[x] < best_val) { best_val = col[x]; best_x = x; }
                }
            }
            if (best_x < 0) break;
            push_trimmed_slice(rb, cur, best_x);
            cur = best_x + (col[best_x] == 0 ? 1 : 0);
        }
        if (cur == 0) res.push_back(rb);
        else push_trimmed_slice(rb, cur, W);
    }

    std::sort(res.begin(), res.end(), [](const RoadBox &a, const RoadBox &b) {
        return a.b.x != b.b.x ? a.b.x < b.b.x : a.b.y < b.b.y;
    });
    boxes->swap(res);
}

bool is_colon_box(const GrayImg &norm_img, const Box &b)
{
    if (b.w <= 0 || b.h < 8 || (float)b.w > (float)b.h * 0.78f) return false;
    int mid0 = b.y + b.h / 3;
    int mid1 = b.y + (b.h * 2) / 3;
    int top_on = 0, mid_on = 0, bot_on = 0;
    int max_end_row_on = 0;
    int min_mid_row_on = b.w;
    for (int y = b.y; y < b.y + b.h; y++) {
        int row_on = 0;
        for (int x = b.x; x < b.x + b.w; x++) {
            if (norm_img.px[y * norm_img.w + x] > 110) {
                row_on++;
                if (y < mid0) top_on++;
                else if (y > mid1) bot_on++;
                else mid_on++;
            }
        }
        if (y < mid0 || y > mid1) max_end_row_on = std::max(max_end_row_on, row_on);
        if (y >= mid0 && y <= mid1) min_mid_row_on = std::min(min_mid_row_on, row_on);
    }
    return top_on >= 2 && bot_on >= 2 && max_end_row_on >= 2 &&
           (mid_on == 0 || (min_mid_row_on == 0 && mid_on * 3 <= std::min(top_on, bot_on)));
}

/* Locate flat horizontal monochrome banner rectangle inside normalized image or raw luma. */
struct BannerBounds {
    bool found = false;
    bool night = true;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    uint8_t bg = 0;
};

BannerBounds find_monochrome_banner(const RgbROI *rgb_opt, const GrayImg &gray)
{
    BannerBounds res;
    int W = gray.w, H = gray.h;
    if (W < 280 || H < 80) return res;

    /* Helper checking if pixel at (x, y) is neutral monochrome card interior */
    auto check_polarity = [&](bool night_mode) -> BannerBounds {
        BannerBounds b;
        int best_span = 0;
        int best_y0 = -1, best_y1 = -1;
        int best_x0 = 0, best_x1 = 0;
        std::vector<int> row_start(H, -1), row_end(H, -1);

        for (int y = 0; y < H; y++) {
            int run_s = -1, max_run = 0, mx0 = 0, mx1 = 0;
            for (int x = 0; x < W; x++) {
                uint8_t v = gray.px[y * W + x];
                bool bg_match = night_mode ? (v <= 32) : (v >= 224);
                bool chroma_ok = true;
                if (bg_match && rgb_opt && !rgb_opt->empty()) {
                    const size_t o = ((size_t)y * W + x) * 3;
                    uint8_t r = rgb_opt->rgb[o], g = rgb_opt->rgb[o + 1], bl = rgb_opt->rgb[o + 2];
                    int mx = std::max({r, g, bl}), mn = std::min({r, g, bl});
                    /* Reject green/colored Google Maps or Apple Maps headers */
                    if (mx - mn > 22 || (int)g - (int)r > 18) chroma_ok = false;
                }
                if (bg_match && chroma_ok) {
                    if (run_s < 0) run_s = x;
                    if (x - run_s + 1 > max_run) {
                        max_run = x - run_s + 1;
                        mx0 = run_s;
                        mx1 = x + 1;
                    }
                } else {
                    run_s = -1;
                }
            }
            if (max_run >= 280) {
                row_start[y] = mx0;
                row_end[y] = mx1;
            }
        }

        /* Find tallest contiguous vertical run of card rows (ignoring small text holes inside card rows) */
        int cur_y0 = -1;
        int gap = 0;
        for (int y = 0; y < H; y++) {
            /* A row belongs to card if edge margins match or broad background run exists */
            bool is_card_row = row_start[y] >= 0;
            if (!is_card_row && cur_y0 >= 0) {
                /* Even if street text / shield spans center, right edge inside card still matches bg */
                int rx0 = std::max(0, best_x1 - 70);
                int hits = 0;
                for (int x = rx0; x < best_x1; x++) {
                    uint8_t v = gray.px[y * W + x];
                    if (night_mode ? (v <= 36) : (v >= 220)) hits++;
                }
                if (best_x1 - rx0 >= 40 && hits >= (best_x1 - rx0) * 6 / 10)
                    is_card_row = true;
            }
            if (is_card_row) {
                gap = 0;
                if (cur_y0 < 0) {
                    cur_y0 = y;
                    best_x0 = row_start[y] >= 0 ? row_start[y] : 0;
                    best_x1 = row_end[y] >= 0 ? row_end[y] : W;
                } else if (row_start[y] >= 0) {
                    /* Median-like tightening ignoring stray background outside card corners */
                    if (row_end[y] - row_start[y] > best_x1 - best_x0 - 80) {
                        best_x0 = std::min(best_x0, row_start[y]);
                        best_x1 = std::max(best_x1, row_end[y]);
                    }
                }
                best_y1 = y + 1;
                if (best_y1 - cur_y0 > best_span) {
                    best_span = best_y1 - cur_y0;
                    best_y0 = cur_y0;
                }
            } else if (cur_y0 >= 0) {
                gap++;
                if (gap > 6) cur_y0 = -1;
            }
        }

        if (best_span >= 78 && best_x1 - best_x0 >= 280) {
            /* Verify foreground contrast inside candidate card (reject empty solid rectangles) */
            int fg_cnt = 0;
            for (int y = best_y0 + 10; y < std::min(H, best_y0 + best_span - 8); y++) {
                for (int x = best_x0 + 14; x < std::min(W, best_x1 - 14); x++) {
                    uint8_t v = gray.px[y * W + x];
                    if (night_mode ? (v >= 165) : (v <= 90)) fg_cnt++;
                }
            }
            if (fg_cnt >= 160) {
                b.found = true;
                b.night = night_mode;
                b.x0 = best_x0;
                b.x1 = best_x1;
                b.y0 = best_y0;
                b.y1 = best_y0 + best_span;
                b.bg = night_mode ? 0 : 255;
            }
        }
        return b;
    };

    BannerBounds nb = check_polarity(true);
    if (nb.found) return nb;
    return check_polarity(false);
}

/* Normalize crop brightness so foreground is bright (255) on black (0) regardless of night/day card. */
GrayImg extract_normalized_roi(const GrayImg &src, int x0, int y0, int w, int h, bool night)
{
    x0 = std::max(0, x0);
    y0 = std::max(0, y0);
    int x1 = std::min(src.w, x0 + w);
    int y1 = std::min(src.h, y0 + h);
    int rw = std::max(0, x1 - x0), rh = std::max(0, y1 - y0);
    GrayImg out(rw, rh, 0);
    if (rw <= 0 || rh <= 0) return out;
    for (int y = 0; y < rh; y++) {
        for (int x = 0; x < rw; x++) {
            uint8_t v = src.px[(y0 + y) * src.w + (x0 + x)];
            out.px[y * rw + x] = night ? v : (uint8_t)(255 - v);
        }
    }
    return out;
}

/* Trim bounding box around bright foreground above thresh. */
GrayImg trim_fg(const GrayImg &g, uint8_t thresh, int pad = 2)
{
    if (g.empty()) return GrayImg();
    int min_x = g.w, max_x = -1, min_y = g.h, max_y = -1;
    for (int y = 0; y < g.h; y++) {
        for (int x = 0; x < g.w; x++) {
            if (g.px[y * g.w + x] >= thresh) {
                min_x = std::min(min_x, x);
                max_x = std::max(max_x, x);
                min_y = std::min(min_y, y);
                max_y = std::max(max_y, y);
            }
        }
    }
    if (max_x < min_x || max_y < min_y) return GrayImg();
    int x0 = std::max(0, min_x - pad), y0 = std::max(0, min_y - pad);
    int x1 = std::min(g.w - 1, max_x + pad), y1 = std::min(g.h - 1, max_y + pad);
    int nw = x1 - x0 + 1, nh = y1 - y0 + 1;
    GrayImg out(nw, nh);
    for (int y = 0; y < nh; y++)
        std::memcpy(&out.px[y * nw], &g.px[(y0 + y) * g.w + x0], nw);
    return out;
}

/* Remove solid highway shield box in street row if one exists at left side of street ROI.
 * Optionally crops and returns the inverted shield interior so callers can OCR A4/E411. */
void strip_and_read_shield(GrayImg *street, GrayImg *shield_text_out)
{
    if (!street || street->w < 40 || street->h < 18) return;
    int sx0 = street->w, sx1 = -1, sy0 = street->h, sy1 = -1;
    /* A highway shield is a solid tall rectangle (filled >= 55% within rows, height >= 16, width >= 18) */
    for (int x = 0; x < std::min(street->w, 180); x++) {
        int col_on = 0;
        for (int y = 0; y < street->h; y++)
            if (street->px[y * street->w + x] >= 120) col_on++;
        if (col_on >= 16) {
            sx0 = std::min(sx0, x);
            sx1 = std::max(sx1, x);
        } else if (sx1 >= 0 && x - sx1 > 4) {
            break;
        }
    }
    int sw_cand = sx1 - sx0 + 1;
    if (sw_cand < 18 || sw_cand > 110) return;
    for (int y = 0; y < street->h; y++) {
        int row_on = 0;
        for (int x = sx0; x <= sx1; x++)
            if (street->px[y * street->w + x] >= 120) row_on++;
        if (row_on >= sw_cand * 75 / 100) {
            sy0 = std::min(sy0, y);
            sy1 = std::max(sy1, y);
        }
    }
    int sh_cand = sy1 - sy0 + 1;
    if (sh_cand < 16) return;
    /* Verify solid horizontal badge borders + dense interior so bold merged words never look like a shield */
    int top_on = 0, bot_on = 0, tot_on = 0;
    for (int x = sx0; x <= sx1; x++) {
        if (street->px[sy0 * street->w + x] >= 120 ||
            (sy0 + 1 <= sy1 && street->px[(sy0 + 1) * street->w + x] >= 120)) top_on++;
        if (street->px[sy1 * street->w + x] >= 120 ||
            (sy1 - 1 >= sy0 && street->px[(sy1 - 1) * street->w + x] >= 120)) bot_on++;
        for (int y = sy0; y <= sy1; y++)
            if (street->px[y * street->w + x] >= 120) tot_on++;
    }
    if (top_on < sw_cand * 85 / 100 || bot_on < sw_cand * 85 / 100 ||
        tot_on * 100 < sw_cand * sh_cand * 58) {
        return;
    }
    if (shield_text_out) {
        int sw = sx1 - sx0 + 1, sh = sy1 - sy0 + 1;
        GrayImg inv(sw, sh, 0);
        for (int y = 0; y < sh; y++) {
            for (int x = 0; x < sw; x++) {
                uint8_t v = street->px[(sy0 + y) * street->w + (sx0 + x)];
                /* Shield interior has dark glyph text on bright badge */
                inv.px[y * sw + x] = v < 140 ? (uint8_t)(255 - v) : 0;
            }
        }
        *shield_text_out = std::move(inv);
    }
    /* Erase shield box from street image before reading street name */
    for (int y = std::max(0, sy0 - 2); y <= std::min(street->h - 1, sy1 + 2); y++) {
        for (int x = std::max(0, sx0 - 2); x <= std::min(street->w - 1, sx1 + 4); x++) {
            street->px[y * street->w + x] = 0;
        }
    }
}

/* Geodesic BFS endpoint & turn angle inside binary component */
struct ArrowGeom {
    bool valid = false;
    float turn_deg = 0.0f;    /* +right, -left, 0 straight, +-180 uturn */
    float overall_deg = 0.0f; /* bottom stem -> tip */
    bool is_uturn = false;
    int w = 0, h = 0;
    float fill_ratio = 0.0f;
};

ArrowGeom analyze_arrow_component(const GrayImg &g, uint8_t thresh)
{
    ArrowGeom out;
    GrayImg trim = trim_fg(g, thresh, 1);
    if (trim.w < 8 || trim.h < 8) return out;
    int W = trim.w, H = trim.h;
    out.w = W;
    out.h = H;

    std::vector<uint8_t> bin((size_t)W * H, 0);
    int total_on = 0;
    for (size_t i = 0; i < bin.size(); i++) {
        if (trim.px[i] >= thresh) { bin[i] = 1; total_on++; }
    }
    if (total_on < 20) return out;
    out.fill_ratio = (float)total_on / (float)(W * H);

    /* Extract largest connected component */
    std::vector<int> comp_id((size_t)W * H, -1);
    std::vector<int> best_pixels;
    int cid = 0;
    for (int i = 0; i < W * H; i++) {
        if (!bin[i] || comp_id[i] >= 0) continue;
        std::vector<int> px_list;
        std::queue<int> q;
        comp_id[i] = cid;
        q.push(i);
        while (!q.empty()) {
            int c = q.front(); q.pop();
            px_list.push_back(c);
            int cx = c % W, cy = c / W;
            for (int dy = -1; dy <= 1; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    if (!dx && !dy) continue;
                    int nx = cx + dx, ny = cy + dy;
                    if (nx < 0 || ny < 0 || nx >= W || ny >= H) continue;
                    int ni = ny * W + nx;
                    if (bin[ni] && comp_id[ni] < 0) {
                        comp_id[ni] = cid;
                        q.push(ni);
                    }
                }
            }
        }
        if (px_list.size() > best_pixels.size()) best_pixels.swap(px_list);
        cid++;
    }
    if (best_pixels.size() < 20) return out;

    std::vector<uint8_t> main_mask((size_t)W * H, 0);
    int min_x = W, max_x = 0, min_y = H, max_y = 0;
    for (int idx : best_pixels) {
        main_mask[idx] = 1;
        int x = idx % W, y = idx / W;
        min_x = std::min(min_x, x); max_x = std::max(max_x, x);
        min_y = std::min(min_y, y); max_y = std::max(max_y, y);
    }

    /* Compute bottom stem centroid: lowest rows of the main component.
     * For U-turns, the returning arrowhead can end slightly above the stem bottom (within lower 30%),
     * so check lower quarter rows [max_y - max(6, H/4) .. max_y] for two horizontally separated legs. */
    int bot_y0 = std::max(min_y, max_y - std::max(6, (max_y - min_y) / 4));
    std::vector<int> bot_col_on(W, 0);
    for (int x = min_x; x <= max_x; x++)
        for (int y = bot_y0; y <= max_y; y++)
            if (main_mask[y * W + x]) bot_col_on[x]++;

    int gap_start = -1, gap_len = 0, best_gap_start = -1, best_gap_len = 0;
    int first_bx = -1, last_bx = -1;
    for (int x = min_x; x <= max_x; x++) {
        if (bot_col_on[x] > 0) {
            if (first_bx < 0) first_bx = x;
            last_bx = x;
            gap_start = -1; gap_len = 0;
        } else if (first_bx >= 0) {
            if (gap_start < 0) gap_start = x;
            gap_len++;
            if (gap_len > best_gap_len) { best_gap_len = gap_len; best_gap_start = gap_start; }
        }
    }
    bool has_two_bottom_ends = false;
    if (first_bx >= 0 && last_bx - first_bx >= (max_x - min_x) * 45 / 100 &&
        best_gap_len >= std::max(4, (max_x - min_x) * 20 / 100) && (max_x - min_x) >= 14) {
        /* A true U-turn has a broad horizontal arch across its top quarter, whereas a
         * sharp turn forms a single pointed apex near the top! */
        int top_y1 = std::min(max_y, min_y + std::max(4, (max_y - min_y) / 4));
        int top_min_x = W, top_max_x = -1;
        for (int y = min_y; y <= top_y1; y++) {
            for (int x = min_x; x <= max_x; x++) {
                if (main_mask[y * W + x]) {
                    top_min_x = std::min(top_min_x, x);
                    top_max_x = std::max(top_max_x, x);
                }
            }
        }
        if (top_max_x - top_min_x >= (max_x - min_x) * 48 / 100)
            has_two_bottom_ends = true;
    }

    int seed_x0 = min_x, seed_x1 = max_x;
    if (has_two_bottom_ends && best_gap_start >= 0) {
        int mid_x = best_gap_start + best_gap_len / 2;
        int lw_cnt = 0, rw_cnt = 0;
        for (int y = std::max(min_y, max_y - std::max(10, (max_y - min_y) / 3)); y <= max_y; y++) {
            for (int x = min_x; x <= mid_x; x++) if (main_mask[y * W + x]) lw_cnt++;
            for (int x = mid_x + 1; x <= max_x; x++) if (main_mask[y * W + x]) rw_cnt++;
        }
        /* Narrower bottom leg is the entry stem; wider leg is the arrowhead pointing down */
        if (lw_cnt <= rw_cnt) seed_x1 = mid_x;
        else seed_x0 = mid_x + 1;
        out.is_uturn = true;
    }

    int side_max_y = min_y;
    for (int y = max_y; y >= min_y; y--) {
        bool row_found = false;
        for (int x = seed_x0; x <= seed_x1; x++) {
            if (main_mask[y * W + x]) { side_max_y = y; row_found = true; break; }
        }
        if (row_found) break;
    }
    double sx_sum = 0, sy_sum = 0;
    int s_cnt = 0;

    for (int y = std::max(min_y, side_max_y - 3); y <= side_max_y; y++) {
        for (int x = seed_x0; x <= seed_x1; x++) {
            if (main_mask[y * W + x]) {
                sx_sum += x; sy_sum += y; s_cnt++;
            }
        }
    }
    if (s_cnt == 0) return out;
    int seed_x = (int)std::lround(sx_sum / s_cnt);
    int seed_y = (int)std::lround(sy_sum / s_cnt);

    /* Geodesic 8-neighbor Dijkstra/BFS from seed pixels */
    std::vector<int> dist((size_t)W * H, -1);
    std::vector<int> parent((size_t)W * H, -1);
    std::queue<int> bq;
    for (int y = std::max(min_y, side_max_y - 3); y <= side_max_y; y++) {
        for (int x = seed_x0; x <= seed_x1; x++) {
            if (main_mask[y * W + x]) {
                int idx = y * W + x;
                dist[idx] = 0;
                bq.push(idx);
            }
        }
    }
    int far_idx = seed_y * W + seed_x;
    int max_d = 0;
    while (!bq.empty()) {
        int c = bq.front(); bq.pop();
        if (dist[c] > max_d) { max_d = dist[c]; far_idx = c; }
        int cx = c % W, cy = c / W;
        for (int dy = -1; dy <= 1; dy++) {
            for (int dx = -1; dx <= 1; dx++) {
                if (!dx && !dy) continue;
                int nx = cx + dx, ny = cy + dy;
                if (nx < 0 || ny < 0 || nx >= W || ny >= H) continue;
                int ni = ny * W + nx;
                if (main_mask[ni] && dist[ni] < 0) {
                    dist[ni] = dist[c] + 1;
                    parent[ni] = c;
                    bq.push(ni);
                }
            }
        }
    }

    /* Reconstruct geodesic path from seed to farthest tip */
    std::vector<int> path;
    for (int cur = far_idx; cur >= 0; cur = parent[cur]) path.push_back(cur);
    std::reverse(path.begin(), path.end());
    if (path.size() < 6) return out;

    /* Also find head tangent: from 55% along path to tip, and bend around ~45% */
    size_t mid_i = path.size() * 48 / 100;
    int mx = path[mid_i] % W, my = path[mid_i] / W;
    int tx = path.back() % W, ty = path.back() / W;

    /* Look further back along stem for vertical baseline vector */
    float overall_dx = (float)(tx - seed_x);
    float overall_dy = (float)(seed_y - ty); /* up positive */
    out.overall_deg = (float)(std::atan2(overall_dx, overall_dy) * 180.0 / 3.14159265358979);

    float arm_dx = (float)(tx - mx);
    float arm_dy = (float)(my - ty); /* up positive */
    float arm_len = std::hypot(arm_dx, arm_dy);
    if (arm_len < 3.0f) {
        arm_dx = overall_dx;
        arm_dy = overall_dy;
    }
    out.turn_deg = (float)(std::atan2(arm_dx, arm_dy) * 180.0 / 3.14159265358979);
    if (has_two_bottom_ends) {
        out.is_uturn = true;
        out.turn_deg = (seed_x > (min_x + max_x) / 2) ? -175.0f : 175.0f;
    }
    out.valid = true;
    return out;
}

}  // namespace

GrayImg RgbROI::to_luma() const
{
    GrayImg g(w, h, 0);
    for (int i = 0; i < w * h; i++) {
        uint8_t r = rgb[(size_t)i * 3];
        uint8_t gr = rgb[(size_t)i * 3 + 1];
        uint8_t b = rgb[(size_t)i * 3 + 2];
        g.px[i] = (uint8_t)((77 * r + 150 * gr + 29 * b) >> 8);
    }
    return g;
}

WazeTemplates::WazeTemplates() { init_builtin(); }

std::vector<float> WazeTemplates::normalize_vec(const GrayImg &g, int tw, int th)
{
    GrayImg t = trim_fg(g, 90, 0);
    if (t.empty()) t = g;
    std::vector<float> out((size_t)tw * th, 0.0f);
    if (t.empty()) return out;
    int peak = 1;
    for (uint8_t p : t.px)
        if (p > peak) peak = p;
    for (int ty = 0; ty < th; ty++) {
        float sy = (ty + 0.5f) * t.h / th - 0.5f;
        int iy = std::max(0, std::min(t.h - 1, (int)std::lround(sy)));
        for (int tx = 0; tx < tw; tx++) {
            float sx = (tx + 0.5f) * t.w / tw - 0.5f;
            int ix = std::max(0, std::min(t.w - 1, (int)std::lround(sx)));
            out[(size_t)ty * tw + tx] = (float)t.px[(size_t)iy * t.w + ix] / (float)peak;
        }
    }
    return out;
}

std::vector<float> WazeTemplates::normalize_aspect_vec(const GrayImg &g, int tw, int th)
{
    GrayImg t = trim_fg(g, 90, 0);
    if (t.empty()) t = g;
    std::vector<float> out((size_t)tw * th, 0.0f);
    if (t.empty()) return out;
    int peak = 1;
    for (uint8_t p : t.px)
        if (p > peak) peak = p;
    float s = std::max((float)t.w / tw, (float)t.h / th);
    float sw = t.w / s, sh = t.h / s;
    float ox = 0.5f * (tw - sw), oy = 0.5f * (th - sh);
    for (int ty = 0; ty < th; ty++) {
        float ly = ty - oy + 0.5f;
        if (ly < 0.0f || ly >= sh) continue;
        int iy = std::max(0, std::min(t.h - 1, (int)std::floor(ly * s)));
        for (int tx = 0; tx < tw; tx++) {
            float lx = tx - ox + 0.5f;
            if (lx < 0.0f || lx >= sw) continue;
            int ix = std::max(0, std::min(t.w - 1, (int)std::floor(lx * s)));
            out[(size_t)ty * tw + tx] = (float)t.px[(size_t)iy * t.w + ix] / (float)peak;
        }
    }
    return out;
}

static GrayImg make_bold_glyph(const GrayImg &src, int rx, int ry)
{
    GrayImg dst(src.w + rx * 2, src.h + ry * 2, 0);
    for (int y = 0; y < src.h; y++) {
        for (int x = 0; x < src.w; x++) {
            uint8_t v = src.px[(size_t)y * src.w + x];
            if (!v) continue;
            for (int dy = -ry; dy <= ry; dy++) {
                for (int dx = -rx; dx <= rx; dx++) {
                    int wv = (dx == 0 && dy == 0) ? v : (v * 92 / 100);
                    int nx = x + rx + dx, ny = y + ry + dy;
                    uint8_t &d = dst.px[(size_t)ny * dst.w + nx];
                    if (wv > d) d = (uint8_t)wv;
                }
            }
        }
    }
    return dst;
}

void WazeTemplates::init_builtin()
{
    auto add_font = [&](const CardFont &f, std::vector<CharTpl> *dst, const char *chars, bool add_bold) {
        const CardGlyph *cap_g = card_glyph(f, 'H');
        float cap_h = (cap_g && cap_g->h > 0) ? (float)cap_g->h : (float)std::max(1, f.px * 72 / 100);
        for (int i = 0; chars[i]; i++) {
            const uint8_t ch = (uint8_t)chars[i];
            const CardGlyph *g = card_glyph(f, ch);
            if (!g || g->w == 0 || g->h == 0) continue;
            GrayImg gm(g->w, g->h, 0);
            for (int y = 0; y < g->h; y++)
                for (int x = 0; x < g->w; x++)
                    gm.px[(size_t)y * g->w + x] = card_glyph_px(f, *g, x, y);
            CharTpl t;
            t.ch = (char)ch;
            t.tall = (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
                     ch == 'b' || ch == 'd' || ch == 'f' || ch == 'h' || ch == 'i' || ch == 'j' || ch == 'k' || ch == 'l' || ch == 't';
            t.w = g->w;
            t.h = g->h;
            /* Clip descenders below baseline (y=0) so 'J','p','g','q','y' keep true cap/x-height ratio */
            int eff_h = (g->y < 0 && g->y + g->h > 2) ? std::max(1, -(int)g->y) : (int)g->h;
            t.rel_h = std::min(1.15f, (float)eff_h / std::max(1.0f, cap_h));
            t.vec = normalize_vec(gm, 16, 20);
            t.aspect_vec = normalize_aspect_vec(gm, 16, 20);
            dst->push_back(t);

            if (add_bold && g->h >= 9 && ch != '.' && ch != ',' && ch != '\'') {
                GrayImg gm_b = make_bold_glyph(gm, 1, 1);
                CharTpl tb = t;
                tb.w = gm_b.w;
                tb.h = gm_b.h;
                tb.vec = normalize_vec(gm_b, 16, 20);
                tb.aspect_vec = normalize_aspect_vec(gm_b, 16, 20);
                dst->push_back(std::move(tb));
            }
        }
    };

    const char *all_dist = "0123456789.,mkftihnyd";
    const char *all_eta = "0123456789.,:mkftihnravgpdyozselAMPM";
    const char *all_road =
        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz.,-'/";
    add_font(card_font_distance(), &dist_tpls_, all_dist, false);
    add_font(card_font_road(), &dist_tpls_, all_eta, true);
    add_font(card_font_road(), &road_tpls_, all_road, true);
}

int WazeTemplates::load_dir(const std::string &dir, std::string *report)
{
    DIR *d = opendir(dir.c_str());
    if (!d) return 0;
    std::vector<std::string> names;
    while (dirent *e = readdir(d)) names.emplace_back(e->d_name);
    closedir(d);
    std::sort(names.begin(), names.end());

    int loaded = 0;
    std::ostringstream log;
    for (const std::string &name : names) {
        if (name.size() < 5 || name.compare(name.size() - 4, 4, ".pgm") != 0) continue;
        GrayImg img;
        if (!read_pgm_file(dir + "/" + name, &img)) continue;
        std::string stem = name.substr(0, name.size() - 4);
        if (stem.compare(0, 5, "icon-") == 0) {
            size_t dash = stem.rfind('-');
            std::string label = (dash > 5) ? stem.substr(5, dash - 5) : stem.substr(5);
            ext_icons_.push_back(NamedTemplate{label, std::move(img)});
            loaded++;
        } else if (stem.compare(0, 5, "dist-") == 0) {
            size_t dash = stem.rfind('-');
            std::string label = (dash > 5) ? stem.substr(5, dash - 5) : stem.substr(5);
            ext_dists_.push_back(NamedTemplate{label, std::move(img)});
            loaded++;
        } else if (stem.compare(0, 4, "str-") == 0) {
            size_t dash = stem.rfind('-');
            std::string label = (dash > 4) ? stem.substr(4, dash - 4) : stem.substr(4);
            ext_strs_.push_back(NamedTemplate{label, std::move(img)});
            loaded++;
        }
    }
    if (report) *report = log.str();
    return loaded;
}

char WazeTemplates::match_char(const GrayImg &glyph, const char *allowed, float *out_score, float cap_ratio) const
{
    if (glyph.empty()) {
        if (out_score) *out_score = 0.0f;
        return '?';
    }
    std::vector<float> vec = normalize_vec(glyph, 16, 20);
    std::vector<float> avec = normalize_aspect_vec(glyph, 16, 20);
    HoleInfo hi = inspect_holes_16x20(vec);
    float asp = (float)glyph.w / std::max(1.0f, (float)glyph.h);
    bool thin_stem = asp < 0.42f;

    /* Punctuation short-circuit (tiny dots/commas relative to line cap height) */
    if (cap_ratio < 0.36f && std::strchr(allowed, '.') && std::strchr(allowed, ',')) {
        char best_p = (glyph.h > glyph.w + 1 || cap_ratio > 0.24f) ? ',' : '.';
        if (out_score) *out_score = 0.85f;
        return best_p;
    }

    /* Detect detached dot gap in rows 3..7 (separating 'i'/'j' dot from stem vs solid 'l'/'I') */
    bool has_dot_gap = false;
    if (asp <= 0.42f && cap_ratio >= 0.72f) {
        bool top_ink = false, bot_ink = false;
        float min_mid_row = 1.0f;
        for (int ry = 0; ry < 3; ry++)
            for (int rx = 0; rx < 16; rx++)
                if (vec[(size_t)ry * 16 + rx] > 0.35f) top_ink = true;
        for (int ry = 3; ry <= 7; ry++) {
            float rmax = 0.0f;
            for (int rx = 0; rx < 16; rx++) rmax = std::max(rmax, vec[(size_t)ry * 16 + rx]);
            min_mid_row = std::min(min_mid_row, rmax);
        }
        for (int ry = 9; ry < 19; ry++)
            for (int rx = 0; rx < 16; rx++)
                if (vec[(size_t)ry * 16 + rx] > 0.35f) bot_ink = true;
        if (top_ink && bot_ink && min_mid_row < 0.22f) has_dot_gap = true;
    }

    const bool has_lower = std::strchr(allowed, 'a') != nullptr;
    const bool pure_digit_ctx = !has_lower && !std::strchr(allowed, 'O') && !std::strchr(allowed, 'S');
    /* Measure open right-middle gap (separates 'c'/'C'/'G' from closed 'o'/'O'/'0') */
    int open_right_rows = 0;
    for (int ry = 7; ry <= 12; ry++) {
        float rmax = 0.0f;
        for (int rx = 12; rx < 16; rx++) rmax = std::max(rmax, vec[(size_t)ry * 16 + rx]);
        if (rmax < 0.28f) open_right_rows++;
    }
    bool has_right_opening = open_right_rows >= 2;
    /* Upper-right opening + lower-right solid bar distinguishes 'G' from closed 'O'/'C' */
    int ur_open_rows = 0;
    for (int ry = 4; ry <= 7; ry++) {
        float rmax = 0.0f;
        for (int rx = 12; rx < 16; rx++) rmax = std::max(rmax, vec[(size_t)ry * 16 + rx]);
        if (rmax < 0.28f) ur_open_rows++;
    }
    char best_ch = '?';
    float best_score = -1.0f;
    const auto &bank = std::strchr(allowed, 'A') ? road_tpls_ : dist_tpls_;
    for (const CharTpl &t : bank) {
        if (!std::strchr(allowed, t.ch)) continue;
        float s_asp = !t.aspect_vec.empty() ? ncc_vec(avec, t.aspect_vec) : -1.0f;
        float s_str = ncc_vec(vec, t.vec);
        float s = thin_stem ? (s_asp > -0.5f ? s_asp : s_str) : (s_asp > -0.5f ? (0.58f * s_str + 0.42f * s_asp) : s_str);

        /* Topological hole bonuses/penalties eliminate SF Pro vs Roboto digit lookalikes */
        if (pure_digit_ctx && t.ch >= '0' && t.ch <= '9') {
            if (t.ch == '0') {
                if (hi.count == 1 && !hi.has_top_hole && !hi.has_bot_hole) s += 0.07f;
                else if (hi.count == 2) s -= 0.14f;
                else if (hi.count == 0) s -= 0.10f;
            } else if (t.ch == '8') {
                if (hi.count >= 2) s += 0.11f;
                else if (hi.count == 1) s -= 0.09f;
                else s -= 0.14f;
            } else if (t.ch == '6') {
                if (hi.count == 1 && hi.has_bot_hole) s += 0.08f;
                else if (hi.has_top_hole && !hi.has_bot_hole) s -= 0.12f;
            } else if (t.ch == '9') {
                if (hi.count == 1 && hi.has_top_hole) s += 0.08f;
                else if (hi.has_bot_hole && !hi.has_top_hole) s -= 0.12f;
            } else if (t.ch == '3' || t.ch == '5' || t.ch == '2' || t.ch == '7') {
                if (hi.count == 0) s += 0.05f;
                else s -= 0.11f;
            } else if (t.ch == '1') {
                if (asp <= 0.52f && hi.count == 0) s += 0.08f;
                else if (asp > 0.72f) s -= 0.12f;
            } else if (t.ch == '4') {
                if (asp >= 0.55f) s += 0.03f;
            }
        }
        /* Mixed-case road/shield geometry cues: separate x-height lowercase vs caps/digits & punctuation */
        if (has_lower && cap_ratio > 0.0f) {
            float dh = std::fabs(cap_ratio - t.rel_h);
            if (dh > 0.14f) s -= (dh - 0.14f) * 1.15f;
            if ((t.ch >= 'A' && t.ch <= 'Z') && cap_ratio < 0.82f) s -= 0.22f;
            if (cap_ratio >= 0.88f && (t.ch == 'c' || t.ch == 'o' || t.ch == 's' ||
                                        t.ch == 'u' || t.ch == 'v' || t.ch == 'w' ||
                                        t.ch == 'x' || t.ch == 'z')) {
                s -= 0.22f;
            }
            if (t.ch == '\'' && cap_ratio > 0.50f) s -= 0.50f;
            if ((t.ch == 'l' || t.ch == 'I') && cap_ratio < 0.65f) s -= 0.35f;
            if (asp <= 0.42f && cap_ratio >= 0.72f) {
                if (t.ch == 'i' || t.ch == 'j') s += has_dot_gap ? 0.12f : -0.14f;
                else if (t.ch == 'l' || t.ch == 'I') s += has_dot_gap ? -0.14f : 0.10f;
            }
            /* Prevent digits overriding clear lowercase/alphabetic glyphs inside street names */
            if (t.ch >= '0' && t.ch <= '9' && cap_ratio < 0.86f) s -= 0.20f;
            bool centered_hole = (hi.count == 1 && !hi.has_top_hole && !hi.has_bot_hole);
            if (t.ch == 'o' || t.ch == 'O') s += has_right_opening ? -0.14f : (centered_hole ? 0.08f : (hi.has_top_hole ? -0.18f : -0.06f));
            if (t.ch == 'p' || t.ch == 'q') s += hi.has_top_hole ? 0.10f : -0.08f;
            if (t.ch == 'G') s += (ur_open_rows >= 2 && !has_right_opening) ? 0.10f : 0.0f;
            if (t.ch == 'O' && ur_open_rows >= 2 && !has_right_opening) s -= 0.10f;
        }
        /* Lowercase unit width hints (m vs i vs k vs n) */
        if (t.ch == 'm' && asp < 0.90f) s -= 0.16f;
        if (t.ch == 'm' && asp >= 1.10f) s += 0.08f;
        if (t.ch == 'i' && asp > 0.42f) s -= 0.22f;
        if (t.ch == 'i' && asp <= 0.35f) s += 0.10f;

        if (s > best_score) {
            best_score = s;
            best_ch = t.ch;
        }
    }
    if (out_score) *out_score = best_score;
    return best_ch;
}

bool parse_waze_distance(const std::string &raw, std::string *formatted_out, int *meters_out)
{
    std::string clean;
    for (char c : raw) {
        if (c == ' ') continue;
        if (c == ',') clean.push_back('.');
        else clean.push_back((char)std::tolower((unsigned char)c));
    }
    if (clean.empty()) return false;

    size_t i = 0;
    int dots = 0;
    while (i < clean.size() && ((clean[i] >= '0' && clean[i] <= '9') || clean[i] == '.')) {
        if (clean[i] == '.') dots++;
        i++;
    }
    if (i == 0 || dots > 1) return false;
    std::string num_str = clean.substr(0, i);
    std::string unit_str = clean.substr(i);

    /* Reject malformed leading zeros (e.g. "00m" or "07m" where first digit dropped) */
    if (num_str.size() >= 2 && num_str[0] == '0' && num_str[1] != '.') return false;
    if (num_str.front() == '.' || num_str.back() == '.') return false;

    double val = std::strtod(num_str.c_str(), nullptr);
    if (!std::isfinite(val) || val < 0.0 || val > 9999.0) return false;

    /* Fuzzy repair common 1-letter OCR slips in unit suffix */
    if (unit_str == "n" || unit_str == "rn" || unit_str == "w") unit_str = "m";
    if (unit_str == "km" || unit_str == "kn") unit_str = "km";
    else if (unit_str == "mi" || unit_str == "ml") unit_str = "mi";
    else if (unit_str == "ft" || unit_str == "fi") unit_str = "ft";
    else if (unit_str == "yd") unit_str = "yd";
    else if (unit_str != "m") return false;

    double m = val;
    if (unit_str == "km") m = val * 1000.0;
    else if (unit_str == "ft") m = val * 0.3048;
    else if (unit_str == "mi") m = val * 1609.344;
    else if (unit_str == "yd") m = val * 0.9144;

    if (formatted_out) *formatted_out = num_str + " " + unit_str;
    if (meters_out) *meters_out = (int)std::lround(m);
    return true;
}

bool parse_waze_eta_clock(const std::string &raw, std::string *hhmm_out, int *hour_out, int *min_out)
{
    size_t colon = raw.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 2 >= raw.size()) return false;

    /* Scan digits just before ':' and 2 digits just after ':' */
    int h_start = (int)colon - 1;
    while (h_start > 0 && raw[h_start - 1] >= '0' && raw[h_start - 1] <= '9') h_start--;
    std::string h_str;
    for (size_t k = (size_t)h_start; k < colon; k++) {
        if (raw[k] < '0' || raw[k] > '9') return false;
        h_str.push_back(raw[k]);
    }
    if (h_str.empty() || h_str.size() > 2) return false;
    if (raw[colon + 1] < '0' || raw[colon + 1] > '9' || raw[colon + 2] < '0' || raw[colon + 2] > '9')
        return false;

    int hr = std::atoi(h_str.c_str());
    int mn = (raw[colon + 1] - '0') * 10 + (raw[colon + 2] - '0');
    if (hr < 0 || hr > 23 || mn < 0 || mn > 59) return false;

    /* Check optional AM/PM suffix shortly after MM */
    std::string rest;
    for (size_t k = colon + 3; k < raw.size() && rest.size() < 8; k++) {
        if (raw[k] != ' ') rest.push_back((char)std::toupper((unsigned char)raw[k]));
    }
    if (rest.compare(0, 2, "PM") == 0 && hr >= 1 && hr <= 11) hr += 12;
    else if (rest.compare(0, 2, "AM") == 0 && hr == 12) hr = 0;

    char buf[8];
    std::snprintf(buf, sizeof buf, "%02d:%02d", hr, mn);
    if (hhmm_out) *hhmm_out = buf;
    if (hour_out) *hour_out = hr;
    if (min_out) *min_out = mn;
    return true;
}

void parse_waze_eta_remaining(const std::string &raw, int *remain_sec_out, int *remain_m_out)
{
    int remain_sec = -1;
    int remain_m = -1;

    /* Tokenize lowercase words/numbers separated by whitespace or bullet '·' */
    std::string lower;
    lower.reserve(raw.size());
    for (char c : raw) {
        if (c == ',') lower.push_back('.');
        else lower.push_back((char)std::tolower((unsigned char)c));
    }

    std::vector<std::string> toks;
    std::string cur;
    for (char c : lower) {
        if (c == ' ' || c == '\t' || c == '|' || c == ';') {
            if (!cur.empty()) { toks.push_back(cur); cur.clear(); }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) toks.push_back(cur);

    auto starts_num = [](const std::string &s) -> bool {
        return !s.empty() && s[0] >= '0' && s[0] <= '9';
    };

    int total_min = 0;
    bool got_time = false;
    for (size_t i = 0; i < toks.size(); i++) {
        const std::string &t = toks[i];
        if (!starts_num(t)) continue;

        /* Extract leading numeric value */
        size_t pos = 0;
        while (pos < t.size() && ((t[pos] >= '0' && t[pos] <= '9') || t[pos] == '.')) pos++;
        double v = std::strtod(t.substr(0, pos).c_str(), nullptr);
        std::string u = t.substr(pos);
        if (u.empty() && i + 1 < toks.size()) u = toks[i + 1];

        if (u == "h" || u == "hr" || u == "hrs" || u.compare(0, 4, "godz") == 0 || u == "std") {
            total_min += (int)std::lround(v * 60.0);
            got_time = true;
        } else if (u == "min" || u == "mins" || u == "mni") {
            total_min += (int)std::lround(v);
            got_time = true;
        } else if (u == "km" || u == "kn" || u == "m" || u == "mi" || u == "ft" || u == "yd") {
            std::string fmt;
            int m = -1;
            if (parse_waze_distance(t.substr(0, pos) + u, &fmt, &m)) remain_m = m;
        }
    }
    if (got_time) remain_sec = std::max(0, total_min * 60);

    if (remain_sec_out) *remain_sec_out = remain_sec;
    if (remain_m_out) *remain_m_out = remain_m;
}

/* Detect Waze CarPlay numbered roundabout icon: a closed circular ring (which may shade
 * between bright foreground and dim grey arcs) enclosing a single detached digit '1'..'9'. */
static int detect_numbered_roundabout(const GrayImg &icon_norm, const GrayImg *icon_mid_gray,
                                      const WazeTemplates &tpls, float *score_out)
{
    if (score_out) *score_out = 0.0f;
    if (icon_norm.empty() || icon_norm.w < 24 || icon_norm.h < 24) return 0;

    std::vector<uint8_t> dark_vals;
    dark_vals.reserve(icon_norm.px.size());
    for (uint8_t p : icon_norm.px) {
        if (p <= 64) dark_vals.push_back(p);
    }
    uint8_t bg_est = 0;
    if (dark_vals.size() >= icon_norm.px.size() / 4 && !dark_vals.empty()) {
        std::nth_element(dark_vals.begin(), dark_vals.begin() + dark_vals.size() / 2, dark_vals.end());
        bg_est = std::min<uint8_t>(45, dark_vals[dark_vals.size() / 2]);
    }

    const int W = icon_norm.w, H = icon_norm.h;
    GrayImg rel(W, H, 0);
    for (int i = 0; i < W * H; i++) {
        int v = (int)icon_norm.px[i] - (int)bg_est;
        if (icon_mid_gray && icon_mid_gray->px.size() == rel.px.size())
            v = std::max(v, (int)icon_mid_gray->px[i] - (int)bg_est);
        rel.px[i] = v > 0 ? clamp_u8(v) : 0;
    }

    /* Segment bright components (>= 95) to isolate centered exit digit from surrounding ring */
    std::vector<int> cid((size_t)W * H, -1);
    struct RComp {
        int x0 = 1e9, y0 = 1e9, x1 = -1, y1 = -1, area = 0;
    };
    std::vector<RComp> comps;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            int idx = y * W + x;
            if (rel.px[idx] < 95 || cid[idx] >= 0) continue;
            int id = (int)comps.size();
            RComp c;
            std::queue<int> q;
            cid[idx] = id;
            q.push(idx);
            while (!q.empty()) {
                int cur = q.front();
                q.pop();
                int cx = cur % W, cy = cur / W;
                c.x0 = std::min(c.x0, cx);
                c.x1 = std::max(c.x1, cx);
                c.y0 = std::min(c.y0, cy);
                c.y1 = std::max(c.y1, cy);
                c.area++;
                for (int dy = -1; dy <= 1; dy++) {
                    for (int dx = -1; dx <= 1; dx++) {
                        int nx = cx + dx, ny = cy + dy;
                        if (nx >= 0 && ny >= 0 && nx < W && ny < H) {
                            int ni = ny * W + nx;
                            if (rel.px[ni] >= 95 && cid[ni] < 0) {
                                cid[ni] = id;
                                q.push(ni);
                            }
                        }
                    }
                }
            }
            comps.push_back(c);
        }
    }

    int best_exit = 0;
    float best_exit_sc = -1.0f;
    for (size_t ci = 0; ci < comps.size(); ci++) {
        const RComp &c = comps[ci];
        int cw = c.x1 - c.x0 + 1, ch = c.y1 - c.y0 + 1;
        if (ch < 9 || cw < 3 || c.area < 12 || cw * 100 > ch * 120 || ch * 100 > H * 58) continue;
        if (c.x0 < 4 || c.y0 < 4 || c.x1 > W - 4 || c.y1 > H - 4) continue;

        float cx0 = 0.5f * (c.x0 + c.x1), cy0 = 0.5f * (c.y0 + c.y1);
        float r_lo = std::max(10.0f, (float)ch * 0.85f);
        float r_hi = std::min(0.49f * (float)std::min(W, H), (float)ch * 1.75f);
        bool found_ring = false;

        for (float cy = cy0 - 3.0f; cy <= cy0 + 3.0f && !found_ring; cy += 1.5f) {
            for (float cx = cx0 - 3.0f; cx <= cx0 + 3.0f && !found_ring; cx += 1.5f) {
                for (float r = r_lo; r <= r_hi; r += 1.5f) {
                    int hits = 0, q0 = 0, q1 = 0, q2 = 0, q3 = 0;
                    int bot_core = 0, top_core = 0, moat_bad = 0, out_dark = 0;
                    float moat_r = std::min(r * 0.68f, std::max(0.5f * (float)std::max(cw, ch) + 1.8f, r * 0.58f));
                    for (int k = 0; k < 24; k++) {
                        double th = k * (2.0 * 3.14159265 / 24.0);
                        double cs = std::cos(th), sn = std::sin(th);
                        bool hit = false;
                        for (float rr = r * 0.76f; rr <= r * 1.24f; rr += 1.2f) {
                            int px = (int)std::lround(cx + rr * cs);
                            int py = (int)std::lround(cy + rr * sn);
                            if (px >= 0 && py >= 0 && px < W && py < H && rel.px[py * W + px] >= 34) {
                                hit = true;
                                break;
                            }
                        }
                        if (hit) {
                            hits++;
                            if (k < 6) q0++;
                            else if (k < 12) q1++;
                            else if (k < 18) q2++;
                            else q3++;
                            if (k >= 4 && k <= 8) bot_core++;
                            if (k >= 16 && k <= 20) top_core++;
                        }
                        int mx = (int)std::lround(cx + moat_r * cs);
                        int my = (int)std::lround(cy + moat_r * sn);
                        if (mx >= 0 && my >= 0 && mx < W && my < H) {
                            if (mx < c.x0 - 1 || mx > c.x1 + 1 || my < c.y0 - 1 || my > c.y1 + 1) {
                                if (rel.px[my * W + mx] >= 65) moat_bad++;
                            }
                        }
                        int ox = (int)std::lround(cx + (r * 1.48f) * cs);
                        int oy = (int)std::lround(cy + (r * 1.48f) * sn);
                        if (ox < 0 || oy < 0 || ox >= W || oy >= H || rel.px[oy * W + ox] < 42) out_dark++;
                    }
                    if (hits >= 20 && q0 >= 4 && q1 >= 4 && q2 >= 4 && q3 >= 4 &&
                        bot_core >= 3 && top_core >= 3 && moat_bad <= 2 && out_dark >= 14) {
                        found_ring = true;
                        break;
                    }
                }
            }
        }
        if (!found_ring) continue;

        /* Extract digit component with unambiguous anti-aliased fringe */
        int x0 = std::max(0, c.x0 - 1), y0 = std::max(0, c.y0 - 1);
        int x1 = std::min(W - 1, c.x1 + 1), y1 = std::min(H - 1, c.y1 + 1);
        int dw = x1 - x0 + 1, dh = y1 - y0 + 1;
        GrayImg dimg(dw, dh, 0);
        for (int yy = 0; yy < dh; yy++) {
            for (int xx = 0; xx < dw; xx++) {
                int idx = (y0 + yy) * W + (x0 + xx);
                if (cid[idx] == (int)ci) {
                    dimg.px[(size_t)yy * dw + xx] = rel.px[idx];
                } else if (rel.px[idx] >= 65 && cid[idx] < 0) {
                    bool touches_ci = false, conflict = false;
                    for (int dy = -1; dy <= 1 && !conflict; dy++) {
                        for (int dx = -1; dx <= 1; dx++) {
                            int nx = x0 + xx + dx, ny = y0 + yy + dy;
                            if (nx >= 0 && ny >= 0 && nx < W && ny < H) {
                                int nid = cid[ny * W + nx];
                                if (nid == (int)ci) touches_ci = true;
                                else if (nid >= 0) { conflict = true; break; }
                            }
                        }
                    }
                    if (touches_ci && !conflict) dimg.px[(size_t)yy * dw + xx] = rel.px[idx];
                }
            }
        }
        float d_sc = 0.0f;
        char d_ch = tpls.match_char(dimg, "123456789", &d_sc, 1.0f);
        if (d_ch >= '1' && d_ch <= '9' && d_sc >= 0.48f && d_sc > best_exit_sc) {
            best_exit_sc = d_sc;
            best_exit = d_ch - '0';
        }
    }

    if (best_exit >= 1 && best_exit <= 9 && score_out)
        *score_out = std::max(0.84f, best_exit_sc);
    return best_exit;
}

std::string classify_waze_icon(const GrayImg &icon_norm, const WazeTemplates &tpls,
                               int *roundabout_exit_out, float *score_out,
                               const GrayImg *icon_mid_gray)
{
    if (roundabout_exit_out) *roundabout_exit_out = 0;
    if (score_out) *score_out = 0.0f;
    if (icon_norm.empty()) return "";

    /* 1. Optional user-supplied external templates first (exact waze-hud parity) */
    if (!tpls.ext_icons().empty()) {
        std::vector<float> iv(icon_norm.px.size());
        for (size_t i = 0; i < iv.size(); i++) iv[i] = icon_norm.px[i] / 255.0f;
        float best_s = -1.0f;
        std::string best_l;
        for (const NamedTemplate &nt : tpls.ext_icons()) {
            /* Resize query to template dims cleanly */
            std::vector<float> q((size_t)nt.img.w * nt.img.h);
            for (int y = 0; y < nt.img.h; y++) {
                int sy = std::min(icon_norm.h - 1, y * icon_norm.h / std::max(1, nt.img.h));
                for (int x = 0; x < nt.img.w; x++) {
                    int sx = std::min(icon_norm.w - 1, x * icon_norm.w / std::max(1, nt.img.w));
                    q[(size_t)y * nt.img.w + x] = icon_norm.px[(size_t)sy * icon_norm.w + sx] / 255.0f;
                }
            }
            std::vector<float> tv(nt.img.px.size());
            for (size_t i = 0; i < tv.size(); i++) tv[i] = nt.img.px[i] / 255.0f;
            float s = ncc_vec(q, tv);
            if (s > best_s) { best_s = s; best_l = nt.label; }
        }
        if (best_s >= 0.62f && !best_l.empty()) {
            if (best_l.compare(0, 11, "roundabout_") == 0 && roundabout_exit_out)
                *roundabout_exit_out = std::atoi(best_l.c_str() + 11);
            if (score_out) *score_out = best_s;
            return best_l;
        }
    }

    /* 1b. Waze CarPlay numbered roundabout icon (shaded circular ring + centered exit digit 1..9) */
    {
        float rb_sc = 0.0f;
        int rb_ex = detect_numbered_roundabout(icon_norm, icon_mid_gray, tpls, &rb_sc);
        if (rb_ex >= 1 && rb_ex <= 9) {
            if (roundabout_exit_out) *roundabout_exit_out = rb_ex;
            if (score_out) *score_out = rb_sc;
            return "roundabout_" + std::to_string(rb_ex);
        }
    }

    GrayImg trim = trim_fg(icon_norm, 120, 2);
    if (trim.w < 10 || trim.h < 10) return "";

    /* 2. Check U-turn FIRST (two separated bottom ends with middle gap on bottom rows)
     * so tall rounded arches don't get mistaken for closed roundabout rings. */
    ArrowGeom pre_ag = analyze_arrow_component(icon_norm, 125);
    if (pre_ag.valid && pre_ag.is_uturn) {
        if (score_out) *score_out = 0.88f;
        return pre_ag.turn_deg < 0 ? "uturn_left" : "uturn_right";
    }

    /* 3. Check roundabout ring geometry (grey full ring + bright exit arc/digit).
     * Search candidate ring centers so a protruding exit arm doesn't pull cx/cy off-center. */
    {
        const GrayImg &ring_src = (icon_mid_gray && !icon_mid_gray->empty()) ? *icon_mid_gray : icon_norm;
        GrayImg ring_trim = trim_fg(ring_src, 60, 2);
        if (ring_trim.w >= 18 && ring_trim.h >= 18) {
            float rw = (float)ring_trim.w, rh = (float)ring_trim.h;
            float r_mid = std::min(rw, rh) * 0.26f;
            if (r_mid >= 6.0f) {
                int best_hits = 0;
                int bot_hits_best = 0;
                int top_hits_best = 0;
                float best_cx = rw * 0.5f, best_cy = rh * 0.45f;
                for (float cy_f = rh * 0.34f; cy_f <= rh * 0.56f; cy_f += 3.0f) {
                    for (float cx_f = rw * 0.32f; cx_f <= rw * 0.68f; cx_f += 3.0f) {
                        int ang_hits = 0, bot_hits = 0, top_hits = 0;
                        for (int k = 0; k < 24; k++) {
                            double th = k * (2.0 * 3.14159265 / 24.0);
                            bool hit = false;
                            for (float rr = r_mid * 0.65f; rr <= r_mid * 1.45f; rr += 1.5f) {
                                int px = (int)std::lround(cx_f + rr * std::cos(th));
                                int py = (int)std::lround(cy_f + rr * std::sin(th));
                                if (px >= 0 && py >= 0 && px < ring_trim.w && py < ring_trim.h &&
                                    ring_trim.px[py * ring_trim.w + px] >= 75) {
                                    hit = true;
                                    break;
                                }
                            }
                            if (hit) {
                                ang_hits++;
                                /* k in [3..9] covers lower semicircle (around 6 o'clock, +y down);
                                 * k in [15..21] covers upper arc (around 12 o'clock) so open Y-forks cannot match. */
                                if (k >= 3 && k <= 9) bot_hits++;
                                if (k >= 15 && k <= 21) top_hits++;
                            }
                        }
                        if (ang_hits > best_hits) {
                            best_hits = ang_hits;
                            bot_hits_best = bot_hits;
                            top_hits_best = top_hits;
                            best_cx = cx_f;
                            best_cy = cy_f;
                        }
                    }
                }
                if (best_hits >= 21 && bot_hits_best >= 5 && top_hits_best >= 5) {
                    int exit_n = 2;
                    double best_score_x = 0, best_score_y = -1;
                    int tip_cnt = 0;
                    for (int y = 0; y < ring_trim.h; y++) {
                        for (int x = 0; x < ring_trim.w; x++) {
                            if (ring_trim.px[y * ring_trim.w + x] >= 150) {
                                float dx = x - best_cx, dy = y - best_cy;
                                if (std::hypot(dx, dy) > r_mid * 1.38f && y < (int)(best_cy + r_mid * 0.9f)) {
                                    best_score_x += dx;
                                    best_score_y += -dy;
                                    tip_cnt++;
                                }
                            }
                        }
                    }
                    if (tip_cnt > 0) {
                        double a = std::atan2(best_score_x, best_score_y) * 180.0 / 3.14159265;
                        if (a >= 35 && a <= 135) exit_n = 1;
                        else if (a > -35 && a < 35) exit_n = 2;
                        else if (a >= -135 && a <= -35) exit_n = 3;
                        else exit_n = 4;
                    }
                    if (roundabout_exit_out) *roundabout_exit_out = exit_n;
                    if (score_out) *score_out = 0.80f;
                    return "roundabout_" + std::to_string(exit_n);
                }
            }
        }
    }

    /* 3. Check Arrive / Destination checkerboard flag or multi-square cluster */
    {
        int small_blobs = 0;
        std::vector<uint8_t> vis((size_t)trim.w * trim.h, 0);
        for (int i = 0; i < trim.w * trim.h; i++) {
            if (trim.px[i] < 130 || vis[i]) continue;
            std::queue<int> q;
            vis[i] = 1; q.push(i);
            int cnt = 0;
            while (!q.empty()) {
                int c = q.front(); q.pop(); cnt++;
                int cx = c % trim.w, cy = c / trim.w;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        int nx = cx + dx, ny = cy + dy;
                        if (nx >= 0 && ny >= 0 && nx < trim.w && ny < trim.h) {
                            int ni = ny * trim.w + nx;
                            if (!vis[ni] && trim.px[ni] >= 130) { vis[ni] = 1; q.push(ni); }
                        }
                    }
            }
            if (cnt >= 4 && cnt <= 120) small_blobs++;
        }
        if (small_blobs >= 4) {
            if (score_out) *score_out = 0.82f;
            return "arrive";
        }
    }

    /* 4. Primary geodesic stem-to-tip arrow analysis */
    ArrowGeom ag = analyze_arrow_component(icon_norm, 125);
    if (!ag.valid) return "";
    if (score_out) *score_out = 0.85f;

    if (ag.is_uturn) return ag.turn_deg < 0 ? "uturn_left" : "uturn_right";

    float a = std::fabs(ag.turn_deg);
    bool is_left = ag.turn_deg < 0;

    /* Check for secondary mid-grey alternate arm -> keep_left / keep_right */
    if (a >= 16.0f && a <= 58.0f && icon_mid_gray && !icon_mid_gray->empty()) {
        int alt_on_opp = 0;
        int mid_x = icon_mid_gray->w / 2;
        for (int y = 0; y < icon_mid_gray->h * 2 / 3; y++) {
            for (int x = 0; x < icon_mid_gray->w; x++) {
                bool on_opp = is_left ? (x > mid_x + 4) : (x < mid_x - 4);
                if (on_opp && icon_mid_gray->px[y * icon_mid_gray->w + x] >= 55 &&
                    icon_norm.px[y * icon_norm.w + x] < 95) {
                    alt_on_opp++;
                }
            }
        }
        if (alt_on_opp >= 20) return is_left ? "keep_left" : "keep_right";
    }

    if (a <= 18.0f) return "straight";
    if (a <= 55.0f) return is_left ? "slight_left" : "slight_right";
    if (a <= 118.0f) return is_left ? "left" : "right";
    return is_left ? "sharp_left" : "sharp_right";
}

TurnCardReading read_waze_turn_card_rgb(const RgbROI &roi, const WazeTemplates &tpls)
{
    TurnCardReading out;
    if (roi.empty()) return out;
    GrayImg luma = roi.to_luma();
    BannerBounds b = find_monochrome_banner(&roi, luma);
    if (!b.found) return out;
    int cw = b.x1 - b.x0, ch = b.y1 - b.y0;
    if (b.y0 > 70 || cw < 285 || ch < 88) return out;

    /* Extract card sub-regions relative to detected banner top-left (b.x0, b.y0) */
    int icon_x = b.x0 + 16, icon_y = b.y0 + 12, icon_w = std::min(104, cw / 3), icon_h = std::min(100, ch - 12);
    int dist_x = icon_x + icon_w - 6, dist_y = b.y0 + 18, dist_w = std::max(80, cw - icon_w - 22), dist_h = 84;

    GrayImg icon_hi = extract_normalized_roi(luma, icon_x, icon_y, icon_w, icon_h, b.night);
    /* Mid-contrast mask for grey secondary fork branches & roundabout rings */
    GrayImg icon_mid = icon_hi;
    for (uint8_t &p : icon_mid.px) p = p >= 70 ? p : 0;

    int rb_exit = 0;
    float icon_sc = 0.0f;
    std::string man = classify_waze_icon(icon_hi, tpls, &rb_exit, &icon_sc, &icon_mid);
    if (man.empty() || icon_sc < 0.62f) return out;

    /* Read distance row */
    GrayImg dist_img = extract_normalized_roi(luma, dist_x, dist_y, dist_w, dist_h, b.night);
    std::string dist_raw;
    float dist_sc_sum = 0.0f;
    int dist_sc_cnt = 0;
    int dist_bot_screen = b.y0 + 88;
    if (!dist_img.empty()) {
        /* Trim tightly vertically to active distance row (ignore icon/divider bleed) */
        std::vector<int> row_hits(dist_img.h, 0);
        for (int y = 0; y < dist_img.h; y++)
            for (int x = 0; x < dist_img.w; x++)
                if (dist_img.px[y * dist_img.w + x] >= 120) row_hits[y]++;
        int ry0 = -1, ry1 = -1;
        for (int y = 0; y < dist_img.h; y++) {
            if (row_hits[y] >= 2) {
                if (ry0 < 0) ry0 = y;
                ry1 = y + 1;
            }
        }
        if (ry0 >= 0 && ry1 - ry0 >= 14 && ry1 - ry0 <= 62) {
            dist_bot_screen = std::max(dist_bot_screen, dist_y + ry1 + 2);
            std::vector<Box> boxes = segment_line_boxes(dist_img.px.data(), dist_img.w, 0, ry0, dist_img.w, ry1, 115, 2, 3);
            int max_bh = 0;
            for (const Box &bx : boxes) max_bh = std::max(max_bh, bx.h);
            bool seen_space = false;
            int prev_right = -1;
            for (const Box &bx : boxes) {
                if (prev_right >= 0 && bx.x - prev_right > std::max(5, max_bh * 38 / 100)) {
                    dist_raw.push_back(' ');
                    seen_space = true;
                }
                prev_right = bx.x + bx.w;
                float cap_r = (float)bx.h / std::max(1, max_bh);
                GrayImg gbox = extract_normalized_roi(dist_img, bx.x, bx.y, bx.w, bx.h, true);
                const char *allow = (!seen_space && cap_r >= 0.45f)
                    ? "0123456789"
                    : (!seen_space ? "0123456789.," : (cap_r < 0.36f ? ".," : "mkftiyd"));
                float sc = 0.0f;
                char ch = tpls.match_char(gbox, allow, &sc, cap_r);
                if (ch != '?') {
                    dist_raw.push_back(ch);
                    dist_sc_sum += sc;
                    dist_sc_cnt++;
                }
            }
        }
    }

    std::string fmt_dist;
    int dist_m = -1;
    bool got_dist = parse_waze_distance(dist_raw, &fmt_dist, &dist_m);
    float avg_dist_sc = dist_sc_cnt > 0 ? (dist_sc_sum / dist_sc_cnt) : 0.0f;
    if ((!got_dist || dist_m < 0 || dist_sc_cnt < 2 || avg_dist_sc < 0.45f) && man != "arrive") return out;

    /* Read street & optional shield */
    int str_x = b.x0 + 14;
    int str_y = std::max(b.y0 + 96, dist_bot_screen);
    int str_w = std::max(80, cw - 24);
    int str_h = std::max(0, std::min(120, b.y1 - str_y - 4));
    std::string road_str, shield_str;
    if (str_h >= 20) {
        GrayImg str_img = extract_normalized_roi(luma, str_x, str_y, str_w, str_h, b.night);
        /* Isolate the primary street/shield horizontal band so bottom icon stem bleed cannot merge into glyphs */
        int band_peak = 200;
        {
            std::vector<int> row_hits(str_img.h, 0);
            for (int y = 0; y < str_img.h; y++)
                for (int x = 0; x < str_img.w; x++)
                    if (str_img.px[y * str_img.w + x] >= 110) row_hits[y]++;
            struct SBand { int y0, y1; long mass; };
            std::vector<SBand> sbands;
            int sy0 = -1, gap = 0;
            long mass = 0;
            for (int y = 0; y < str_img.h; y++) {
                if (row_hits[y] >= 2) {
                    if (sy0 < 0) { sy0 = y; mass = 0; }
                    mass += row_hits[y];
                    gap = 0;
                } else if (sy0 >= 0) {
                    gap++;
                    if (gap >= 3) {
                        int sy1 = y - gap + 1;
                        if (sy1 - sy0 >= 10) sbands.push_back(SBand{sy0, sy1, mass});
                        sy0 = -1;
                    }
                }
            }
            if (sy0 >= 0 && str_img.h - sy0 >= 10) sbands.push_back(SBand{sy0, str_img.h, mass});
            if (!sbands.empty()) {
                SBand best = sbands[0];
                for (const SBand &sb : sbands)
                    if (sb.mass > best.mass) best = sb;
                band_peak = 0;
                for (int y = best.y0; y < best.y1; y++)
                    for (int x = 0; x < str_img.w; x++)
                        band_peak = std::max<int>(band_peak, str_img.px[y * str_img.w + x]);
                for (int y = 0; y < best.y0; y++)
                    std::memset(&str_img.px[y * str_img.w], 0, (size_t)str_img.w);
                for (int y = best.y1; y < str_img.h; y++)
                    std::memset(&str_img.px[y * str_img.w], 0, (size_t)str_img.w);
            }
        }
        GrayImg shield_inv;
        strip_and_read_shield(&str_img, &shield_inv);

        if (!shield_inv.empty()) {
            std::vector<Box> sboxes = segment_line_boxes(shield_inv.px.data(), shield_inv.w, 0, 0, shield_inv.w, shield_inv.h, 110, 2, 6);
            int smax = 0;
            for (const Box &bx : sboxes) smax = std::max(smax, bx.h);
            for (const Box &bx : sboxes) {
                GrayImg gbox = extract_normalized_roi(shield_inv, bx.x, bx.y, bx.w, bx.h, true);
                float sc = 0.0f;
                char ch = tpls.match_char(gbox, "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ-", &sc, (float)bx.h / std::max(1, smax));
                if (sc >= 0.56f && ch != '?') shield_str.push_back(ch);
            }
        }

        int box_th = std::max(105, std::min(150, band_peak * 55 / 100));
        int split_th = std::max(140, std::min(176, band_peak * 66 / 100));
        std::vector<RoadBox> rboxes = segment_road_boxes(str_img, box_th);
        split_wide_road_boxes(&rboxes, split_th);
        if (!rboxes.empty()) {
            /* Compute baseline bottom (median of tall boxes >= 8px) and baseline-clipped line cap height
             * so descenders ('J', 'p', 'g', 'q', 'y') never shrink cap_r ratios of other letters. */
            std::vector<int> bots;
            for (const RoadBox &rb : rboxes)
                if (rb.b.h >= 8) bots.push_back(rb.b.y + rb.b.h - 1);
            int base_y = 0;
            if (!bots.empty()) {
                std::nth_element(bots.begin(), bots.begin() + bots.size() / 2, bots.end());
                base_y = bots[bots.size() / 2];
            }
            int line_cap_h = 0;
            for (const RoadBox &rb : rboxes) {
                int eh = (base_y > 0 && rb.b.h >= 8)
                    ? std::min(rb.b.h, std::max(1, std::min(rb.b.y + rb.b.h - 1, base_y + 1) - rb.b.y + 1))
                    : rb.b.h;
                line_cap_h = std::max(line_cap_h, eh);
            }
            if (line_cap_h >= 10) {
                int prev_body_r = -1;
                int good = 0, total = 0;
                std::string cand;
                std::vector<uint8_t> cand_tall;
                for (const RoadBox &rb : rboxes) {
                    const Box &bx = rb.b;
                    /* Use X bounds above descender tail for space detection so 'j'/'J' leftward hooks keep word spaces */
                    int body_x0 = bx.x + bx.w - 1, body_x1 = bx.x;
                    int y_cut = base_y > 0 ? std::min(bx.h - 1, std::max(0, base_y - bx.y)) : bx.h - 1;
                    bool found_body_x = false;
                    for (int yy = 0; yy <= y_cut; yy++) {
                        for (int xx = 0; xx < bx.w; xx++) {
                            if (rb.img.px[(size_t)yy * bx.w + xx] >= box_th) {
                                body_x0 = std::min(body_x0, bx.x + xx);
                                body_x1 = std::max(body_x1, bx.x + xx);
                                found_body_x = true;
                            }
                        }
                    }
                    if (!found_body_x) { body_x0 = bx.x; body_x1 = bx.x + bx.w - 1; }
                    if (prev_body_r >= 0 && body_x0 - prev_body_r > std::max(4, line_cap_h * 26 / 100)) {
                        cand.push_back(' ');
                        cand_tall.push_back(0);
                    }
                    prev_body_r = body_x1 + 1;
                    int eh = (base_y > 0 && bx.h >= 8)
                        ? std::min(bx.h, std::max(1, std::min(bx.y + bx.h - 1, base_y + 1) - bx.y + 1))
                        : bx.h;
                    float cap_r = (float)eh / std::max(1, line_cap_h);
                    float sc = 0.0f;
                    char ch = tpls.match_char(
                        rb.img,
                        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz.-'/",
                        &sc, cap_r);
                    total++;
                    if (sc >= 0.49f && ch != '?') {
                        cand.push_back(ch);
                        cand_tall.push_back(cap_r >= 0.86f ? 1 : 0);
                        good++;
                    }
                }
                if (good >= 2 && good * 2 >= total) {
                    auto is_alpha = [](char c) {
                        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
                    };
                    for (size_t ci = 0; ci < cand.size(); ci++) {
                        bool prev_a = ci > 0 && is_alpha(cand[ci - 1]);
                        bool next_a = ci + 1 < cand.size() && is_alpha(cand[ci + 1]);
                        bool prev_lo = ci > 0 && cand[ci - 1] >= 'a' && cand[ci - 1] <= 'z';
                        bool prev_up = ci > 0 && cand[ci - 1] >= 'A' && cand[ci - 1] <= 'Z';
                        bool next_lo = ci + 1 < cand.size() && cand[ci + 1] >= 'a' && cand[ci + 1] <= 'z';
                        if (cand[ci] == 'I' && (prev_lo || (prev_up && next_lo))) {
                            cand[ci] = 'l';
                        } else if (cand[ci] == '0' && (prev_a || next_a)) {
                            bool cap_pos = cand_tall[ci] || (!prev_a && next_lo) || (prev_up && !next_lo);
                            cand[ci] = cap_pos ? 'O' : 'o';
                        } else if (cand[ci] == '1' && (prev_lo || next_lo)) {
                            cand[ci] = (ci == 0 || cand[ci - 1] == ' ') ? 'I' : 'l';
                        } else if (cand[ci] == '5' && prev_lo && next_lo) {
                            cand[ci] = 's';
                        } else if (cand[ci] == '6' && prev_lo && next_lo) {
                            cand[ci] = 'o';
                        }
                    }
                    while (!cand.empty() && cand.back() == ' ') cand.pop_back();
                    road_str = cand;
                }
            }
        }
    }

    out.valid = true;
    out.night_card = b.night;
    out.maneuver = man;
    out.roundabout_exit = rb_exit;
    if (got_dist) {
        out.distance = fmt_dist;
        out.dist_m = dist_m;
    }
    out.road = road_str;
    out.shield = shield_str;
    out.icon_score = icon_sc;
    out.dist_score = avg_dist_sc;
    return out;
}

TurnCardReading read_waze_turn_card_gray(const GrayImg &roi, const WazeTemplates &tpls)
{
    if (roi.empty()) return TurnCardReading();
    RgbROI rgb(roi.w, roi.h);
    for (int i = 0; i < roi.w * roi.h; i++) {
        rgb.rgb[(size_t)i * 3] = roi.px[i];
        rgb.rgb[(size_t)i * 3 + 1] = roi.px[i];
        rgb.rgb[(size_t)i * 3 + 2] = roi.px[i];
    }
    return read_waze_turn_card_rgb(rgb, tpls);
}

EtaCardReading read_waze_eta_card_rgb(const RgbROI &roi, const WazeTemplates &tpls)
{
    EtaCardReading out;
    if (roi.w < 120 || roi.h < 60) return out;

    /* Reject Google Maps solid emerald-green bottom ETA pill (high G vs both R and B).
     * Translucent Waze ETA glass over green/cyan park map has high B so (g - b) stays small. */
    int green_px = 0, sample_tot = 0;
    for (int y = roi.h / 4; y < (roi.h * 3) / 4; y += 2) {
        for (int x = roi.w / 6; x < (roi.w * 2) / 3; x += 2) {
            size_t o = ((size_t)y * roi.w + x) * 3;
            int r = roi.rgb[o], g = roi.rgb[o + 1], b = roi.rgb[o + 2];
            sample_tot++;
            if (g >= r + 45 && g >= b + 35 && g >= 95) green_px++;
        }
    }
    if (sample_tot > 0 && green_px * 3 > sample_tot) return out;

    GrayImg luma = roi.to_luma();
    /* Search ETA text card region (either after 120px dock or near left edge for RHD) */
    int scan_x0 = (roi.w >= 480) ? 120 : 8;
    /* Check if dock exists by testing left strip darkness vs shifted scan */
    int scan_x1 = std::min(roi.w - 8, scan_x0 + 540);
    if (roi.w >= 580) {
        /* Pick whichever horizontal strip shows crisp high-contrast row peaks */
        int dock_score = 0;
        for (int y = roi.h / 4; y < roi.h * 3 / 4; y += 3)
            if (luma.px[y * luma.w + 40] < 95) dock_score++;
        if (dock_score == 0) scan_x0 = 8;
    }

    auto try_polarity = [&](bool white_text) -> EtaCardReading {
        EtaCardReading res;
        /* Sliding horizontal local-window normalization: adapts to narrow/translucent frosted
         * glass ETA pills without letting bright/dark open map areas merge Row 1 & Row 2. */
        GrayImg norm(scan_x1 - scan_x0, roi.h, 0);
        std::vector<int> row_active(roi.h, 0);
        std::vector<int> row_segs(roi.h, 0);
        for (int y = 0; y < roi.h; y++) {
            const uint8_t *lrow = &luma.px[(size_t)y * luma.w + scan_x0];
            bool in_seg = false;
            int local_bg = 0;
            for (int x = 0; x < norm.w; x++) {
                if ((x & 3) == 0) {
                    uint8_t win[40];
                    int wn = 0;
                    int wx0 = std::max(0, x - 34), wx1 = std::min(norm.w - 1, x + 36);
                    for (int kx = wx0; kx <= wx1 && wn < 40; kx += 2) win[wn++] = lrow[kx];
                    int q = white_text ? (wn * 28 / 100) : (wn * 72 / 100);
                    std::nth_element(win, win + q, win + wn);
                    local_bg = win[q];
                }
                int diff = white_text ? ((int)lrow[x] - local_bg) : (local_bg - (int)lrow[x]);
                if (diff > 44) {
                    norm.px[y * norm.w + x] = clamp_u8(diff * 2);
                    row_active[y]++;
                    if (!in_seg) { row_segs[y]++; in_seg = true; }
                } else {
                    in_seg = false;
                }
            }
        }

        /* Find horizontal text bands using separated glyph strokes (>= 3 segments prevents
         * a single vertical pill edge or diagonal road boundary from bridging Row 1 and Row 2). */
        struct Band { int y0, y1; };
        std::vector<Band> bands;
        int cur_y0 = -1, gap = 0;
        for (int y = 4; y < roi.h - 4; y++) {
            if (row_segs[y] >= 3 && row_active[y] >= 6) {
                gap = 0;
                if (cur_y0 < 0) cur_y0 = y;
            } else if (cur_y0 >= 0) {
                gap++;
                if (gap >= 3) {
                    int y1 = y - gap + 1;
                    if (y1 - cur_y0 >= 12) bands.push_back(Band{cur_y0, y1});
                    cur_y0 = -1;
                }
            }
        }
        if (cur_y0 >= 0 && roi.h - cur_y0 >= 12) bands.push_back(Band{cur_y0, roi.h});
        if (bands.empty()) return res;

        /* Scan Row 1 candidate bands for H:MM / HH:MM clock */
        int clock_band_idx = -1;
        std::string hhmm;
        int hr = -1, mn = -1;
        float clock_sc = 0.0f;
        int clk_x0 = 0, clk_x1 = norm.w;

        for (size_t bi = 0; bi < bands.size(); bi++) {
            const Band &bd = bands[bi];
            int bh = bd.y1 - bd.y0;
            if (bh < 16 || bh > 46) continue;
            std::vector<Box> boxes = segment_line_boxes(norm.px.data(), norm.w, 0, bd.y0, norm.w, bd.y1, 105, 2, 4);
            if (boxes.size() < 4) continue;
            int max_h = 0;
            for (const Box &bx : boxes) max_h = std::max(max_h, bx.h);

            std::string row_str;
            std::vector<float> ch_sc;
            std::vector<int> ch_x0, ch_x1;
            int prev_r = -1;
            for (size_t i = 0; i < boxes.size(); i++) {
                const Box &bx = boxes[i];
                if (prev_r >= 0 && bx.x - prev_r > std::max(5, max_h * 38 / 100)) {
                    row_str.push_back(' ');
                    ch_sc.push_back(0.0f);
                    ch_x0.push_back(bx.x);
                    ch_x1.push_back(bx.x);
                }
                prev_r = bx.x + bx.w;
                if (is_colon_box(norm, bx)) {
                    row_str.push_back(':');
                    ch_sc.push_back(0.90f);
                    ch_x0.push_back(bx.x);
                    ch_x1.push_back(bx.x + bx.w);
                    continue;
                }
                GrayImg gbox = extract_normalized_roi(norm, bx.x, bx.y, bx.w, bx.h, true);
                float cap_r = (float)bx.h / std::max(1, max_h);
                /* Allow AM/PM letters only after ':MM'; match all clock digits strictly as digits */
                size_t col_so_far = row_str.find(':');
                bool after_clock = (col_so_far != std::string::npos && row_str.size() >= col_so_far + 3);
                const char *allow = after_clock ? "0123456789APM" : "0123456789";
                float sc = 0.0f;
                char ch = tpls.match_char(gbox, allow, &sc, cap_r);
                if (ch != '?') {
                    row_str.push_back(ch);
                    ch_sc.push_back(sc);
                    ch_x0.push_back(bx.x);
                    ch_x1.push_back(bx.x + bx.w);
                }
            }
            if (parse_waze_eta_clock(row_str, &hhmm, &hr, &mn)) {
                /* Score strictly over the parsed H:MM/HH:MM clock characters so localized labels
                 * ("u celu", "arrival", "przyjazd") cannot pull confidence below threshold. */
                size_t col_pos = row_str.find(':');
                size_t hs = col_pos;
                while (hs > 0 && row_str[hs - 1] >= '0' && row_str[hs - 1] <= '9') hs--;
                size_t ce = col_pos + 3;
                float csum = 0.0f;
                int ccnt = 0;
                for (size_t k = hs; k < ce && k < ch_sc.size(); k++) {
                    csum += ch_sc[k];
                    ccnt++;
                }
                clock_band_idx = (int)bi;
                clock_sc = ccnt > 0 ? (csum / ccnt) : 0.7f;
                clk_x0 = hs < ch_x0.size() ? ch_x0[hs] : 0;
                clk_x1 = (ce > 0 && ce - 1 < ch_x1.size()) ? ch_x1[ce - 1] : norm.w;
                break;
            }
        }
        /* Validate Row 1 sits inside a coherent ETA pill background (rejects raw map/scrolling clutter) */
        if (clock_band_idx < 0 || clock_sc < 0.65f) return res;
        {
            const Band &cbd = bands[(size_t)clock_band_idx];
            int mid_y = (cbd.y0 + cbd.y1) / 2;
            int bx0 = std::max(0, clk_x0 - 10);
            int bx1 = std::min(norm.w, std::max(clk_x1 + 120, clk_x0 + 260));
            uint8_t bg_samp[600];
            int sw = std::min(580, std::max(1, bx1 - bx0));
            for (int x = 0; x < sw; x++) bg_samp[x] = luma.px[mid_y * luma.w + scan_x0 + bx0 + x];
            std::sort(bg_samp, bg_samp + sw);
            uint8_t bg_lo = white_text ? bg_samp[sw * 8 / 100] : bg_samp[sw * 58 / 100];
            uint8_t bg_hi = white_text ? bg_samp[sw * 42 / 100] : bg_samp[sw * 92 / 100];
            if (bg_hi - bg_lo > 85) return res;
        }

        int remain_sec = -1, remain_m = -1;
        /* Check the band below Row 1 for duration · distance anchored horizontally near clock */
        int r2_x0 = std::max(0, clk_x0 - 24);
        int r2_x1 = std::min(norm.w, clk_x0 + 380);
        for (size_t bi = (size_t)clock_band_idx + 1; bi < bands.size(); bi++) {
            const Band &bd = bands[bi];
            int r2_y1 = std::min(norm.h, bd.y1 + 4);
            GrayImg r2_sub = extract_normalized_roi(norm, r2_x0, bd.y0, r2_x1 - r2_x0, r2_y1 - bd.y0, true);
            std::vector<RoadBox> r2_raw = segment_road_boxes(r2_sub, 118);
            split_wide_road_boxes(&r2_raw, 155);
            if (r2_raw.size() < 3) continue;
            /* Stop before pill border or right-edge map clutter separated by a large horizontal gap */
            std::vector<RoadBox> r2_boxes;
            int bh_est = bd.y1 - bd.y0;
            int stop_gap = std::max(38, bh_est * 24 / 10);
            for (size_t ri = 0; ri < r2_raw.size(); ri++) {
                if (!r2_boxes.empty() && r2_raw[ri].b.x - (r2_boxes.back().b.x + r2_boxes.back().b.w) > stop_gap)
                    break;
                r2_boxes.push_back(std::move(r2_raw[ri]));
            }
            if (r2_boxes.size() < 3) continue;
            /* Compute baseline-clipped cap height so comma descenders do not shrink cap_r */
            std::vector<int> r2_bots;
            for (const RoadBox &rb : r2_boxes)
                if (rb.b.h >= 6) r2_bots.push_back(rb.b.y + rb.b.h - 1);
            int r2_base = 0;
            if (!r2_bots.empty()) {
                std::nth_element(r2_bots.begin(), r2_bots.begin() + r2_bots.size() / 2, r2_bots.end());
                r2_base = r2_bots[r2_bots.size() / 2];
            }
            int max_h = 0;
            for (const RoadBox &rb : r2_boxes) {
                int eh = (r2_base > 0 && rb.b.h >= 6)
                    ? std::min(rb.b.h, std::max(1, std::min(rb.b.y + rb.b.h - 1, r2_base + 1) - rb.b.y + 1))
                    : rb.b.h;
                max_h = std::max(max_h, eh);
            }
            std::string r2_str;
            int prev_r = -1;
            int band_mid = bh_est / 2;
            for (const RoadBox &rb : r2_boxes) {
                const Box &bx = rb.b;
                if (prev_r >= 0 && bx.x - prev_r > std::max(5, max_h * 36 / 100)) r2_str.push_back(' ');
                prev_r = bx.x + bx.w;
                int eh = (r2_base > 0 && bx.h >= 6)
                    ? std::min(bx.h, std::max(1, std::min(bx.y + bx.h - 1, r2_base + 1) - bx.y + 1))
                    : bx.h;
                float cap_r = (float)eh / std::max(1, max_h);
                /* Mid-height centered dot '·' separator (strictly above baseline so ','/'.' stay decimal points) */
                int yc = bx.y + bx.h / 2;
                if (bx.w <= std::max(7, max_h * 38 / 100) && bx.h <= std::max(7, max_h * 38 / 100) &&
                    std::abs(yc - band_mid) <= std::max(3, max_h / 5) &&
                    bx.y + bx.h <= band_mid + std::max(3, max_h * 22 / 100)) {
                    r2_str.push_back(' ');
                    continue;
                }
                /* Keep digits unambiguous within numeric tokens: never allow 'i'/'r' while reading '11' */
                bool word_start = r2_str.empty() || r2_str.back() == ' ';
                bool prev_num = !word_start &&
                    ((r2_str.back() >= '0' && r2_str.back() <= '9') || r2_str.back() == '.' || r2_str.back() == ',');
                const char *allow = (word_start || prev_num)
                    ? ((bx.h <= std::max(7, max_h * 45 / 100) && bx.y + bx.h >= r2_base) ? ".," : "0123456789.,mkh")
                    : "mkfitinhrydgozs";
                float sc = 0.0f;
                char ch = tpls.match_char(rb.img, allow, &sc, cap_r);
                if (ch != '?') r2_str.push_back(ch);
            }
            parse_waze_eta_remaining(r2_str, &remain_sec, &remain_m);
            if (remain_sec >= 0 || remain_m >= 0) break;
        }

        res.valid = true;
        res.eta_text = hhmm;
        res.eta_hour = hr;
        res.eta_min = mn;
        res.remain_sec = remain_sec;
        res.remain_m = remain_m;
        res.score = clock_sc;
        return res;
    };

    EtaCardReading night_r = try_polarity(true);
    if (night_r.valid) return night_r;
    return try_polarity(false);
}

EtaCardReading read_waze_eta_card_gray(const GrayImg &roi, const WazeTemplates &tpls)
{
    if (roi.empty()) return EtaCardReading();
    RgbROI rgb(roi.w, roi.h);
    for (int i = 0; i < roi.w * roi.h; i++) {
        rgb.rgb[(size_t)i * 3] = roi.px[i];
        rgb.rgb[(size_t)i * 3 + 1] = roi.px[i];
        rgb.rgb[(size_t)i * 3 + 2] = roi.px[i];
    }
    return read_waze_eta_card_rgb(rgb, tpls);
}

/* Read Waze's thick white arrow drawn on the cluster map ahead of chevron,
 * scaled proportionally for both 1088x480 and 1632x720 FullView streams. */
MapArrowReading read_waze_map_arrow(const uint8_t *y_plane, int w, int h)
{
    MapArrowReading out;
    if (!y_plane || w < 160 || h < 120) return out;
    float sx = w / 1088.0f, sy = h / 480.0f;
    int rx0 = std::max(0, (int)std::lround((544.0f - 180.0f) * sx));
    int rx1 = std::min(w, (int)std::lround((544.0f + 180.0f) * sx));
    int ry0 = std::max(0, (int)std::lround((290.0f - 110.0f) * sy));
    int ry1 = std::min(h, (int)std::lround((290.0f - 12.0f) * sy));
    int rw = rx1 - rx0, rh = ry1 - ry0;
    if (rw < 20 || rh < 20) return out;

    GrayImg crop(rw, rh, 0);
    int bright = 0;
    for (int y = 0; y < rh; y++) {
        for (int x = 0; x < rw; x++) {
            uint8_t v = y_plane[(size_t)(ry0 + y) * w + (rx0 + x)];
            crop.px[(size_t)y * rw + x] = v;
            if (v >= 225) bright++;
        }
    }
    if (bright < 45 || bright > (rw * rh) / 3) return out;

    /* Mask out low-luma pixels so only bright crisp arrow stands out */
    for (uint8_t &p : crop.px) p = (p >= 220) ? 255 : 0;

    ArrowGeom ag = analyze_arrow_component(crop, 200);
    if (!ag.valid) return out;
    /* Arrow painted on cluster map typically has minimum physical size */
    if (ag.w < (int)(10 * sx) && ag.h < (int)(10 * sy)) return out;

    float a = std::fabs(ag.turn_deg);
    bool left = ag.turn_deg < 0;
    out.found = true;
    out.angle_deg = ag.turn_deg;
    out.cx = rx0 + rw / 2;
    out.cy = ry0 + rh / 2;
    if (ag.is_uturn) out.maneuver = left ? "uturn_left" : "uturn_right";
    else if (a <= 20.0f) out.maneuver = "straight";
    else if (a <= 55.0f) out.maneuver = left ? "slight_left" : "slight_right";
    else if (a <= 118.0f) out.maneuver = left ? "left" : "right";
    else out.maneuver = left ? "sharp_left" : "sharp_right";
    return out;
}

/* Trace Waze's cyan route ribbon ahead of chevron in I420/yuv_atlas buffer. */
GeoRouteReading trace_waze_cluster_route(const uint8_t *atlas, int w, int h)
{
    GeoRouteReading out;
    if (!atlas || w < 320 || h < 160) return out;

    const float sx = w / 1088.0f, sy = h / 480.0f;
    const int MW = w / 2, MH = h / 2;
    auto is_cyan_px = [&](int x, int y) -> bool {
        if (x < 0 || y < 0 || x >= w || y >= h) return false;
        uint8_t yv = atlas[(size_t)y * w + x];
        size_t uv_row = (size_t)h + (size_t)(y / 2);
        uint8_t u = atlas[uv_row * w + (size_t)(x / 2)];
        uint8_t v = atlas[uv_row * w + (size_t)(w / 2 + x / 2)];
        /* Accept both night cyan route and Waze standard purple/violet route ribbon */
        bool cyan_route = yv >= 115 && u >= 152 && (int)u - (int)v >= 60 && v <= 98;
        bool purple_route = yv >= 52 && yv <= 165 && u >= 162 && (int)u - (int)v >= 24 && v >= 100 && v <= 165;
        return cyan_route || purple_route;
    };

    /* Downsampled 2x2 binary mask of cyan route pixels in the forward map region */
    std::vector<uint8_t> cyan((size_t)MW * MH, 0);
    int y_lim_top = std::max(0, (int)std::lround(15.0f * sy));
    int y_lim_bot = std::min(MH - 1, (int)std::lround(170.0f * sy));
    for (int my = y_lim_top; my <= y_lim_bot; my++) {
        for (int mx = 0; mx < MW; mx++) {
            if (is_cyan_px(mx * 2, my * 2)) cyan[(size_t)my * MW + mx] = 1;
        }
    }

    int car_mx = (int)std::lround(544.0f * sx * 0.5f);
    int seed_my0 = std::max(y_lim_top, (int)std::lround(90.0f * sy));
    int seed_my1 = std::min(y_lim_bot, (int)std::lround(158.0f * sy));
    int seed_mx0 = std::max(0, car_mx - (int)std::lround(16.0f * sx));
    int seed_mx1 = std::min(MW - 1, car_mx + (int)std::lround(16.0f * sx));

    /* Find connected cyan components and locate the car-ahead stem */
    std::vector<int> comp_id((size_t)MW * MH, -1);
    struct Comp {
        int id = -1;
        std::vector<int> pts;
        int min_x = 1e9, max_x = -1, min_y = 1e9, max_y = -1;
        int base_x = 0, base_y = 0, top_x = 0, top_y = 0;
    };
    std::vector<Comp> comps;
    for (int my = y_lim_top; my <= y_lim_bot; my++) {
        for (int mx = 0; mx < MW; mx++) {
            int idx = my * MW + mx;
            if (!cyan[idx] || comp_id[idx] >= 0) continue;
            Comp c;
            c.id = (int)comps.size();
            std::queue<int> q;
            comp_id[idx] = c.id;
            q.push(idx);
            while (!q.empty()) {
                int cur = q.front(); q.pop();
                c.pts.push_back(cur);
                int cx = cur % MW, cy = cur / MW;
                c.min_x = std::min(c.min_x, cx); c.max_x = std::max(c.max_x, cx);
                if (cy < c.min_y) { c.min_y = cy; c.top_x = cx; c.top_y = cy; }
                if (cy > c.max_y) { c.max_y = cy; c.base_x = cx; c.base_y = cy; }
                for (int dy = -1; dy <= 1; dy++) {
                    for (int dx = -1; dx <= 1; dx++) {
                        int nx = cx + dx, ny = cy + dy;
                        if (nx >= 0 && ny >= y_lim_top && nx < MW && ny <= y_lim_bot) {
                            int ni = ny * MW + nx;
                            if (cyan[ni] && comp_id[ni] < 0) { comp_id[ni] = c.id; q.push(ni); }
                        }
                    }
                }
            }
            comps.push_back(std::move(c));
        }
    }

    int dark_near_seed = 0, tot_near_seed = 0;
    for (int my = seed_my0; my <= seed_my1; my++) {
        for (int mx = seed_mx0; mx <= seed_mx1; mx++) {
            tot_near_seed++;
            if (atlas[(size_t)(my * 2) * w + (mx * 2)] < 55) dark_near_seed++;
        }
    }

    /* Select stem component touching near car chevron with genuine vertical route stem length */
    int stem_idx = -1;
    int best_stem_score = 0;
    for (size_t i = 0; i < comps.size(); i++) {
        const Comp &c = comps[i];
        int dy_span = c.max_y - c.min_y + 1;
        if ((int)c.pts.size() < (int)(36.0f * sx * sy) ||
            (dy_span < (int)(12.0f * sy) && c.max_x - c.min_x < (int)(16.0f * sx))) continue;
        bool in_seed = false;
        for (int idx : c.pts) {
            int cx = idx % MW, cy = idx / MW;
            if (cx >= seed_mx0 && cx <= seed_mx1 && cy >= seed_my0 && cy <= seed_my1) { in_seed = true; break; }
        }
        if (in_seed && (int)c.pts.size() > best_stem_score) {
            best_stem_score = (int)c.pts.size();
            stem_idx = (int)i;
        }
    }
    if (stem_idx < 0) {
        if (tot_near_seed > 0 && dark_near_seed * 2 > tot_near_seed) out.seed_covered = true;
        out.passed = true;
        return out;
    }

    out.found = true;
    std::vector<int> trace_pts = comps[stem_idx].pts;
    int stem_base_x = comps[stem_idx].base_x, stem_base_y = comps[stem_idx].base_y;
    int cur_top_x = comps[stem_idx].top_x, cur_top_y = comps[stem_idx].top_y;

    /* Jump across street-label dark boxes occluding route above stem_top */
    std::vector<bool> used(comps.size(), false);
    used[stem_idx] = true;
    for (int hop = 0; hop < 3; hop++) {
        int next_idx = -1;
        float best_d = 1e9f;
        for (size_t i = 0; i < comps.size(); i++) {
            if (used[i]) continue;
            const Comp &c = comps[i];
            if ((int)c.pts.size() < 12) continue;
            /* Must lie mostly above or beside current top within street-box range */
            if (c.min_y > cur_top_y + (int)std::lround(8.0f * sy)) continue;
            for (int idx : c.pts) {
                int cx = idx % MW, cy = idx / MW;
                float dx = (float)(cx - cur_top_x) / sx;
                float dy = (float)(cur_top_y - cy) / sy;
                if (dy < -8.0f || dy > 65.0f || std::fabs(dx) > 75.0f) continue;
                float d = std::hypot(dx, dy);
                if (d < best_d) { best_d = d; next_idx = (int)i; }
            }
        }
        if (next_idx < 0) break;
        used[next_idx] = true;
        trace_pts.insert(trace_pts.end(), comps[next_idx].pts.begin(), comps[next_idx].pts.end());
        if (comps[next_idx].min_y < cur_top_y) {
            cur_top_x = comps[next_idx].top_x;
            cur_top_y = comps[next_idx].top_y;
        }
    }

    /* Locate farthest/bend extreme point from stem_base */
    int far_x = cur_top_x, far_y = cur_top_y;
    float best_dx = 0;
    float max_dist = 0;
    for (int idx : trace_pts) {
        int cx = idx % MW, cy = idx / MW;
        float dx = (float)(cx - stem_base_x);
        float dy = (float)(stem_base_y - cy);
        float d = std::hypot(dx, dy);
        if (d > max_dist) { max_dist = d; far_x = cx; far_y = cy; }
        if (std::fabs(dx) > std::fabs(best_dx)) best_dx = dx;
    }

    out.arc = (int)std::lround(max_dist * 2.0f);
    out.dist_px = out.arc;

    /* Combine endpoint offset with extreme sideways departure for turn direction */
    float end_dx_m = (float)(far_x - stem_base_x) * 2.0f;
    float eff_dx_m = std::fabs(end_dx_m) >= 16.0f * sx ? end_dx_m : (best_dx * 2.0f);
    if (std::fabs(eff_dx_m) >= 20.0f * sx) {
        out.bend_x = far_x * 2;
        out.bend_y = far_y * 2;
        out.bend_side = eff_dx_m < 0 ? "left" : "right";
        float dy_m = (float)std::max(1, (stem_base_y - far_y) * 2);
        out.bend_angle = (float)(std::atan2(std::fabs(eff_dx_m), dy_m) * 180.0 / 3.14159265);
        out.conf = std::min(1.0f, std::fabs(eff_dx_m) / (45.0f * sx));
        if (dy_m <= 36.0f * sy && std::fabs(eff_dx_m) >= 24.0f * sx) out.passed = true;
    }
    return out;
}

/* ---- WazeScreenGrab ---- */
WazeScreenGrab::WazeScreenGrab(std::string fifo_path, int fps, std::string grabber_bin)
    : fifo_path_(std::move(fifo_path)), fps_(fps), bin_path_(std::move(grabber_bin)) {}

WazeScreenGrab::~WazeScreenGrab()
{
    stop_.store(true);
    wanted_.store(false);
    if (th_.joinable()) th_.join();
}

void WazeScreenGrab::set_enabled(bool on)
{
    wanted_.store(on);
    if (on && !th_.joinable() && fps_ > 0) {
        stop_.store(false);
        th_ = std::thread(&WazeScreenGrab::worker, this);
    }
}

bool WazeScreenGrab::take(ScreenCropPair *out)
{
    std::lock_guard<std::mutex> lock(mu_);
    if (!has_new_ || !out) return false;
    *out = latest_;
    has_new_ = false;
    return true;
}

static void reap_grabber_pid(pid_t pid)
{
    if (pid <= 0) return;
    kill(pid, SIGTERM);
    int st = 0;
    for (int i = 0; i < 20; i++) {
        if (waitpid(pid, &st, WNOHANG) == pid) return;
        usleep(50000);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
}

void WazeScreenGrab::worker()
{
    const size_t full_bytes = (size_t)kScreenW * kScreenH * 4;
    std::vector<uint8_t> buf(full_bytes);
    int backoff_ms = 3000;

    auto sleep_while_wanted = [&](int ms) {
        for (int w = 0; w < ms && !stop_.load() && wanted_.load(); w += 200)
            usleep(200000);
    };

    while (!stop_.load()) {
        if (!wanted_.load()) {
            running_.store(false);
            state_.store(0);
            usleep(200000);
            continue;
        }
        if (access(bin_path_.c_str(), X_OK) != 0) {
            state_.store(2);
            if (!logged_missing_) {
                logged_missing_ = true;
                log_info("waze_nav: %s absent; screen card extraction disabled", bin_path_.c_str());
            }
            running_.store(false);
            sleep_while_wanted(1000);
            continue;
        }

        unlink(fifo_path_.c_str());
        if (mkfifo(fifo_path_.c_str(), 0600) < 0 && errno != EEXIST) {
            state_.store(3);
            log_warn("waze_nav: mkfifo %s: %s", fifo_path_.c_str(), strerror(errno));
            sleep_while_wanted(1000);
            continue;
        }

        /* Open read-write (O_RDWR | O_CLOEXEC) matching waze-hud ScreenGrab so open never
         * blocks or trips premature POLLHUP before winston-grabber attaches; dead grabber
         * is detected cleanly via waitpid(..., WNOHANG). */
        const int fd = open(fifo_path_.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            state_.store(5);
            log_warn("waze_nav: open fifo %s: %s", fifo_path_.c_str(), strerror(errno));
            unlink(fifo_path_.c_str());
            sleep_while_wanted(1000);
            continue;
        }

        /* Ensure winston-grabber sees MGU's Wayland socket (/run/wayland) even when
         * waze-on-cluster runs under systemd without XDG_RUNTIME_DIR, and reset the
         * inherited signal mask (waze-on-cluster's main thread blocks SIGTERM). */
        std::string xdg_val = "/run/wayland";
        if (access(xdg_val.c_str(), F_OK) != 0) {
            const char *cur_xdg = std::getenv("XDG_RUNTIME_DIR");
            if (cur_xdg && cur_xdg[0]) xdg_val = cur_xdg;
        }
        const std::string xdg_env = "XDG_RUNTIME_DIR=" + xdg_val;
        std::vector<char *> envp;
        if (environ) {
            for (char **e = environ; *e; e++) {
                if (std::strncmp(*e, "XDG_RUNTIME_DIR=", 16) != 0) envp.push_back(*e);
            }
        }
        envp.push_back(const_cast<char *>(xdg_env.c_str()));
        envp.push_back(nullptr);

        char fps_arg[32];
        std::snprintf(fps_arg, sizeof fps_arg, "--fps=%d", std::max(1, fps_));
        char *argv[] = {
            const_cast<char *>(bin_path_.c_str()),
            const_cast<char *>("--screen=center"),
            const_cast<char *>("--geometry=1920x720"),
            fps_arg,
            const_cast<char *>("--num-frames=0"),
            const_cast<char *>("--pipeline=rgb,file"),
            const_cast<char *>(fifo_path_.c_str()),
            nullptr
        };

        posix_spawn_file_actions_t fa;
        posix_spawnattr_t at;
        posix_spawn_file_actions_init(&fa);
        posix_spawnattr_init(&at);
        for (int sfd = 0; sfd < 3; sfd++)
            posix_spawn_file_actions_addopen(&fa, sfd, "/dev/null", O_RDWR, 0);
        sigset_t none;
        sigemptyset(&none);
        posix_spawnattr_setsigmask(&at, &none);
        posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK);

        pid_t pid = -1;
        const int spawn_err = posix_spawn(&pid, bin_path_.c_str(), &fa, &at, argv, envp.data());
        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&at);

        if (spawn_err != 0 || pid <= 0) {
            state_.store(4);
            log_warn("waze_nav: spawn %s: %s", bin_path_.c_str(), strerror(spawn_err ? spawn_err : errno));
            close(fd);
            unlink(fifo_path_.c_str());
            sleep_while_wanted(backoff_ms);
            backoff_ms = std::min(backoff_ms * 2, 30000);
            continue;
        }

#ifdef __APPLE__
        /* Darwin poll() on an O_RDWR FIFO misses writer wakeups; use non-blocking reads on macOS host tests. */
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        int idle_ms = 0;
#endif
        auto check_grabber_exited = [&]() -> bool {
            int st = 0;
            if (waitpid(pid, &st, WNOHANG) != pid) return false;
            pid = -1;
            log_warn("waze_nav: grabber exited (%s %d); retrying in %d ms",
                     WIFSIGNALED(st) ? "signal" : "status",
                     WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st),
                     backoff_ms);
            return true;
        };
        state_.store(1); /* waiting for 1st frame from winston-grabber */
        bool got_any_frame = false;
        while (!stop_.load() && wanted_.load()) {
            size_t got = 0;
            bool ok_read = true;
            while (got < full_bytes && !stop_.load() && wanted_.load()) {
#ifdef __APPLE__
                ssize_t r = read(fd, buf.data() + got, full_bytes - got);
                if (r > 0) {
                    got += (size_t)r;
                    idle_ms = 0;
                    continue;
                }
                if (r == 0) { ok_read = false; break; }
                if (errno == EINTR) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) { ok_read = false; break; }
                usleep(1000);
                if (++idle_ms >= 250) {
                    idle_ms = 0;
                    if (check_grabber_exited()) { ok_read = false; break; }
                }
#else
                struct pollfd pfd{fd, POLLIN, 0};
                int pr = poll(&pfd, 1, 500);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    ok_read = false;
                    break;
                }
                if (pr == 0) {
                    if (check_grabber_exited()) { ok_read = false; break; }
                    continue;
                }
                ssize_t r = read(fd, buf.data() + got, full_bytes - got);
                if (r > 0) got += (size_t)r;
                else if (r == 0) { ok_read = false; break; }
                else if (errno != EINTR && errno != EAGAIN) { ok_read = false; break; }
#endif
            }
            if (!ok_read) {
                state_.store(7);
                break;
            }
            if (got != full_bytes) continue;

            got_any_frame = true;
            backoff_ms = 3000;
            running_.store(true);
            state_.store(6);

            /* Extract top-left (Turn Card) & bottom-left (ETA Pill) RGB crops */
            ScreenCropPair pair;
            pair.top = RgbROI(kCropW, kTopCropH);
            pair.bot = RgbROI(kCropW, kBotCropH);
            for (int y = 0; y < kTopCropH; y++) {
                const uint8_t *src = buf.data() + ((size_t)y * kScreenW) * 4;
                uint8_t *dst = pair.top.rgb.data() + ((size_t)y * kCropW) * 3;
                for (int x = 0; x < kCropW; x++) {
                    /* BGRA in memory -> R, G, B */
                    dst[x * 3 + 0] = src[x * 4 + 2];
                    dst[x * 3 + 1] = src[x * 4 + 1];
                    dst[x * 3 + 2] = src[x * 4 + 0];
                }
            }
            for (int y = 0; y < kBotCropH; y++) {
                const uint8_t *src = buf.data() + ((size_t)(kBotCropY + y) * kScreenW) * 4;
                uint8_t *dst = pair.bot.rgb.data() + ((size_t)y * kCropW) * 3;
                for (int x = 0; x < kCropW; x++) {
                    dst[x * 3 + 0] = src[x * 4 + 2];
                    dst[x * 3 + 1] = src[x * 4 + 1];
                    dst[x * 3 + 2] = src[x * 4 + 0];
                }
            }
            {
                std::lock_guard<std::mutex> lock(mu_);
                latest_ = std::move(pair);
                has_new_ = true;
            }
        }
        close(fd);
        running_.store(false);
        reap_grabber_pid(pid);
        unlink(fifo_path_.c_str());
        if (!stop_.load() && wanted_.load()) {
            sleep_while_wanted(backoff_ms);
            if (!got_any_frame) backoff_ms = std::min(backoff_ms * 2, 30000);
        }
    }
    unlink(fifo_path_.c_str());
}

/* ---- WazeNavExtractor ---- */
WazeNavExtractor::WazeNavExtractor(bool enabled, int grab_fps,
                                   const std::string &templates_dir,
                                   const std::string &grab_fifo)
    : enabled_(enabled), grab_(grab_fifo, grab_fps)
{
    if (!templates_dir.empty()) {
        std::string rep;
        int n = tpls_.load_dir(templates_dir, &rep);
        if (n > 0) log_info("waze_nav: loaded %d custom templates from %s", n, templates_dir.c_str());
    }
}

WazeNavExtractor::~WazeNavExtractor() { grab_.set_enabled(false); }

void WazeNavExtractor::set_templates_dir(const std::string &dir)
{
    if (!dir.empty()) tpls_.load_dir(dir);
}

void WazeNavExtractor::update_cluster_frame(const uint8_t *atlas, int w, int h, int64_t now_ms)
{
    if (!enabled_ || snap_.someip_guided || !snap_.live) return;
    if (last_map_ms_ >= 0 && now_ms - last_map_ms_ < 200) return;
    last_map_ms_ = now_ms;
    snap_.map_arrow = read_waze_map_arrow(atlas, w, h);
    snap_.geo = trace_waze_cluster_route(atlas, w, h);
    snap_.ts_ms = now_ms;
}

void WazeNavExtractor::tick(bool live, bool someip_guided, int64_t now_ms)
{
    snap_.live = live;
    snap_.someip_guided = someip_guided;
    snap_.ts_ms = now_ms;
    snap_.capture_state = grab_.state();
    snap_.capture_frames = capture_frames_;
    snap_.capture_age_ms = last_grab_ms_ >= 0 ? std::max<int64_t>(0, now_ms - last_grab_ms_) : -1;

    if (!enabled_ || !live || someip_guided) {
        grab_.set_enabled(false);
        snap_.card_visible = false;
        snap_.route = false;
        snap_.source.clear();
        snap_.card = TurnCardReading();
        snap_.eta = EtaCardReading();
        pending_card_ = TurnCardReading();
        card_agree_ = 0;
        held_card_ = TurnCardReading();
        pending_eta_ = EtaCardReading();
        eta_agree_ = 0;
        route_confirmed_ = false;
        route_confirmed_until_ms_ = 0;
        if (!live || someip_guided) {
            snap_.map_arrow = MapArrowReading();
            snap_.geo = GeoRouteReading();
        }
        return;
    }

    grab_.set_enabled(true);
    ScreenCropPair crops;
    if (grab_.take(&crops)) {
        last_grab_ms_ = now_ms;
        capture_frames_++;

        TurnCardReading c = read_waze_turn_card_rgb(crops.top, tpls_);
        EtaCardReading e = read_waze_eta_card_rgb(crops.bot, tpls_);

        /* Confirm genuine active Waze navigation before emitting Turn Card / ETA Pill:
         * requires cluster route geometry/arrow OR Turn Card + full ETA Pill (with remaining time/distance)
         * so random CarPlay UI scrolling cards/clocks never trigger false overlays while still allowing
         * Row 2 video-frame jitter once a route/card is active. */
        bool eta_has_rem = e.valid && (e.remain_sec >= 0 || e.remain_m >= 0);
        bool eta_prev_rem = pending_eta_.valid && pending_eta_.eta_text == e.eta_text &&
                            (pending_eta_.remain_sec >= 0 || pending_eta_.remain_m >= 0);
        bool map_route_on = snap_.geo.found || snap_.geo.seed_covered || snap_.map_arrow.found;
        if (map_route_on || (c.valid && e.valid && (eta_has_rem || eta_prev_rem))) {
            route_confirmed_ = true;
            route_confirmed_until_ms_ = now_ms + 3000;
        } else if (route_confirmed_ && (c.valid || (e.valid && (eta_has_rem || eta_prev_rem)))) {
            route_confirmed_until_ms_ = now_ms + 3000;
        } else if (now_ms > route_confirmed_until_ms_) {
            route_confirmed_ = false;
        }

        if (!route_confirmed_) {
            c = TurnCardReading();
            e = EtaCardReading();
        } else if (e.valid && !eta_has_rem && !eta_prev_rem && !map_route_on && !c.valid &&
                   !(snap_.eta.valid && snap_.eta.eta_text == e.eta_text)) {
            e = EtaCardReading();
        }

        if (c.valid) {
            miss_card_streak_ = 0;
            if (c == pending_card_) card_agree_++;
            else { pending_card_ = c; card_agree_ = 1; }
            if (card_agree_ >= 2) {
                held_card_ = c;
                card_hold_until_ms_ = now_ms + 3000;
                snap_.card = c;
                snap_.card_visible = true;
                snap_.source = "card";
            }
        } else {
            miss_card_streak_++;
            if (miss_card_streak_ >= 2) snap_.card_visible = false;
            if (route_confirmed_ && held_card_.valid && now_ms <= card_hold_until_ms_) {
                snap_.card = held_card_;
                snap_.source = "hold";
            } else {
                snap_.card = TurnCardReading();
                snap_.source = (route_confirmed_ && snap_.map_arrow.found) ? "map" : "";
            }
        }

        if (e.valid) {
            if (pending_eta_.valid && e.eta_text == pending_eta_.eta_text) eta_agree_++;
            else { pending_eta_ = e; eta_agree_ = 1; }
            if (eta_agree_ >= 2) {
                if (e.remain_sec < 0) {
                    if (pending_eta_.valid && pending_eta_.eta_text == e.eta_text && pending_eta_.remain_sec >= 0)
                        e.remain_sec = pending_eta_.remain_sec;
                    else if (snap_.eta.valid && snap_.eta.eta_text == e.eta_text)
                        e.remain_sec = snap_.eta.remain_sec;
                }
                if (e.remain_m < 0) {
                    if (pending_eta_.valid && pending_eta_.eta_text == e.eta_text && pending_eta_.remain_m >= 0)
                        e.remain_m = pending_eta_.remain_m;
                    else if (snap_.eta.valid && snap_.eta.eta_text == e.eta_text)
                        e.remain_m = snap_.eta.remain_m;
                }
                snap_.eta = e;
            }
        } else if (!route_confirmed_ || (!snap_.card_visible && !snap_.geo.found && !snap_.map_arrow.found)) {
            /* Keep last ETA while CarPlay is merely backgrounded during an active cluster route */
            if (!route_confirmed_ || (miss_card_streak_ >= 8 && !snap_.geo.seed_covered)) snap_.eta = EtaCardReading();
        }
    }

    snap_.route = route_confirmed_ && (snap_.card.valid || snap_.eta.valid || snap_.geo.found || snap_.geo.seed_covered || snap_.map_arrow.found);
    snap_.capture_state = grab_.state();
    snap_.capture_frames = capture_frames_;
    snap_.capture_age_ms = last_grab_ms_ >= 0 ? std::max<int64_t>(0, now_ms - last_grab_ms_) : -1;
}

static std::string json_str(const std::string &s)
{
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back((char)c); }
        else if (c == '\n') out += "\\n";
        else if (c >= 0x20) out.push_back((char)c);
    }
    out.push_back('"');
    return out;
}

std::string serialize_waze_nav_json(const WazeNavSnapshot &s)
{
    std::ostringstream os;
    os << "{\"v\":1"
       << ",\"ts_ms\":" << s.ts_ms
       << ",\"live\":" << (s.live ? "true" : "false")
       << ",\"someip_guided\":" << (s.someip_guided ? "true" : "false")
       << ",\"route\":" << (s.route ? "true" : "false")
       << ",\"card_visible\":" << (s.card_visible ? "true" : "false")
       << ",\"capture_state\":" << s.capture_state
       << ",\"capture_frames\":" << s.capture_frames
       << ",\"capture_age_ms\":" << s.capture_age_ms
       << ",\"source\":" << json_str(s.source)
       << ",\"maneuver\":" << json_str(s.card.valid ? s.card.maneuver : s.map_arrow.maneuver)
       << ",\"exit\":" << s.card.roundabout_exit
       << ",\"distance\":" << json_str(s.card.distance)
       << ",\"dist_m\":" << s.card.dist_m
       << ",\"road\":" << json_str(s.card.road)
       << ",\"shield\":" << json_str(s.card.shield);
    if (s.eta.valid) {
        os << ",\"eta_text\":" << json_str(s.eta.eta_text)
           << ",\"eta_hour\":" << s.eta.eta_hour
           << ",\"eta_min\":" << s.eta.eta_min
           << ",\"remain_sec\":" << s.eta.remain_sec
           << ",\"remain_m\":" << s.eta.remain_m;
    } else {
        os << ",\"eta_text\":\"\", \"eta_hour\":-1, \"eta_min\":-1, \"remain_sec\":-1, \"remain_m\":-1";
    }
    os << ",\"map_arrow\":" << json_str(s.map_arrow.found ? s.map_arrow.maneuver : "")
       << ",\"geo\":{\"found\":" << (s.geo.found ? "true" : "false")
       << ",\"seed_covered\":" << (s.geo.seed_covered ? "true" : "false")
       << ",\"passed\":" << (s.geo.passed ? "true" : "false")
       << ",\"side\":" << json_str(s.geo.bend_side)
       << ",\"angle\":" << (int)std::lround(s.geo.bend_angle)
       << ",\"dist_px\":" << s.geo.dist_px
       << ",\"conf\":" << (int)std::lround(s.geo.conf * 100)
       << "}}";
    return os.str();
}

std::string WazeNavExtractor::status_json(int64_t now_ms) const
{
    WazeNavSnapshot cur = snap_;
    if (cur.ts_ms <= 0) cur.ts_ms = now_ms;
    return serialize_waze_nav_json(cur);
}

}  // namespace woc
