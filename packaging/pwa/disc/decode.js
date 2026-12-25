// Decompress once in the import worker. Only the finished local image is
// used during play. Avoid a worker round trip for every compressed block.
import { DISC_CAPACITY, checkGame } from './archive.js';

const BATCH = 1024 * 1024;
const INVALID_RVZ = 'Could not decode this RVZ. Check that your file is complete and try again.';

export async function unpackRvz(file, read, write, progress) {
    const { default: load } = await import('./rvz.js');
    let aborted = false;
    const wasm = await load({ onAbort() { aborted = true; }, readPickedFile(offset, target) {
        try {
            if (offset + target.length > file.size) return 0;
            return read(offset, target) === target.length ? 1 : 0;
        } catch { return 0; }
    } });
    let address = 0;
    try {
        const size = wasm._rvz_open(file.size);
        const header = new DataView(await file.slice(0, 72).arrayBuffer());
        if (size < 1088 || size > DISC_CAPACITY || size !== Number(header.getBigUint64(36))) {
            throw Error(INVALID_RVZ);
        }
        address = wasm._malloc(BATCH);
        if (!address) throw Error('Close other tabs and try opening this RVZ again.');
        for (let offset = 0; offset < size; offset += BATCH) {
            const length = Math.min(BATCH, size - offset);
            if (!wasm._rvz_next(address, length)) throw Error(INVALID_RVZ);
            // A decoder allocation may have grown memory during rvz_next.
            const chunk = wasm.HEAPU8.subarray(address, address + length);
            if (!offset) checkGame(chunk);
            await write(chunk);
            progress(offset + length, size);
        }
    } catch (e) {
        if (aborted || e instanceof WebAssembly.RuntimeError) {
            aborted = true;
            throw Error(INVALID_RVZ);
        }
        throw e;
    } finally {
        // An aborted Wasm instance cannot run destructors. The one-shot
        // worker is discarded immediately by the caller in both cases.
        if (!aborted) {
            if (address) wasm._free(address);
            wasm._rvz_close();
        }
    }
}

// Reading one window at a time avoids tens of thousands of file opens in
// FileReaderSync. An RVZ already extracted from ZIP can read from OPFS.
export function localReader(file, readAt) {
    let start = -1, window;
    return (offset, target) => {
        if (start < 0 || offset < start || offset + target.length > start + window.length) {
            const length = Math.min(file.size - offset, Math.max(BATCH, target.length));
            const next = readAt(offset, length);
            if (next.length !== length) return 0;
            start = offset;
            window = next;
        }
        target.set(window.subarray(offset - start, offset - start + target.length));
        return target.length;
    };
}
