'use strict';
/**
 * waze_nav.js - Waze navigation state reader, background hold, and vehicle-speed
 * distance/ETA reckoning modeled after JustAnotherPU/waze-hud (`hudguide.js`).
 *
 * Reads `/run/waze-on-cluster/waze_nav.json` emitted by `waze-on-cluster`
 * (`waze_nav_vision.cpp`). Only used when SOME/IP guidance (Apple Maps, Google Maps,
 * BMW Native) is NOT active and the user has enabled Waze Turn Cards / ETA Pill.
 *
 * Strict Node 8.16.2 (ES2017): no optional chaining (?.) or nullish coalescing (??).
 */

const fs = require('fs');
const path = require('path');

const DEFAULT_WAZE_NAV_PATH = '/run/waze-on-cluster/waze_nav.json';
const POLL_INTERVAL_MS = 200;
const CARD_HOLD_MS = 3000;
const RECKON_MAX_MS = 600000;
const STALE_FILE_MS = 12000;

function resolveDefaultNavPath(wazeStatusPath) {
    if (process.env.WAZE_NAV_PATH) return process.env.WAZE_NAV_PATH;
    if (wazeStatusPath && typeof wazeStatusPath === 'string') {
        const dir = path.dirname(wazeStatusPath);
        return path.join(dir, 'waze_nav.json');
    }
    return DEFAULT_WAZE_NAV_PATH;
}

function clamp(v, lo, hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

function parseDistUnitKind(distStr) {
    const s = String(distStr || '').toLowerCase();
    if (/\bmi\b/.test(s)) return 'mi';
    if (/\bft\b/.test(s)) return 'ft';
    if (/\byd\b/.test(s)) return 'yd';
    if (/\bkm\b/.test(s)) return 'km';
    return 'm';
}

function formatDistFromMeters(meters, unitHint) {
    if (typeof meters !== 'number' || !isFinite(meters) || meters < 0) {
        return { dist: '', unit: '' };
    }
    if (unitHint === 'ft' || unitHint === 'mi') {
        const feet = meters / 0.3048;
        if (feet >= 1000) {
            const miles = meters / 1609.344;
            const rounded = miles >= 10 ? String(Math.round(miles)) : String(Math.round(miles * 10) / 10);
            return { dist: rounded, unit: 'mi' };
        }
        const roundedFt = feet >= 200 ? Math.round(feet / 50) * 50 : Math.max(0, Math.round(feet / 10) * 10);
        return { dist: String(roundedFt), unit: 'ft' };
    }
    if (meters >= 1000) {
        const km = meters / 1000;
        const rounded = km >= 10 ? String(Math.round(km)) : String(Math.round(km * 10) / 10);
        return { dist: rounded, unit: 'km' };
    }
    const step = meters >= 200 ? 50 : 10;
    const mVal = Math.max(0, Math.round(meters / step) * step);
    return { dist: String(mVal), unit: 'm' };
}

function splitDistString(str) {
    const m = /^\s*([0-9]+(?:[.,][0-9]+)?)\s*(km|m|mi|ft|yd)\s*$/i.exec(String(str || ''));
    if (!m) return { dist: '', unit: '' };
    return { dist: m[1].replace(',', '.'), unit: m[2].toLowerCase() };
}

function mapWazeManeuver(maneuver, exitNum) {
    const k = String(maneuver || '').toLowerCase().trim();
    if (!k) return null;

    if (k === 'straight') return { kind: 'turn', dir: 'STRAIGHT_ON', geom: null };
    if (k === 'slight_left') return { kind: 'turn', dir: 'SLIGHT_LEFT', geom: null };
    if (k === 'left') return { kind: 'turn', dir: 'LEFT', geom: null };
    if (k === 'sharp_left') return { kind: 'turn', dir: 'HARD_LEFT', geom: null };
    if (k === 'slight_right') return { kind: 'turn', dir: 'SLIGHT_RIGHT', geom: null };
    if (k === 'right') return { kind: 'turn', dir: 'RIGHT', geom: null };
    if (k === 'sharp_right') return { kind: 'turn', dir: 'HARD_RIGHT', geom: null };
    if (k === 'uturn_left' || k === 'uturn') return { kind: 'turn', dir: 'UTURN_LEFT', geom: null };
    if (k === 'uturn_right') return { kind: 'turn', dir: 'UTURN_RIGHT', geom: null };
    if (k === 'keep_left') return { kind: 'branch', dir: 'SLIGHT_LEFT', geom: 'TWO_WAY_FORK_TAKE_LEFT' };
    if (k === 'keep_right') return { kind: 'branch', dir: 'SLIGHT_RIGHT', geom: 'TWO_WAY_FORK_TAKE_RIGHT' };
    if (k === 'exit_left') return { kind: 'branch', dir: 'SLIGHT_LEFT', geom: 'EXIT_LEFT_TAKE_LEFT' };
    if (k === 'exit_right') return { kind: 'branch', dir: 'SLIGHT_RIGHT', geom: 'EXIT_RIGHT_TAKE_RIGHT' };
    if (k === 'merge') return { kind: 'turn', dir: 'SLIGHT_LEFT', geom: null };
    if (k === 'arrive') return { kind: 'destination', dir: 'STRAIGHT_ON', flag: true, geom: null };

    const rb = /^roundabout(?:_(\d+))?$/.exec(k);
    if (rb) {
        const ex = clamp(Number(exitNum || (rb[1] ? rb[1] : 2)) || 2, 1, 9);
        const angleMap = [0, 90, 0, -90, 180, -135, -45, 45, 135, 180];
        return {
            kind: 'roundabout',
            dir: 'ROUNDABOUT',
            geom: null,
            exit: ex,
            exitAngle: angleMap[ex] !== undefined ? angleMap[ex] : 0,
            side: 'right',
        };
    }
    return null;
}

function sideOfManeuver(maneuver) {
    const k = String(maneuver || '').toLowerCase();
    if (k.indexOf('left') !== -1) return 'left';
    if (k.indexOf('right') !== -1) return 'right';
    return '';
}

function buildShieldList(shieldStr, roadStr) {
    const out = [];
    const s = String(shieldStr || '').trim();
    if (s) {
        if (/^E\d+/i.test(s)) out.push({ kind: 'eu_green', num: s.toUpperCase() });
        else if (/^I-?\d+/i.test(s)) out.push({ kind: 'interstate', num: s.replace(/^I-?/i, '').toUpperCase() });
        else out.push({ kind: 'eu_blue', num: s.toUpperCase() });
    }
    const r = String(roadStr || '');
    if (!out.length && r) {
        const mEu = /\b([AS])\s*-?\s*(\d{1,3}[a-z]?)\b/i.exec(r);
        const mE = /\bE\s*-?\s*(\d{1,3})\b/i.exec(r);
        if (mE) out.push({ kind: 'eu_green', num: 'E' + mE[1] });
        else if (mEu) out.push({ kind: 'eu_blue', num: mEu[1].toUpperCase() + mEu[2].toUpperCase() });
    }
    return out;
}

class WazeNavTracker {
    constructor(opts) {
        const o = opts || {};
        this.wazeNavPath = o.wazeNavPath || resolveDefaultNavPath(o.wazeStatusPath);
        this.pollIntervalMs = typeof o.pollIntervalMs === 'number' ? o.pollIntervalMs : POLL_INTERVAL_MS;
        this.lastPollM = -1;
        this.lastReadAtM = -1;
        this.raw = null;
        this.cardHold = null;
        this.reckon = null;
        this.lastEta = null;
        this._lastRawEtaSig = '';
        this.readState = 'not_read';
        this.readError = '';
        this.lastDiagnosticLogM = -1;
    }

    reset(preserveRaw) {
        this.cardHold = null;
        this.reckon = null;
        this.lastEta = null;
        this._lastRawEtaSig = '';
        if (!preserveRaw) this.raw = null;
    }

    feedRaw(obj, mNow) {
        this.raw = (obj && typeof obj === 'object') ? obj : null;
        this.lastReadAtM = typeof mNow === 'number' ? mNow : Date.now();
        this.lastPollM = this.lastReadAtM;
        this.readState = this.raw ? 'injected' : 'invalid_injected_data';
        this.readError = '';
    }

    _pollFile(mNow) {
        if (this.lastPollM >= 0 && mNow - this.lastPollM < this.pollIntervalMs) return;
        this.lastPollM = mNow;
        try {
            if (!fs.existsSync(this.wazeNavPath)) {
                this.raw = null;
                this.readState = 'missing';
                this.readError = '';
                return;
            }
            const txt = fs.readFileSync(this.wazeNavPath, 'utf8');
            if (!txt || !txt.trim()) {
                this.raw = null;
                this.readState = 'empty';
                this.readError = '';
                return;
            }
            const parsed = JSON.parse(txt);
            if (parsed && typeof parsed === 'object') {
                this.raw = parsed;
                this.lastReadAtM = mNow;
                this.readState = 'ok';
                this.readError = '';
            } else {
                this.raw = null;
                this.readState = 'invalid_json_shape';
                this.readError = '';
            }
        } catch (e) {
            // Atomic file replacement can briefly make a read fail; surface it to diagnostics.
            this.readState = e && e.code === 'ENOENT' ? 'missing' : 'read_error';
            this.readError = e && (e.code || e.message) ? String(e.code || e.message) : 'unknown';
        }
    }

    diagnostics(mNow) {
        const m = typeof mNow === 'number' ? mNow : Date.now();
        const raw = this.raw;
        const ageMs = this.lastReadAtM >= 0 ? Math.max(0, m - this.lastReadAtM) : null;
        let reason = 'ready';
        if (this.readState !== 'ok' && this.readState !== 'injected') reason = this.readState;
        else if (!raw) reason = 'no_data';
        else if (raw.live === false) reason = 'extractor_not_live';
        else if (raw.someip_guided === true) reason = 'extractor_blocked_by_someip';
        else if (ageMs !== null && ageMs > STALE_FILE_MS) reason = 'stale_file';
        const captureState = raw && typeof raw.capture_state === 'number' ? raw.capture_state : null;
        const captureNames = ['stopped', 'waiting', 'grabber_missing', 'fifo_create_failed', 'spawn_failed', 'fifo_open_timeout', 'streaming', 'frame_read_failed'];
        return {
            path: this.wazeNavPath,
            readState: this.readState,
            readError: this.readError,
            reason,
            ageMs,
            live: raw ? raw.live !== false : null,
            someipGuided: raw ? raw.someip_guided === true : null,
            route: raw ? Boolean(raw.route) : null,
            cardVisible: raw ? Boolean(raw.card_visible) : null,
            source: raw ? String(raw.source || '') : '',
            captureState,
            captureStatus: captureState !== null ? (captureNames[captureState] || 'unknown') : 'unreported',
            captureFrames: raw && typeof raw.capture_frames === 'number' ? raw.capture_frames : null,
            captureAgeMs: raw && typeof raw.capture_age_ms === 'number' ? raw.capture_age_ms : null,
            maneuverRecognized: raw ? Boolean(raw.maneuver) : false,
            maneuver: raw ? String(raw.maneuver || '') : '',
            etaText: raw ? String(raw.eta_text || '') : '',
            etaRecognized: raw ? Boolean(raw.eta_text || (typeof raw.remain_sec === 'number' && raw.remain_sec >= 0) || (typeof raw.remain_m === 'number' && raw.remain_m >= 0)) : false,
            mapArrowRecognized: raw ? Boolean(raw.map_arrow) : false,
            geoRecognized: raw ? Boolean(raw.geo && (raw.geo.found || raw.geo.seed_covered)) : false,
        };
    }

    /**
     * Step Waze navigation & speed reckoning, returning canonical NavTracker-compatible
     * `{ routeActive, guide, show, turnDistMeters, eta, raw, summary }` or null when inactive.
     */
    snapshot(now, mNow, speedKmh, enabled) {
        if (enabled === false) {
            this.reset();
            return null;
        }
        const m = typeof mNow === 'number' ? mNow : Date.now();
        this._pollFile(m);

        const raw = this.raw;
        if (!raw || raw.live === false || raw.someip_guided === true) {
            this.reset();
            return null;
        }
        if (this.lastReadAtM >= 0 && m - this.lastReadAtM > STALE_FILE_MS) {
            this.reset();
            return null;
        }

        const cardMan = raw.card_visible ? String(raw.maneuver || '') : '';
        const cardDistM = (raw.card_visible && typeof raw.dist_m === 'number' && isFinite(raw.dist_m) && raw.dist_m >= 0)
            ? raw.dist_m
            : null;
        const unitHint = parseDistUnitKind(raw.distance);

        // Update ETA state whenever card gives fresh ETA info, or decay smoothly while active in background
        const hasFreshEta = Boolean(
            (raw.eta_text && /^\d{1,2}:\d{2}$/.test(raw.eta_text)) ||
            (typeof raw.remain_m === 'number' && raw.remain_m >= 0) ||
            (typeof raw.remain_sec === 'number' && raw.remain_sec >= 0)
        );
        const rawEtaSig = hasFreshEta
            ? [(raw.eta_text || ''), (typeof raw.remain_sec === 'number' ? raw.remain_sec : -1), (typeof raw.remain_m === 'number' ? raw.remain_m : -1)].join('|')
            : '';
        if (hasFreshEta && (raw.card_visible || !this.lastEta || rawEtaSig !== this._lastRawEtaSig)) {
            this._lastRawEtaSig = rawEtaSig;
            const hr = (typeof raw.eta_hour === 'number' && raw.eta_hour >= 0) ? raw.eta_hour : null;
            const mn = (typeof raw.eta_min === 'number' && raw.eta_min >= 0) ? raw.eta_min : null;
            this.lastEta = {
                hour: hr,
                min: mn,
                text: raw.eta_text || '',
                remainSec: (typeof raw.remain_sec === 'number' && raw.remain_sec >= 0) ? raw.remain_sec : null,
                remainMeters: (typeof raw.remain_m === 'number' && raw.remain_m >= 0) ? raw.remain_m : null,
                lastStepM: m,
                seenFromCard: true,
                src: 'waze',
            };
        } else if (this.lastEta) {
            if (!raw.route && (!this.reckon || !this.reckon.active)) {
                this.lastEta = null;
            } else {
                const dt = clamp((m - this.lastEta.lastStepM) / 1000, 0, 5);
                this.lastEta.lastStepM = m;
                const spd = (typeof speedKmh === 'number' && isFinite(speedKmh) && speedKmh > 0.5) ? (speedKmh / 3.6) : 0;
                if (typeof this.lastEta.remainMeters === 'number') {
                    this.lastEta.remainMeters = Math.max(0, Math.round(this.lastEta.remainMeters - spd * dt));
                }
                if (typeof this.lastEta.remainSec === 'number' && spd > 0.5) {
                    this.lastEta.remainSec = Math.max(0, Math.round(this.lastEta.remainSec - dt));
                }
            }
        }

        let activeMan = '';
        let activeExit = Number(raw.exit) || 0;
        let activeDistM = null;
        let activeDistStr = '';
        let activeUnitStr = '';
        let activeRoad = '';
        let activeShield = '';
        let mode = '';

        if (cardMan) {
            // 1. Live CarPlay Waze card on center screen
            activeMan = cardMan;
            activeRoad = String(raw.road || '');
            activeShield = String(raw.shield || '');
            activeDistM = cardDistM;
            const split = splitDistString(raw.distance);
            activeDistStr = split.dist;
            activeUnitStr = split.unit;
            mode = 'card';

            this.cardHold = {
                maneuver: cardMan,
                exit: activeExit,
                road: activeRoad,
                shield: activeShield,
                distM: cardDistM,
                dist: activeDistStr,
                unit: activeUnitStr,
                untilM: m + CARD_HOLD_MS,
            };

            if (cardDistM !== null) {
                this.reckon = {
                    active: true,
                    maneuver: cardMan,
                    exit: activeExit,
                    road: activeRoad,
                    shield: activeShield,
                    unitHint,
                    distM: cardDistM,
                    sinceM: m,
                    lastStepM: m,
                    geoPassStreak: 0,
                    noRouteStreak: 0,
                    arrowFlipStreak: 0,
                };
            }
        } else if (this.cardHold && m <= this.cardHold.untilM && (!this.reckon || !this.reckon.active)) {
            // 2. Brief <3s interruption while CarPlay is foregrounded
            activeMan = this.cardHold.maneuver;
            activeExit = this.cardHold.exit;
            activeRoad = this.cardHold.road;
            activeShield = this.cardHold.shield;
            activeDistM = this.cardHold.distM;
            activeDistStr = this.cardHold.dist;
            activeUnitStr = this.cardHold.unit;
            mode = 'hold';
        } else if (this.reckon && this.reckon.active) {
            // 3. CarPlay is in background (Cockpit+ / BMW Home / Media open): speed-reckon distance & hold turn
            const rk = this.reckon;
            const dt = clamp((m - rk.lastStepM) / 1000, 0, 5);
            rk.lastStepM = m;
            const vMs = (typeof speedKmh === 'number' && isFinite(speedKmh) && speedKmh > 0.5) ? (speedKmh / 3.6) : 0;
            rk.distM -= vMs * dt;

            if (raw.geo && raw.geo.passed) rk.geoPassStreak++;
            else rk.geoPassStreak = 0;

            if (!raw.route) rk.noRouteStreak++;
            else rk.noRouteStreak = 0;

            const rkSide = sideOfManeuver(rk.maneuver);
            const maSide = sideOfManeuver(raw.map_arrow);
            if (rkSide && maSide && rkSide !== maSide) rk.arrowFlipStreak++;
            else rk.arrowFlipStreak = 0;

            const overLimit = (typeof speedKmh === 'number' && isFinite(speedKmh) && speedKmh >= 30) ? -150 : -20;
            const geoEnded = rk.geoPassStreak >= 2 && (m - rk.sinceM) >= 1000;
            const noRouteEnded = rk.noRouteStreak >= 2;
            const flipEnded = rk.arrowFlipStreak >= 2;
            const overEnded = rk.distM < overLimit;
            const timeEnded = (m - rk.sinceM) > RECKON_MAX_MS;

            if (geoEnded || noRouteEnded || flipEnded || overEnded || timeEnded) {
                rk.active = false;
                if (noRouteEnded) this.lastEta = null;
            } else {
                activeMan = rk.maneuver;
                activeExit = rk.exit;
                activeRoad = rk.road;
                activeShield = rk.shield;
                activeDistM = Math.max(0, Math.round(rk.distM));
                const fd = formatDistFromMeters(activeDistM, rk.unitHint);
                activeDistStr = fd.dist;
                activeUnitStr = fd.unit;
                mode = 'reckon';
            }
        }

        // 4. Fallback after reckon ends while CarPlay stays backgrounded: use cluster map white arrow or cyan route bend
        if (!activeMan && raw.route) {
            if (raw.map_arrow) {
                activeMan = String(raw.map_arrow);
                activeDistM = 160; // junction arrow appears on Waze cluster map close to the turn
                mode = 'map_arrow';
            } else if (raw.geo && raw.geo.found && raw.geo.side && typeof raw.geo.angle === 'number' && raw.geo.angle >= 22) {
                const ang = raw.geo.angle;
                const s = raw.geo.side === 'left' ? 'left' : 'right';
                activeMan = ang >= 48 ? s : ('slight_' + s);
                activeDistM = raw.geo.dist_px > 0 && raw.geo.dist_px <= 190 ? Math.round(raw.geo.dist_px) : null;
                mode = 'geo';
            }
        }

        const routeActive = Boolean(raw.route || activeMan || this.lastEta);
        if (!routeActive) return null;

        let show = null;
        if (activeMan) {
            const shape = mapWazeManeuver(activeMan, activeExit);
            if (shape) {
                if (!activeDistStr && activeDistM !== null && mode !== 'map_arrow' && mode !== 'geo') {
                    const fd = formatDistFromMeters(activeDistM, unitHint);
                    activeDistStr = fd.dist;
                    activeUnitStr = fd.unit;
                }
                show = {
                    kind: shape.kind,
                    dir: shape.dir,
                    geom: shape.geom || null,
                    exit: shape.exit || 0,
                    exitAngle: shape.exitAngle || 0,
                    side: shape.side || '',
                    flag: shape.flag || false,
                    stop: false,
                    dist: activeDistStr,
                    unit: activeUnitStr,
                    uk: unitHint === 'mi' || unitHint === 'ft' || unitHint === 'yd',
                    road: activeRoad,
                    exitBadge: null,
                    shields: buildShieldList(activeShield, activeRoad),
                    lanes: null,
                    then: null,
                    unreliable: mode === 'geo',
                    dtd: activeDistM,
                    src: 'waze',
                };
            }
        }

        const eta = this.lastEta ? {
            hour: this.lastEta.hour,
            min: this.lastEta.min,
            text: this.lastEta.text,
            remainSec: this.lastEta.remainSec,
            remainMeters: this.lastEta.remainMeters,
            src: 'waze',
        } : null;

        return {
            routeActive: true,
            guide: 'WAZE',
            show,
            turnDistMeters: activeDistM,
            eta,
            wazeNav: {
                active: true,
                mode: mode || (eta ? 'eta_only' : 'route'),
                cardVisible: Boolean(raw.card_visible),
                maneuver: activeMan,
                road: activeRoad,
                geoSide: (raw.geo && raw.geo.side) || '',
                geoPassed: Boolean(raw.geo && raw.geo.passed),
                mapArrow: raw.map_arrow || '',
            },
        };
    }
}

module.exports = {
    WazeNavTracker,
    mapWazeManeuver,
    formatDistFromMeters,
    DEFAULT_WAZE_NAV_PATH,
};
