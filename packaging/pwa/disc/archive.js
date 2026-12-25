// Disc archives can be larger than the entire JS heap. Read the bounded
// directory, then stream only the selected member to device storage.
import { crc32Update } from '../../web/js/crc32.js';
import { readRange } from '../../web/js/byte-source.js';

export const DISC_CAPACITY = 1459978240;
const MAX_PACKED = DISC_CAPACITY + 128 * 1024 * 1024;
const ZIP_ERROR = 'This ZIP is damaged or incomplete. Download it fully to this device and try again.';
const ONE_DISC = 'Choose a ZIP containing one USA game disc (.iso, .gcm or .rvz).';
const WRONG_DISC = 'Choose your USA disc (GP6E01) as an ISO, GCM, RVZ or ZIP file.';
const be = b => new DataView(b.buffer, b.byteOffset, b.byteLength);

export function checkGame(header, offset = 0) {
    if (header.length < offset + 32 ||
        String.fromCharCode(...header.subarray(offset, offset + 6)) !== 'GP6E01' ||
        be(header).getUint32(offset + 28) !== 0xc2339f3d) throw Error(WRONG_DISC);
}

export async function identify(file) {
    const h = await readRange(file, 0, Math.min(128, file.size));
    if (h.length < 4) throw Error(WRONG_DISC);
    const signature = be(h).getUint32(0);
    if (signature === 0x504b0304 || signature === 0x504b0506) return 'zip';
    if (signature === 0x52565a01) {
        if (h.length < 120) throw Error('This RVZ file is incomplete.');
        const v = be(h);
        if (v.getUint32(0x48) !== 1) throw Error(WRONG_DISC);
        checkGame(h, 0x58);
        const rawSize = Number(v.getBigUint64(0x24));
        if (rawSize < 1088 || rawSize > DISC_CAPACITY || file.size > MAX_PACKED ||
            Number(v.getBigUint64(0x2c)) !== file.size || v.getUint32(0x54) > 0x2000000) {
            throw Error('This RVZ has an invalid size. Make sure the whole file is on this device.');
        }
        return 'rvz';
    }
    checkGame(h);
    if (file.size > DISC_CAPACITY) throw Error('This file is larger than a GameCube disc.');
    return 'iso';
}

function requireZip(ok) {
    if (!ok) throw Error(ZIP_ERROR);
}

// ZIP64 can be used by a writer even when an individual file fits in 32 bits.
function sizes(v, entry, extra, end) {
    const values = [24, 20, 42].map(field => v.getUint32(entry + field, true));
    if (!values.includes(0xffffffff)) return values;
    while (extra + 4 <= end) {
        const id = v.getUint16(extra, true);
        const limit = extra + 4 + v.getUint16(extra + 2, true);
        requireZip(limit <= end);
        extra += 4;
        if (id === 1) {
            return values.map(n => {
                if (n !== 0xffffffff) return n;
                requireZip(extra + 8 <= limit);
                const value = Number(v.getBigUint64(extra, true));
                requireZip(Number.isSafeInteger(value));
                extra += 8;
                return value;
            });
        }
        extra = limit;
    }
    throw Error(ZIP_ERROR);
}

export async function zipDisc(file) {
    const length = Math.min(file.size, 65535 + 22);
    const tail = be(await readRange(file, file.size - length, length));
    let pos = length - 22;
    while (pos >= 0 && (tail.getUint32(pos, true) !== 0x06054b50 ||
           pos + 22 + tail.getUint16(pos + 20, true) !== length)) --pos;
    requireZip(pos >= 0 && tail.getUint32(pos + 4, true) === 0 &&
               tail.getUint16(pos + 8, true) === tail.getUint16(pos + 10, true));
    const end = file.size - length + pos;
    let count = tail.getUint16(pos + 10, true);
    let bytes = tail.getUint32(pos + 12, true), start = tail.getUint32(pos + 16, true);
    if (count === 0xffff || bytes === 0xffffffff || start === 0xffffffff) {
        requireZip(end >= 76);
        const loc = be(await readRange(file, end - 20, 20));
        requireZip(loc.getUint32(0, true) === 0x07064b50 && loc.getUint32(4, true) === 0 &&
                   loc.getUint32(16, true) === 1);
        const at = Number(loc.getBigUint64(8, true));
        requireZip(at + 56 <= end - 20);
        const z = be(await readRange(file, at, 56));
        requireZip(z.getUint32(0, true) === 0x06064b50 && z.getBigUint64(16, true) === 0n &&
                   z.getBigUint64(24, true) === z.getBigUint64(32, true));
        count = Number(z.getBigUint64(32, true));
        bytes = Number(z.getBigUint64(40, true));
        start = Number(z.getBigUint64(48, true));
    }
    if (count > 16384 || bytes > 8 * 1024 * 1024) throw Error(ONE_DISC);
    requireZip(start + bytes <= end && count * 46 <= bytes);
    const directory = await readRange(file, start, bytes);
    const view = be(directory), decoder = new TextDecoder();
    let at = 0, disc = null;
    for (let i = 0; i < count; ++i) {
        requireZip(at + 46 <= bytes && view.getUint32(at, true) === 0x02014b50);
        const nameEnd = at + 46 + view.getUint16(at + 28, true);
        const extraEnd = nameEnd + view.getUint16(at + 30, true);
        const next = extraEnd + view.getUint16(at + 32, true);
        requireZip(next <= bytes);
        const name = directory.subarray(at + 46, nameEnd);
        const path = decoder.decode(name).replaceAll('\\', '/');
        if (/\.(iso|gcm|rvz)$/i.test(path) && !/(^|\/)(__MACOSX\/|\._)/i.test(path)) {
            if (disc) throw Error('This ZIP contains multiple discs. Choose a ZIP with just one ISO or RVZ.');
            const [size, packed, offset] = sizes(view, at, nameEnd, extraEnd);
            const method = view.getUint16(at + 10, true), flags = view.getUint16(at + 8, true);
            if (flags & 0x41) throw Error('Choose a ZIP without a password.');
            if (method !== 0 && method !== 8) throw Error('Choose a ZIP made with Store or Deflate compression.');
            requireZip(view.getUint16(at + 34, true) === 0 && offset + 30 <= start &&
                       size > 0 && size <= MAX_PACKED && packed > 0 && (method !== 0 || size === packed));
            disc = { name, method, size, packed, offset, crc: view.getUint32(at + 16, true) };
        }
        at = next;
    }
    if (!disc) throw Error(ONE_DISC);
    const local = be(await readRange(file, disc.offset, 30));
    requireZip(local.getUint32(0, true) === 0x04034b50 && !(local.getUint16(6, true) & 0x41) &&
               local.getUint16(8, true) === disc.method && local.getUint16(26, true) === disc.name.length);
    const payload = disc.offset + 30 + disc.name.length + local.getUint16(28, true);
    requireZip(payload + disc.packed <= start);
    const localName = await readRange(file, disc.offset + 30, disc.name.length);
    requireZip(localName.every((v, i) => v === disc.name[i]));
    return { ...disc, compressed: file.slice(payload, payload + disc.packed) };
}

export async function unpackZip(entry, consume) {
    let stream = entry.compressed.stream();
    if (entry.method === 8) {
        let inflate;
        try { inflate = new DecompressionStream('deflate-raw'); }
        catch { throw Error('This browser cannot open Deflate ZIPs. Extract the disc first or use a newer browser.'); }
        stream = stream.pipeThrough(inflate);
    }
    const reader = stream.getReader();
    let crc = 0, total = 0;
    try {
        for (;;) {
            const { value, done } = await reader.read().catch(() => { throw Error(ZIP_ERROR); });
            if (done) break;
            total += value.length;
            requireZip(total <= entry.size);
            crc = crc32Update(crc, value);
            await consume(value, total, entry.size);
        }
        requireZip(total === entry.size && crc === entry.crc);
    } finally {
        await reader.cancel().catch(() => {});
    }
}
