'use strict';
/**
 * bench/waze_probe_host.js - Compiles and runs the real C++ Waze visual extractor
 * (native/waze_nav/src/waze_nav_vision.cpp via bench/waze_vision_probe.cpp) for
 * the simulator (bench/server.js) and automated tests.
 */

const fs = require('fs');
const path = require('path');
const zlib = require('zlib');
const { execFileSync, spawn } = require('child_process');

const BENCH_DIR = __dirname;
const ROOT_DIR = path.resolve(BENCH_DIR, '..');
const CACHE_DIR = path.join(BENCH_DIR, '.cache');
const BIN_PATH = path.join(CACHE_DIR, 'waze_vision_probe');
const FIXTURES_DIR = path.join(BENCH_DIR, 'waze_fixtures');

const SRC_FILES = [
    path.join(ROOT_DIR, 'native', 'waze_nav', 'src', 'waze_nav_vision.h'),
    path.join(ROOT_DIR, 'native', 'waze_nav', 'src', 'waze_nav_vision.cpp'),
    path.join(BENCH_DIR, 'waze_shim', 'card_font.h'),
    path.join(BENCH_DIR, 'waze_shim', 'log.h'),
    path.join(BENCH_DIR, 'waze_shim', 'card_font_bench.cpp'),
    path.join(BENCH_DIR, 'waze_vision_probe.cpp'),
];

function ensureBinary() {
    fs.mkdirSync(CACHE_DIR, { recursive: true });
    let binMtime = 0;
    try {
        binMtime = fs.statSync(BIN_PATH).mtimeMs;
    } catch (e) {
        binMtime = 0;
    }
    let newestSrc = 0;
    for (const f of SRC_FILES) {
        const st = fs.statSync(f);
        if (st.mtimeMs > newestSrc) newestSrc = st.mtimeMs;
    }
    if (!binMtime || newestSrc > binMtime) {
        const compiler = process.env.CXX || 'c++';
        execFileSync(compiler, [
            '-std=c++14',
            '-O2',
            '-Wall',
            '-Wextra',
            '-Werror',
            '-I' + path.join(ROOT_DIR, 'native', 'waze_nav', 'src'),
            '-I' + path.join(BENCH_DIR, 'waze_shim'),
            path.join(ROOT_DIR, 'native', 'waze_nav', 'src', 'waze_nav_vision.cpp'),
            path.join(BENCH_DIR, 'waze_shim', 'card_font_bench.cpp'),
            path.join(BENCH_DIR, 'waze_vision_probe.cpp'),
            '-o',
            BIN_PATH,
        ], { stdio: 'pipe' });
    }
    return BIN_PATH;
}

function decodePngRgb(filePathOrBuf) {
    const b = Buffer.isBuffer(filePathOrBuf) ? filePathOrBuf : fs.readFileSync(filePathOrBuf);
    if (b.length < 24 || b[0] !== 0x89 || b.toString('ascii', 1, 4) !== 'PNG') {
        throw new Error('Invalid PNG signature');
    }
    let o = 8;
    let w = 0;
    let h = 0;
    let depth = 8;
    let ctype = 2;
    const idats = [];
    while (o + 8 <= b.length) {
        const len = b.readUInt32BE(o);
        const type = b.toString('ascii', o + 4, o + 8);
        if (type === 'IHDR') {
            w = b.readUInt32BE(o + 8);
            h = b.readUInt32BE(o + 12);
            depth = b[o + 16];
            ctype = b[o + 17];
        } else if (type === 'IDAT') {
            idats.push(b.subarray(o + 8, o + 8 + len));
        } else if (type === 'IEND') {
            break;
        }
        o += 12 + len;
    }
    if (!w || !h || depth !== 8 || (ctype !== 2 && ctype !== 6 && ctype !== 0)) {
        throw new Error('Unsupported PNG format (need 8-bit RGB/RGBA/Grayscale)');
    }
    const bpp = ctype === 6 ? 4 : (ctype === 2 ? 3 : 1);
    const raw = zlib.inflateSync(Buffer.concat(idats));
    const stride = w * bpp;
    const prev = new Uint8Array(stride);
    const cur = new Uint8Array(stride);
    const rgb = Buffer.allocUnsafe(w * h * 3);
    const paeth = (a, pb, c) => {
        const p = a + pb - c;
        const pa = Math.abs(p - a);
        const ppb = Math.abs(p - pb);
        const pc = Math.abs(p - c);
        return pa <= ppb && pa <= pc ? a : (ppb <= pc ? pb : c);
    };
    let ro = 0;
    for (let y = 0; y < h; y++) {
        const ft = raw[ro++];
        for (let i = 0; i < stride; i++) {
            const x = raw[ro++];
            const l = i >= bpp ? cur[i - bpp] : 0;
            const u = prev[i];
            const ul = i >= bpp ? prev[i - bpp] : 0;
            let v = x;
            if (ft === 1) v = (x + l) & 255;
            else if (ft === 2) v = (x + u) & 255;
            else if (ft === 3) v = (x + ((l + u) >> 1)) & 255;
            else if (ft === 4) v = (x + paeth(l, u, ul)) & 255;
            cur[i] = v;
        }
        for (let x = 0; x < w; x++) {
            const di = (y * w + x) * 3;
            const si = x * bpp;
            if (bpp === 1) {
                rgb[di] = cur[si];
                rgb[di + 1] = cur[si];
                rgb[di + 2] = cur[si];
            } else {
                rgb[di] = cur[si];
                rgb[di + 1] = cur[si + 1];
                rgb[di + 2] = cur[si + 2];
            }
        }
        prev.set(cur);
    }
    return { w, h, rgb };
}

function cropCarPlayRgb(img) {
    let src = img;
    if (img.w !== 1920 || img.h !== 720) {
        // Normalize non-1920x720 screenshots using bilinear scaling to native CarPlay geometry
        const W = 1920;
        const H = 720;
        const scaled = Buffer.allocUnsafe(W * H * 3);
        const sxRatio = img.w / W;
        const syRatio = img.h / H;
        for (let y = 0; y < H; y++) {
            const sy = Math.min(img.h - 1, Math.max(0, y * syRatio));
            const y0 = Math.floor(sy);
            const y1 = Math.min(img.h - 1, y0 + 1);
            const fy = sy - y0;
            for (let x = 0; x < W; x++) {
                const sx = Math.min(img.w - 1, Math.max(0, x * sxRatio));
                const x0 = Math.floor(sx);
                const x1 = Math.min(img.w - 1, x0 + 1);
                const fx = sx - x0;
                const i00 = (y0 * img.w + x0) * 3;
                const i10 = (y0 * img.w + x1) * 3;
                const i01 = (y1 * img.w + x0) * 3;
                const i11 = (y1 * img.w + x1) * 3;
                const di = (y * W + x) * 3;
                for (let c = 0; c < 3; c++) {
                    const top = img.rgb[i00 + c] * (1 - fx) + img.rgb[i10 + c] * fx;
                    const bot = img.rgb[i01 + c] * (1 - fx) + img.rgb[i11 + c] * fx;
                    scaled[di + c] = Math.round(top * (1 - fy) + bot * fy);
                }
            }
        }
        src = { w: W, h: H, rgb: scaled };
    }

    const tw = 740;
    const th = 265;
    const bw = 740;
    const by0 = 720 - 165;
    const bh = 165;
    const topRgb = Buffer.allocUnsafe(tw * th * 3);
    for (let y = 0; y < th; y++) {
        src.rgb.copy(topRgb, y * tw * 3, y * src.w * 3, (y * src.w + tw) * 3);
    }
    const botRgb = Buffer.allocUnsafe(bw * bh * 3);
    for (let y = 0; y < bh; y++) {
        src.rgb.copy(botRgb, y * bw * 3, (by0 + y) * src.w * 3, ((by0 + y) * src.w + bw) * 3);
    }
    return { tw, th, topRgb, bw, bh, botRgb };
}

function listFixtures() {
    const idxPath = path.join(FIXTURES_DIR, 'index.json');
    if (!fs.existsSync(idxPath)) return [];
    return JSON.parse(fs.readFileSync(idxPath, 'utf8'));
}

class WazeVisionWorker {
    constructor() {
        this.proc = null;
        this.buf = '';
        this.queue = [];
        this.inFlight = null;
        this.closed = false;
    }

    _ensureProc() {
        if (this.closed) throw new Error('WazeVisionWorker closed');
        if (this.proc) return;
        const bin = ensureBinary();
        this.proc = spawn(bin, [], { stdio: ['pipe', 'pipe', 'pipe'] });
        this.buf = '';
        this.proc.stdout.on('data', (chunk) => {
            this.buf += chunk.toString('utf8');
            let nl;
            while ((nl = this.buf.indexOf('\n')) >= 0) {
                const line = this.buf.slice(0, nl).trim();
                this.buf = this.buf.slice(nl + 1);
                if (!line || !this.inFlight) continue;
                const req = this.inFlight;
                this.inFlight = null;
                try {
                    req.resolve(JSON.parse(line));
                } catch (e) {
                    req.reject(new Error('Malformed probe JSON: ' + line));
                }
                this._pump();
            }
        });
        this.proc.on('exit', (code) => {
            this.proc = null;
            if (this.inFlight) {
                this.inFlight.reject(new Error('waze_vision_probe exited with code ' + code));
                this.inFlight = null;
            }
            this._pump();
        });
    }

    _pump() {
        if (this.inFlight || !this.queue.length || this.closed) return;
        this._ensureProc();
        const req = this.queue.shift();
        this.inFlight = req;
        this.proc.stdin.write(req.payload);
    }

    probeFrame(opts) {
        const tsMs = typeof opts.ts_ms === 'number' ? Math.round(opts.ts_ms) : Date.now();
        const tw = opts.tw | 0;
        const th = opts.th | 0;
        const bw = opts.bw | 0;
        const bh = opts.bh | 0;
        const singleShot = opts.single_shot === false ? 0 : 1;
        const live = opts.live === false ? 0 : 1;
        const someipGuided = opts.someip_guided ? 1 : 0;
        const yuvMode = String(opts.yuv_mode || 'none').replace(/[^a-z_0-9]/gi, '') || 'none';
        const reset = opts.reset ? 1 : 0;

        const hdr = Buffer.from(
            `FRAME ${tsMs} ${tw} ${th} ${bw} ${bh} ${singleShot} ${live} ${someipGuided} ${yuvMode} ${reset}\n`,
            'utf8'
        );
        const payload = Buffer.concat([hdr, opts.topRgb, opts.botRgb]);
        return new Promise((resolve, reject) => {
            this.queue.push({ payload, resolve, reject });
            this._pump();
        });
    }

    probePng(filePathOrBuf, opts) {
        const o = opts || {};
        const img = decodePngRgb(filePathOrBuf);
        const crops = cropCarPlayRgb(img);
        return this.probeFrame({
            ts_ms: o.ts_ms,
            tw: crops.tw,
            th: crops.th,
            bw: crops.bw,
            bh: crops.bh,
            topRgb: crops.topRgb,
            botRgb: crops.botRgb,
            single_shot: o.single_shot !== false,
            live: o.live !== false,
            someip_guided: Boolean(o.someip_guided),
            yuv_mode: o.yuv_mode || 'none',
            reset: Boolean(o.reset),
        });
    }

    reset() {
        return new Promise((resolve, reject) => {
            this.queue.push({
                payload: Buffer.from('RESET\n', 'utf8'),
                resolve,
                reject,
            });
            this._pump();
        });
    }

    close() {
        this.closed = true;
        if (this.proc) {
            try { this.proc.kill(); } catch (e) { /* ignore */ }
            this.proc = null;
        }
        while (this.queue.length) {
            const q = this.queue.shift();
            q.reject(new Error('WazeVisionWorker closed'));
        }
    }
}

module.exports = {
    FIXTURES_DIR,
    BIN_PATH,
    ensureBinary,
    decodePngRgb,
    cropCarPlayRgb,
    listFixtures,
    WazeVisionWorker,
};
