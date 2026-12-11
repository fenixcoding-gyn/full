'use strict';
/**
 * bench/gen_waze_fixtures.js - Generates:
 *  1. Standalone C++ font table bench/waze_shim/card_font_bench.cpp from apps/id7_cockpit_plus/latin_auto.pack
 *  2. Pre-loaded 1920x720 CarPlay Waze + Google Maps control PNG screenshot database in bench/waze_fixtures/
 */

const fs = require('fs');
const path = require('path');
const zlib = require('zlib');

const ROOT = path.resolve(__dirname, '..');
const KIT_DIR = path.join(ROOT, 'vendor', 'cauliflowermossgrape-idrive7-apps', 'kit', 'runtime');
const { Canvas } = require(path.join(KIT_DIR, 'canvas'));
const bmwFont = require(path.join(ROOT, 'apps', 'id7_cockpit_plus', 'bmw_font'));

const SHIM_DIR = path.join(__dirname, 'waze_shim');
const FIX_DIR = path.join(__dirname, 'waze_fixtures');

function loadLatinTtf() {
    const raw = fs.readFileSync(path.join(ROOT, 'apps', 'id7_cockpit_plus', 'latin_auto.pack'));
    if (raw.toString('ascii', 0, 5) !== 'LAUT1') {
        throw new Error('Invalid latin_auto.pack header');
    }
    return bmwFont.parseTtf(zlib.inflateSync(raw.slice(12)));
}

function buildCardFontCpp(ttf) {
    const fonts = [
        { name: 'Distance', fn: 'card_font_distance', px: 34, emb: 0.011 },
        { name: 'Road', fn: 'card_font_road', px: 22, emb: 0.002 },
    ];
    const lines = [
        '// Auto-generated from apps/id7_cockpit_plus/latin_auto.pack by bench/gen_waze_fixtures.js',
        '#include "card_font.h"',
        '',
        'namespace woc {',
        '',
    ];

    for (const f of fonts) {
        const scale = f.px / ttf.unitsPerEm;
        const ascent = Math.round(ttf.ascent * scale);
        const descent = Math.round(-ttf.descent * scale);
        const glyphs = [];
        const bits = [];

        for (let cp = 0x20; cp <= 0x7e; cp++) {
            const rg = bmwFont.rasterizeGlyph(ttf, cp, f.px, f.emb, 0, 1);
            let w = Math.min(255, rg.w | 0);
            let h = Math.min(255, rg.h | 0);
            let ox = Math.max(-127, Math.min(127, Math.round(rg.ox || 0)));
            let oy = Math.max(-127, Math.min(127, Math.round(rg.oy || 0)));
            const off = bits.length;

            if (w > 0 && h > 0 && rg.bmp) {
                let x0 = w, y0 = h, x1 = -1, y1 = -1;
                for (let py = 0; py < h; py++) {
                    for (let px = 0; px < w; px++) {
                        if (rg.bmp[py * w + px] >= 18) {
                            if (px < x0) x0 = px;
                            if (py < y0) y0 = py;
                            if (px > x1) x1 = px;
                            if (py > y1) y1 = py;
                        }
                    }
                }
                if (x1 >= x0 && y1 >= y0) {
                    const cw = x1 - x0 + 1;
                    const ch = y1 - y0 + 1;
                    const total = cw * ch;
                    for (let i = 0; i < total; i += 2) {
                        const p0 = i;
                        const rx0 = x0 + (p0 % cw), ry0 = y0 + Math.floor(p0 / cw);
                        const hi = Math.min(15, Math.round(rg.bmp[ry0 * w + rx0] / 17));
                        let lo = 0;
                        if (i + 1 < total) {
                            const p1 = i + 1;
                            const rx1 = x0 + (p1 % cw), ry1 = y0 + Math.floor(p1 / cw);
                            lo = Math.min(15, Math.round(rg.bmp[ry1 * w + rx1] / 17));
                        }
                        bits.push(((hi & 0x0f) << 4) | (lo & 0x0f));
                    }
                    ox = Math.max(-127, Math.min(127, ox + x0));
                    oy = Math.max(-127, Math.min(127, oy + y0));
                    w = cw;
                    h = ch;
                } else {
                    w = 0;
                    h = 0;
                }
            }
            const adv = (cp === 49 && w > 0) ? (w + (f.px > 28 ? 3 : 2)) : (rg.adv || 0);
            const adv16 = Math.round(adv * 16);
            glyphs.push({ cp, adv16, x: ox, y: oy, w, h, off });
        }

        lines.push('static const CardGlyph k' + f.name + 'Glyphs[] = {');
        for (const g of glyphs) {
            lines.push('    {' + g.cp + ', ' + g.adv16 + ', ' + g.x + ', ' + g.y + ', ' + g.w + ', ' + g.h + ', ' + g.off + '},');
        }
        lines.push('};');
        lines.push('static const uint8_t k' + f.name + 'Bits[] = {');
        for (let i = 0; i < bits.length; i += 16) {
            const chunk = bits.slice(i, i + 16).map((b) => '0x' + b.toString(16).padStart(2, '0'));
            lines.push('    ' + chunk.join(', ') + ',');
        }
        lines.push('};');
        lines.push('static const CardFont k' + f.name + 'Font = {');
        lines.push('    ' + f.px + ', ' + ascent + ', ' + descent + ', k' + f.name + 'Glyphs, sizeof(k' + f.name + 'Glyphs) / sizeof(k' + f.name + 'Glyphs[0]), k' + f.name + 'Bits');
        lines.push('};');
        lines.push('const CardFont &' + f.fn + '() { return k' + f.name + 'Font; }');
        lines.push('');
    }

    lines.push('const CardGlyph *card_glyph(const CardFont &f, uint32_t cp)');
    lines.push('{');
    lines.push('    size_t lo = 0, hi = f.count;');
    lines.push('    while (lo < hi) {');
    lines.push('        const size_t mid = (lo + hi) / 2;');
    lines.push('        if (f.glyphs[mid].cp < cp) lo = mid + 1;');
    lines.push('        else hi = mid;');
    lines.push('    }');
    lines.push('    return lo < f.count && f.glyphs[lo].cp == cp ? &f.glyphs[lo] : nullptr;');
    lines.push('}');
    lines.push('');
    lines.push('uint8_t card_glyph_px(const CardFont &f, const CardGlyph &g, int x, int y)');
    lines.push('{');
    lines.push('    if (x < 0 || y < 0 || x >= g.w || y >= g.h) return 0;');
    lines.push('    const size_t i = (size_t)y * g.w + x;');
    lines.push('    const uint8_t b = f.bits[g.off + i / 2];');
    lines.push('    const uint8_t v = (i % 2) ? (b & 0x0f) : (b >> 4);');
    lines.push('    return (uint8_t)(v * 17);');
    lines.push('}');
    lines.push('');
    lines.push('}  // namespace woc');
    lines.push('');

    fs.mkdirSync(SHIM_DIR, { recursive: true });
    fs.writeFileSync(path.join(SHIM_DIR, 'card_font_bench.cpp'), lines.join('\n'));
}

function drawTtfText(cv, ttf, text, x0, baselineY, pxSize, color, embolden, align) {
    const str = String(text);
    const glyphs = [];
    let totalW = 0;
    for (let i = 0; i < str.length; i++) {
        const cp = str.charCodeAt(i);
        const rg = bmwFont.rasterizeGlyph(ttf, cp, pxSize, embolden || 0, 0, 1);
        glyphs.push({ cp, rg });
        totalW += (cp === 49 ? rg.adv * 0.72 : rg.adv);
    }
    let penX = align === 'center' ? x0 - totalW / 2 : (align === 'right' ? x0 - totalW : x0);
    const rgb = [
        parseInt(color.slice(1, 3), 16),
        parseInt(color.slice(3, 5), 16),
        parseInt(color.slice(5, 7), 16),
    ];
    for (let gi = 0; gi < glyphs.length; gi++) {
        const { cp, rg } = glyphs[gi];
        if (rg.bmp && rg.w > 0 && rg.h > 0) {
            const dx0 = Math.round(penX + rg.ox);
            const dy0 = Math.round(baselineY + rg.oy);
            for (let py = 0; py < rg.h; py++) {
                const ty = dy0 + py;
                if (ty < 0 || ty >= cv.h) continue;
                for (let px = 0; px < rg.w; px++) {
                    const tx = dx0 + px;
                    if (tx < 0 || tx >= cv.w) continue;
                    const a = rg.bmp[py * rg.w + px] / 255;
                    if (a <= 0.01) continue;
                    const idx = (ty * cv.w + tx) * 4;
                    cv.d[idx] = Math.round(cv.d[idx] * (1 - a) + rgb[0] * a);
                    cv.d[idx + 1] = Math.round(cv.d[idx + 1] * (1 - a) + rgb[1] * a);
                    cv.d[idx + 2] = Math.round(cv.d[idx + 2] * (1 - a) + rgb[2] * a);
                    cv.d[idx + 3] = 255;
                }
            }
        }
        penX += (cp === 49 ? rg.adv * 0.72 : rg.adv);
    }
    return totalW;
}

function drawWazeIcon(cv, maneuver, x0, y0, night, isGmaps) {
    const fg = (night || isGmaps) ? '#f6f7fa' : '#14161a';
    const dim = night ? '#585860' : '#9698a0';
    const cx = x0 + 52;
    const cy = y0 + 50;

    if (maneuver === 'left') {
        cv.line(cx + 18, y0 + 88, cx + 18, y0 + 34, 11, fg);
        cv.line(cx + 18, y0 + 34, x0 + 28, y0 + 34, 11, fg);
        cv.triangle([[x0 + 8, y0 + 34], [x0 + 36, y0 + 14], [x0 + 36, y0 + 54]], fg);
    } else if (maneuver === 'right') {
        cv.line(cx - 18, y0 + 88, cx - 18, y0 + 34, 11, fg);
        cv.line(cx - 18, y0 + 34, x0 + 76, y0 + 34, 11, fg);
        cv.triangle([[x0 + 96, y0 + 34], [x0 + 68, y0 + 14], [x0 + 68, y0 + 54]], fg);
    } else if (maneuver === 'keep_right') {
        cv.line(cx - 18, y0 + 94, cx - 18, y0 + 74, 9, fg);
        cv.line(cx - 18, y0 + 74, cx - 18, y0 + 14, 8, dim);
        cv.triangle([[cx - 18, y0 + 2], [cx - 28, y0 + 18], [cx - 8, y0 + 18]], dim);
        cv.line(cx - 18, y0 + 76, cx + 28, y0 + 30, 9, fg);
        cv.triangle([[cx + 42, y0 + 16], [cx + 16, y0 + 22], [cx + 34, y0 + 40]], fg);
    } else if (maneuver === 'roundabout_3') {
        const rcx = cx + 8;
        const rcy = cy - 4;
        cv.arc(rcx, rcy, 13, 20, 0, 360, '#6a6a72');
        cv.arc(rcx, rcy, 13, 20, -90, 180, fg, { round: true });
        cv.line(rcx, rcy + 16, rcx, y0 + 92, 9, fg);
        cv.line(rcx - 16, rcy, x0 + 6, rcy, 9, fg);
        cv.triangle([[x0 - 8, rcy], [x0 + 14, rcy - 14], [x0 + 14, rcy + 14]], fg);
    } else if (maneuver === 'uturn_left') {
        cv.line(cx + 22, y0 + 90, cx + 22, y0 + 40, 10, fg);
        cv.arc(cx, y0 + 40, 17, 27, -90, 90, fg, { round: true });
        cv.line(cx - 22, y0 + 40, cx - 22, y0 + 68, 10, fg);
        cv.triangle([[cx - 22, y0 + 90], [cx - 40, y0 + 62], [cx - 4, y0 + 62]], fg);
    }
}

function renderCarPlayWazeScene(ttf, spec) {
    const W = 1920, H = 720;
    const cv = new Canvas(W, H);
    const night = spec.night !== false;
    const isGmaps = !!spec.isGmaps;

    // 1. Map background (authentic CarPlay map contrast so only the monochrome card matches banner bounds)
    cv.clear(night ? '#26344b' : '#d6d2c4');
    // Subtle city blocks / park patches
    const blockCol = night ? '#2e3e58' : '#cbc7b8';
    const parkCol = night ? '#1b3e33' : '#b8d4b0';
    const roadCol = night ? '#405270' : '#ece8dc';
    cv.fillRect(280, 120, 440, 260, blockCol);
    cv.fillRect(880, 80, 520, 320, parkCol);
    cv.fillRect(1420, 220, 420, 340, blockCol);

    // Background road network
    const roads = [
        [120, 340, 1900, 340, 18],
        [780, 10, 780, 710, 16],
        [1240, 10, 1040, 710, 16],
        [200, 540, 1880, 460, 14],
        [1350, 20, 1780, 680, 18],
    ];
    for (const r of roads) cv.line(r[0], r[1], r[2], r[3], r[4], roadCol);

    // Highlighted active navigation route corridor
    const routeOuter = isGmaps ? '#0f74d4' : '#5337cc';
    const routeInner = isGmaps ? '#39a0ff' : '#8d75ff';
    cv.line(1150, 710, 1150, 340, 28, routeOuter);
    cv.line(1150, 340, 1420, 140, 28, routeOuter);
    cv.line(1150, 710, 1150, 340, 18, routeInner);
    cv.line(1150, 340, 1420, 140, 18, routeInner);

    // Orange Waze car chevron puck
    cv.circle(1150, 525, 22, '#ffffff');
    cv.circle(1150, 525, 17, '#ff9f1c');
    cv.triangle([[1150, 509], [1139, 534], [1161, 534]], '#ffffff');

    // 2. Left CarPlay Dock (x: 0..112)
    cv.fillRect(0, 0, 112, H, '#111216');
    drawTtfText(cv, ttf, spec.etaText || '14:32', 56, 44, 21, '#f0f2f6', 0.008, 'center');
    // Cellular bars
    for (let i = 0; i < 4; i++) {
        cv.fillRect(36 + i * 10, 70 - i * 4, 6, 8 + i * 4, '#dfe4ec');
    }
    // Dock icons (Waze, Spotify, Home grid)
    cv.roundRect(22, 160, 68, 68, 18, isGmaps ? '#1b8a4b' : '#33ccff');
    cv.circle(56, 194, 18, '#ffffff');
    cv.circle(50, 190, 3, '#1a202c');
    cv.circle(62, 190, 3, '#1a202c');
    cv.roundRect(22, 260, 68, 68, 18, '#1db954');
    cv.circle(56, 294, 18, '#111216');
    cv.roundRect(22, 620, 68, 68, 18, '#262932');
    for (let gy = 0; gy < 2; gy++) {
        for (let gx = 0; gx < 2; gx++) {
            cv.roundRect(38 + gx * 20, 636 + gy * 20, 15, 15, 4, '#d8dde6');
        }
    }

    // 3. Top-Left Waze Turn Card (x: 132, y: 20, w: 468, h: 178)
    const cardBg = isGmaps ? '#0f5338' : (night ? '#141418' : '#f9fafb');
    const cardBorder = isGmaps ? '#17754f' : (night ? '#2c2e36' : '#d5dae2');
    const cardFg = (night || isGmaps) ? '#f7f8fa' : '#121418';
    const cardSub = (night || isGmaps) ? '#d6dae4' : '#3a404c';

    cv.roundRect(132, 20, 468, 178, 22, cardBg);
    cv.strokeRoundRect(132, 20, 468, 178, 22, 1.5, cardBorder);

    drawWazeIcon(cv, spec.maneuver, 148, 32, night, isGmaps);
    drawTtfText(cv, ttf, spec.distance, 260, 92, 48, cardFg, 0.014, 'left');

    let roadX = 152;
    if (spec.shield) {
        const shieldBg = night ? '#eef1f6' : '#1b263b';
        const shieldFg = night ? '#121418' : '#ffffff';
        const sw = Math.max(54, Math.round(spec.shield.length * 17 + 28));
        cv.fillRect(roadX, 134, sw, 32, shieldBg);
        drawTtfText(cv, ttf, spec.shield, roadX + sw / 2, 158, 22, shieldFg, 0.012, 'center');
        roadX += sw + 14;
    }
    drawTtfText(cv, ttf, spec.road, roadX, 160, 26, cardSub, 0.005, 'left');

    // 4. Bottom-Left ETA Pill (x: 132, y: 576, w: 420, h: 118)
    const etaBg = isGmaps ? '#188038' : (night ? '#191a20' : '#f7f8fb');
    const etaBorder = isGmaps ? '#22a349' : (night ? '#30323c' : '#d2d7e0');
    const etaFg = (night || isGmaps) ? '#f7f8fa' : '#121418';
    const etaSub = (night || isGmaps) ? '#cfd4df' : '#4a505e';

    cv.roundRect(132, 576, 420, 118, 22, etaBg);
    cv.strokeRoundRect(132, 576, 420, 118, 22, 1.5, etaBorder);
    drawTtfText(cv, ttf, spec.etaText, 162, 628, 32, etaFg, 0.012, 'left');
    // Middle dot drawn cleanly + duration + distance (Waze style)
    const w1 = drawTtfText(cv, ttf, spec.remainDur, 162, 668, 22, etaSub, 0.004, 'left');
    cv.circle(Math.round(162 + w1 + 13), 660, 2.5, etaSub);
    drawTtfText(cv, ttf, spec.remainDist, Math.round(162 + w1 + 26), 668, 22, etaSub, 0.004, 'left');

    return cv;
}

function main() {
    const ttf = loadLatinTtf();
    buildCardFontCpp(ttf);

    fs.mkdirSync(FIX_DIR, { recursive: true });
    const tmpCar = '/tmp/waze-hud/docs/media/carplay-car.png';
    const dstReal = path.join(FIX_DIR, 'real_carplay_80m.png');
    if (fs.existsSync(tmpCar) && !fs.existsSync(dstReal)) {
        fs.copyFileSync(tmpCar, dstReal);
    }

    const specs = [
        {
            id: 'waze_left_200m_night',
            title: 'Skręt w lewo za 200 m (Noc)',
            description: 'Klasyczna ciemna karta Waze CarPlay: skręt w lewo za 200 m w ul. Marszalkowska, ETA 14:32.',
            night: true,
            maneuver: 'left',
            distance: '200 m',
            road: 'ul. Marszalkowska',
            shield: '',
            etaText: '14:32',
            remainDur: '18 min',
            remainDist: '9.4 km',
            expected: { card_valid: true, maneuver: 'left', dist_m: 200, eta_text: '14:32' },
        },
        {
            id: 'waze_right_450m_a4_day',
            title: 'Skręt w prawo za 450 m · A4 (Dzień)',
            description: 'Tryb dzienny (biała karta): skręt w prawo za 450 m, tarcza autostradowa A4 Krakow.',
            night: false,
            maneuver: 'right',
            distance: '450 m',
            road: 'Krakow',
            shield: 'A4',
            etaText: '16:05',
            remainDur: '42 min',
            remainDist: '58 km',
            expected: { card_valid: true, maneuver: 'right', dist_m: 450, shield: 'A4', eta_text: '16:05' },
        },
        {
            id: 'waze_roundabout_3_120m',
            title: 'Rondo 3. zjazd za 120 m',
            description: 'Rondo (3. zjazd w lewo) za 120 m w Aleje Jerozolimskie, ETA 11:48.',
            night: true,
            maneuver: 'roundabout_3',
            distance: '120 m',
            road: 'Aleje Jerozolimskie',
            shield: '',
            etaText: '11:48',
            remainDur: '12 min',
            remainDist: '4.8 km',
            expected: { card_valid: true, maneuver: 'roundabout_3', exit: 3, dist_m: 120, eta_text: '11:48' },
        },
        {
            id: 'waze_keep_right_600m',
            title: 'Trzymaj się prawej za 600 m (Rozjazd)',
            description: 'Węzeł z drugą wyszarzoną odnogą na wprost — ekstraktor wykrywa keep_right.',
            night: true,
            maneuver: 'keep_right',
            distance: '600 m',
            road: 'S8 Warszawa',
            shield: '',
            etaText: '18:20',
            remainDur: '1 h 15 min',
            remainDist: '112 km',
            expected: { card_valid: true, maneuver: 'keep_right', dist_m: 600, eta_text: '18:20' },
        },
        {
            id: 'waze_uturn_150m',
            title: 'Zawracanie w lewo za 150 m',
            description: 'Zawracanie (uturn_left) za 150 m na ul. Pulawskiej, ETA 09:14.',
            night: true,
            maneuver: 'uturn_left',
            distance: '150 m',
            road: 'ul. Pulawska',
            shield: '',
            etaText: '09:14',
            remainDur: '7 min',
            remainDist: '2.1 km',
            expected: { card_valid: true, maneuver: 'uturn_left', dist_m: 150, eta_text: '09:14' },
        },
        {
            id: 'gmaps_green_control',
            title: 'Google Maps zielona karta (kontrola)',
            description: 'Kontrola negatywna: zielona karta Google Maps (#0f5338 / #188038) zostaje odrzucona przez ekstraktor Waze.',
            night: true,
            isGmaps: true,
            maneuver: 'left',
            distance: '200 m',
            road: 'ul. Pulawska',
            shield: '',
            etaText: '14:32',
            remainDur: '18 min',
            remainDist: '9.4 km',
            expected: { card_valid: false, eta_valid: false },
        },
    ];

    const index = [];
    if (fs.existsSync(dstReal)) {
        index.push({
            id: 'real_carplay_80m',
            file: 'real_carplay_80m.png',
            title: 'Prawdziwy zrzut CarPlay BMW MGU (80 m w lewo)',
            description: 'Autentyczny zrzut 1920x720 CarPlay Waze z repo waze-hud: skręt w lewo za 80 m, ETA 07:08 (39 min, 11 km).',
            expected: { card_valid: true, maneuver: 'left', dist_m: 80, eta_text: '07:08' },
        });
    }

    for (const spec of specs) {
        const cv = renderCarPlayWazeScene(ttf, spec);
        const fileName = spec.id + '.png';
        fs.writeFileSync(path.join(FIX_DIR, fileName), cv.png(2));
        index.push({
            id: spec.id,
            file: fileName,
            title: spec.title,
            description: spec.description,
            isGmapsControl: !!spec.isGmaps,
            expected: spec.expected,
        });
    }

    fs.writeFileSync(path.join(FIX_DIR, 'index.json'), JSON.stringify(index, null, 2));
    console.log('Generated bench/waze_shim/card_font_bench.cpp and ' + index.length + ' PNG fixtures in bench/waze_fixtures/');
}

if (require.main === module) {
    main();
}

module.exports = { main };
