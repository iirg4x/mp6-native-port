import { storeChunks } from './layout.js';
import { identify, zipDisc, unpackZip } from './archive.js';
import { unpackRvz, localReader } from './decode.js';

const STORAGE = 'The browser needs private storage to unpack this file. Free up space or open the ISO directly.';
let last = 0;
function progress(label, done, total) {
    const now = performance.now();
    if (now - last > 125 || done === total) {
        postMessage({ type: 'progress', label, fraction: done / total });
        last = now;
    }
}

async function syncFile(handle) {
    if (!handle?.createSyncAccessHandle) return null;
    try { return await handle.createSyncAccessHandle(); }
    catch (e) {
        if (e.name !== 'NotSupportedError') throw e;
        return null;
    }
}

// Some WebKit backends accept writes but produce an empty file. Detect
// this on a new temporary slot before unpacking hundreds of megabytes.
async function checkWriter(handle) {
    const probe = await handle.createWritable();
    await probe.write(new Uint8Array([1]));
    await probe.close();
    if ((await handle.getFile()).size !== 1) {
        throw new DOMException(STORAGE, 'NotSupportedError');
    }
}

// Only new, uncommitted slots are opened here. The currently selected
// image and the IndexedDB memory card are never opened for writing.
async function fill(handle, produce) {
    const sync = await syncFile(handle);
    if (sync) {
        const out = sync;
        let at = 0;
        try {
            out.truncate(0);
            await storeChunks(data => {
                let pos = 0;
                while (pos < data.length) {
                    const n = out.write(data.subarray(pos), { at });
                    if (!Number.isSafeInteger(n) || n < 1 || n > data.length - pos) throw Error(STORAGE);
                    at += n;
                    pos += n;
                }
            }, produce);
            out.flush();
            if (out.getSize() !== at) throw Error(STORAGE);
        } finally {
            out.close();
        }
    } else if (handle.createWritable) {
        if (handle.kind === 'file') await checkWriter(handle);
        const out = await handle.createWritable();
        let size = 0;
        try {
            await storeChunks(async bytes => {
                await out.write(bytes);
                size += bytes.length;
            }, produce);
            await out.close();
            if ((await handle.getFile()).size !== size) throw Error(STORAGE);
        } catch (e) {
            await out.abort().catch(() => {});
            throw e;
        }
    } else {
        throw new DOMException(STORAGE, 'NotSupportedError');
    }
}

async function copy(file, handle) {
    const chunk = 4 * 1024 * 1024;
    await fill(handle, async write => {
        for (let at = 0; at < file.size; at += chunk) {
            const end = Math.min(at + chunk, file.size);
            const data = new Uint8Array(await file.slice(at, end).arrayBuffer());
            if (data.length !== end - at) throw Error('The device could not finish reading this file.');
            await write(data);
            progress('Saving disc', end, file.size);
        }
    });
}

async function decode(file, packed, output) {
    let access;
    try {
        let read;
        access = await syncFile(packed);
        if (access) {
            read = localReader(file, (at, length) => {
                const buffer = new Uint8Array(length);
                return buffer.subarray(0, access.read(buffer, { at }));
            });
        } else {
            if (typeof FileReaderSync === 'undefined') throw Error(STORAGE);
            const reader = new FileReaderSync();
            read = localReader(file, (at, size) =>
                new Uint8Array(reader.readAsArrayBuffer(file.slice(at, at + size))));
        }
        await fill(output, write => unpackRvz(file, read, write,
            (done, total) => progress('Opening RVZ', done, total)));
    } finally {
        access?.close();
    }
}

async function prepare(file, folder, token) {
    const create = name => folder.getFileHandle(name, { create: true });
    const raw = token + '.compact', scratch = token + '.entry';
    let packed;
    try {
        const kind = await identify(file);
        if (kind === 'zip') {
            const entry = await zipDisc(file);
            // A stored RVZ is already seekable in the original file. Check
            // its entire CRC, then decode it without a second on-disk copy.
            if (entry.method === 0 && typeof FileReaderSync !== 'undefined' &&
                await identify(entry.compressed) === 'rvz') {
                await unpackZip(entry, (_, done, total) => progress('Checking ZIP', done, total));
                await decode(entry.compressed, null, await create(raw));
                return raw;
            }
            // Never use the member name as a path. Check the actual format
            // of the unpacked bytes, regardless of the filename extension.
            packed = await create(scratch);
            await fill(packed, write => unpackZip(entry, async (chunk, done, total) => {
                await write(chunk);
                progress('Opening ZIP', done, total);
            }));
            file = await packed.getFile();
            const inside = await identify(file);
            if (inside === 'iso') return scratch;
            if (inside !== 'rvz') throw Error('Choose a ZIP with a single ISO or RVZ inside.');
        } else if (kind === 'iso') {
            await copy(file, await create(raw));
            return raw;
        } else if (typeof FileReaderSync === 'undefined') {
            packed = await create(scratch);
            await copy(file, packed);
            file = await packed.getFile();
        }
        await decode(file, packed, await create(raw));
        if (packed) await folder.removeEntry(scratch);
        return raw;
    } catch (e) {
        await Promise.all([raw, scratch].map(name => folder.removeEntry(name).catch(() => {})));
        throw e;
    }
}

self.onmessage = async ({ data: { file, folder, token } }) => {
    const database = !folder;
    try {
        if (database) folder = await (await import('./blocks.js')).discDatabase();
        const name = await prepare(file, folder, token);
        postMessage({ type: 'done', name });
    } catch (error) {
        const unsupported = !database && ['NotSupportedError', 'SecurityError'].includes(error.name);
        const storage = unsupported || ['QuotaExceededError', 'NoModificationAllowedError', 'InvalidStateError',
                         'NotAllowedError', 'UnknownError'].includes(error.name) || error.message === STORAGE;
        const message = storage ? STORAGE :
            error.name === 'Error' ? error.message :
            'Could not read this file. Make sure it is downloaded to the device and try again.';
        postMessage({ type: 'error', message, storage, unsupported });
    } finally {
        if (database) folder?.close();
    }
};
