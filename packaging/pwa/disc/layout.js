// A GameCube image normally contains a large unused interval. Store a
// private, compact copy by leaving out only the largest gap between files.
// The original header, file list and all bytes referenced by it stay intact.
// The same calculation on the unchanged table maps reads back to Blob slices.
import { BOOT_BIN_LENGTH, parseBootBin, parseFst } from '../../web/js/fst.js';
import { checkGame, DISC_CAPACITY } from './archive.js';

const BAD_TABLE = 'The disc file list is damaged. Choose another copy of your USA disc.';
const MAX_PREFIX = 8 * 1024 * 1024;
const NONE = Object.freeze({ start: 0, end: 0, length: 0 });

export function checkedHeader(bytes) {
    checkGame(bytes);
    const header = parseBootBin(bytes);
    if (header.fstOffset < BOOT_BIN_LENGTH || header.fstSize < 12 ||
        header.fstSize > MAX_PREFIX || header.fstOffset + header.fstSize > DISC_CAPACITY) {
        throw Error(BAD_TABLE);
    }
    return header;
}

export function table(bytes) {
    try { return parseFst(bytes).files; }
    catch { throw Error(BAD_TABLE); }
}

export function padding(header, entries) {
    let cursor = header.fstOffset + header.fstSize;
    if (cursor > MAX_PREFIX || header.dolOffset >= header.fstOffset) return NONE;
    let gap = NONE;
    for (const {offset, size} of [...entries].sort((a, b) => a.offset - b.offset)) {
        if (offset + size > DISC_CAPACITY) throw Error(BAD_TABLE);
        if (!size) continue;
        if (offset - cursor > Math.max(gap.length, 1024 * 1024)) {
            gap = { start: cursor, end: offset, length: offset - cursor };
        }
        cursor = Math.max(cursor, offset + size);
    }
    return gap;
}

// A ZIP member can itself be an RVZ, in which case it passes through as-is.
// Look at the actual format rather than trusting the extension.
export async function storeChunks(write, produce) {
    let prefix = new Uint8Array(BOOT_BIN_LENGTH);
    let received = 0, gap = null, header = null;
    await produce(async data => {
        let pos = 0;
        while (!gap && pos < data.length) {
            const n = Math.min(prefix.length - received, data.length - pos);
            prefix.set(data.subarray(pos, pos + n), received);
            pos += n;
            received += n;
            if (received < prefix.length) return;
            if (!header) {
                if (new DataView(prefix.buffer).getUint32(0) === 0x52565a01) {
                    gap = NONE;
                } else {
                    header = checkedHeader(prefix);
                    const end = header.fstOffset + header.fstSize;
                    if (end > MAX_PREFIX) {
                        gap = NONE;
                    } else {
                        const next = new Uint8Array(end);
                        next.set(prefix);
                        prefix = next;
                        continue;
                    }
                }
            } else {
                gap = padding(header, table(prefix.subarray(header.fstOffset)));
            }
            await write(prefix);
            prefix = null;
        }
        if (pos === data.length) return;
        const next = received + data.length - pos;
        if (header && next > DISC_CAPACITY) throw Error(BAD_TABLE);
        if (received < gap.start) {
            await write(data.subarray(pos, pos + Math.min(next, gap.start) - received));
        }
        if (next > gap.end) {
            await write(data.subarray(pos + Math.max(0, gap.end - received)));
        }
        received = next;
    });
    if (!gap || received < gap.end) throw Error('The disc image ends early. Choose a complete file.');
}
