import { readRange } from '../../web/js/byte-source.js';
import { BOOT_BIN_LENGTH } from '../../web/js/fst.js';
import { readVisuals, VISUALS_PATH } from '../../web/js/disc-visuals.js';
import { DISC_CAPACITY } from './archive.js';
import { checkedHeader, padding, table } from './layout.js';

const BAD_TABLE = 'The disc file list is damaged. Choose another copy of your USA disc.';
const TRUNCATED = 'Some game files are missing. Make sure the entire disc is downloaded to this device.';
const NO_GRAPHICS = 'The startup graphics could not be read. Try your original USA ISO or RVZ.';
const REQUIRED = ['data/title.bin', 'data/board.bin', 'mess/messdata.bin',
                  'sound/mp6_snd.msm', 'sound/mp6_str.pdt', 'dll/bootdll.rel'];
const LEGACY_TABLE = 'a36be7a9f33af14dd6fa5f787834ce890ca0103f7db071eb8630e6aa9e5d709c';

async function supportsLegacy(file, header, fst, logicalSize) {
    const { dolOffset, fstOffset } = header;
    if (logicalSize !== DISC_CAPACITY || dolOffset !== 131840 || fstOffset !== 2548480 ||
        fst.length !== 24145) return false;
    const hash = new Uint8Array(await crypto.subtle.digest('SHA-256', fst));
    if (Array.from(hash, b => b.toString(16).padStart(2, '0')).join('') !== LEGACY_TABLE) return false;
    // A partially damaged executable must not be mistaken for a legacy export.
    const area = await readRange(file, dolOffset, fstOffset - dolOffset);
    return area.length === fstOffset - dolOffset && !area.some(Boolean);
}

function complete(bytes, sizes) {
    let start = 0;
    for (const n of sizes) {
        const region = bytes.subarray(start, start + n);
        if (region.length !== n || !region.some(Boolean)) return false;
        start += n;
    }
    return start === bytes.length;
}

async function graphics(file, header, fst, rel, logicalSize) {
    const length = header.fstOffset - header.dolOffset;
    if (header.dolOffset < BOOT_BIN_LENGTH || length < 2322728 || rel.size < 70928) {
        throw Error(NO_GRAPHICS);
    }
    let data;
    try {
        data = await readVisuals({ source: file, offset: header.dolOffset, size: length },
                                  { source: file, offset: rel.offset, size: rel.size });
    } catch (e) {
        if (e.name !== 'Error' || !(await supportsLegacy(file, header, fst, logicalSize))) throw Error(NO_GRAPHICS);
        const boot = await readRange(file, rel.offset + 36608, 34320);
        if (!complete(boot, [12416, 19584, 2320])) throw Error(NO_GRAPHICS);
        const { legacyVisuals } = await import('./legacy.js');
        return legacyVisuals(boot);
    }
    if (!complete(data, [8192, 4672, 4352, 8320, 8320, 8320, 2176, 4224,
        1152, 1152, 1152, 1152, 2048, 4996, 4996, 4996, 4996, 4996, 4996,
        12416, 19584, 2320])) throw Error(NO_GRAPHICS);
    return data;
}

// Resolve names once, keep the native reader's case-insensitive lookup,
// and leave the game archives as slices. No whole-ISO copy in JS memory.
class DiscFiles extends Map {
    get(path) { return super.get(path?.toLowerCase()); }
    has(path) { return super.has(path?.toLowerCase()); }
    set(path, file) { return super.set(path.toLowerCase(), file); }
}

export async function openImage(file, compact = false) {
    if (file.size < BOOT_BIN_LENGTH || file.size > DISC_CAPACITY) throw Error(TRUNCATED);
    const boot = await readRange(file, 0, BOOT_BIN_LENGTH);
    const header = checkedHeader(boot);
    if (header.fstOffset + header.fstSize > file.size) throw Error(TRUNCATED);
    const fst = await readRange(file, header.fstOffset, header.fstSize);
    if (fst.length !== header.fstSize) throw Error(TRUNCATED);
    const list = table(fst);
    const gap = compact ? padding(header, list) : null;
    const logicalSize = file.size + (gap?.length || 0);
    if (logicalSize > DISC_CAPACITY) throw Error(BAD_TABLE);
    const entries = new Map();
    for (const entry of list) {
        const { path, offset, size } = entry;
        if (offset + size > logicalSize) throw Error(TRUNCATED);
        if (gap && offset >= gap.end) entry.offset -= gap.length;
        if (size && entry.offset + size > file.size) throw Error(TRUNCATED);
        const key = path.toLowerCase();
        if (entries.has(key)) throw Error(BAD_TABLE);
        entries.set(key, entry);
    }
    for (const name of REQUIRED) {
        const entry = entries.get(name);
        if (!entry || !entry.size) throw Error(TRUNCATED);
        const length = Math.min(entry.size, 1024);
        const sample = await readRange(file, entry.offset, length);
        if (sample.length !== length || !sample.some(Boolean)) throw Error(TRUNCATED);
    }
    const visuals = await graphics(file, header, fst, entries.get('dll/bootdll.rel'), logicalSize);
    const files = new DiscFiles();
    files.set('sys/boot.bin', new Blob([boot]));
    files.set('sys/fst.bin', new Blob([fst]));
    files.set(VISUALS_PATH, new Blob([visuals]));
    for (const {path, offset, size} of list) {
        files.set('files/' + path, file.slice(offset, offset + size));
    }
    return { kind: 'files', files };
}
