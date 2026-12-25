// Older local web test images retained the game files but left the entire
// executable area blank. Supply original, neutral lighting textures and
// system text for that layout only. The boot sequence always comes from
// the player's own disc. No image is modified or shipped with the player.
import { VISUALS_SIZE } from '../../web/js/disc-visuals.js';

const clamp = x => Math.max(0, Math.min(1, x));
const gaussian = (x, y, k) => Math.exp(-k * (x*x + y*y));

// One still, single-layer I8 texture in the port's packed sprite format.
// Its pointer fields are big-endian offsets. The pixels use 8x4 tiles.
function lightMap(bytes, width, height, sample) {
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    const words = (at, ...values) => values.forEach((v, i) => view.setUint16(at + i * 2, v));
    const pixels = width * height;
    if (128 + pixels > bytes.length) throw Error('Invalid lighting map dimensions.');
    words(0, 1, 1, 1, 0);
    view.setUint32(8, 20); view.setUint32(12, 40); view.setUint32(16, 88);
    words(20, 1, 1);
    view.setUint32(24, 28);
    words(28, 0, 1);
    words(40, 1, width / 2, height / 2, width, height);
    view.setUint32(52, 56);
    bytes[56] = 255;
    words(64, width, height);
    words(72, 0, 0, width, 0, width, height, 0, height);
    bytes[88] = 8;
    bytes[89] = 7;
    words(92, width, height);
    view.setUint32(96, pixels);
    view.setUint32(104, 128);
    let pos = 128;
    for (let y = 0; y < height; y += 4) for (let x = 0; x < width; x += 8) {
        for (let j = 0; j < 4; ++j) for (let i = 0; i < 8; ++i) {
            const u = (x + i + 0.5) / width, v = (y + j + 0.5) / height;
            bytes[pos++] = Math.round(255 * clamp(sample(2*u - 1, 2*v - 1)));
        }
    }
}

function raster(width, height, draw) {
    const canvas = document.createElement('canvas');
    canvas.width = width;
    canvas.height = height;
    const ctx = canvas.getContext('2d', { willReadFrequently: true });
    ctx.fillStyle = '#fff';
    ctx.textAlign = 'center';
    ctx.textBaseline = 'middle';
    draw(ctx);
    const pixels = ctx.getImageData(0, 0, width, height).data;
    return (x, y) => pixels[4 * (y * width + x) + 3];
}

function smallText(tiled, mono) {
    const at = raster(128, 128, ctx => {
        ctx.font = 'bold 8px monospace';
        for (let c = 32; c < 127; ++c) {
            ctx.fillText(String.fromCharCode(c), (c % 16) * 8 + 4, (c >> 4) * 8 + 4);
        }
    });
    for (let c = 32; c < 127; ++c) for (let y = 0; y < 8; ++y) for (let x = 0; x < 8; ++x) {
        const a = at((c % 16)*8 + x, (c >> 4)*8 + y);
        tiled[c * 32 + y * 4 + (x >> 1)] |= (a >> 4) << ((1 - (x & 1))*4);
        if (a >= 80) mono[c * 8 + y] |= 128 >> x;
    }
}

// The error overlay reads a pair of native shorts and LSB-first words.
function message(bytes, text) {
    const width = 416, height = 48;
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
    view.setUint16(0, width, true);
    view.setUint16(2, height, true);
    const at = raster(width, height, ctx => {
        ctx.font = 'bold 16px sans-serif';
        ctx.fillText(text, width / 2, height / 2, width - 12);
    });
    for (let y = 0; y < height; ++y) for (let x = 0; x < width; ++x) {
        if (at(x, y) >= 100) bytes[4 + ((y * width + x) >> 3)] |= 1 << (x & 7);
    }
}

export function legacyVisuals(bootGraphics) {
    const out = new Uint8Array(VISUALS_SIZE);
    let pos = 0;
    function take(n) {
        const chunk = out.subarray(pos, pos + n);
        pos += n;
        return chunk;
    }
    const text = take(8192);
    for (const [i, size] of [4672, 4352, 8320, 8320, 8320].entries()) {
        lightMap(take(size), 64, 64, (x, y) => {
            const sky = 0.42 - 0.15 * y + 0.09 * Math.tanh(-7 * y);
            const softbox = gaussian(x + 0.5 - i * 0.18, y + 0.45, 6 + i);
            const edge = gaussian(x - 0.55, y - 0.2, 8);
            return sky + 0.38 * softbox + 0.19 * edge;
        });
    }
    for (const size of [2176, 4224]) {
        lightMap(take(size), 64, 32, x => 0.38 + 0.59 * clamp(0.56 + x * 0.65));
    }
    for (const strength of [3, 7, 14, 28]) {
        lightMap(take(1152), 32, 32, (x, y) => 0.9 * gaussian(x, y, strength));
    }
    smallText(text, take(2048));
    for (const label of ['Disc unavailable', 'Could not read the disc', 'Loading…',
                         'Choose a disc', 'Try opening the file again', 'Choose the USA disc']) {
        message(take(4996), label);
    }
    if (pos + bootGraphics.length !== out.length) throw Error('Missing startup graphics.');
    out.set(bootGraphics, pos);
    return out;
}
