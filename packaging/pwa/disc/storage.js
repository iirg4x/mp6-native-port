import { identify } from './archive.js';
import { openImage } from './image.js';

// The original release stored /mp6.iso. New imports use a fresh name and
// commit only a small pointer after the worker has closed the entire file.
// The memory card in IDBFS is independent of both storage locations.
const KEY = 'starlit.disc.v1';
const LEGACY = 'mp6.iso';
const DIR = 'starlit-discs';
const OWN_FILE = /^[0-9a-f]{32}\.(compact|entry)$/;
const STORE_ERROR = 'This browser cannot save the disc. Free up space or choose an ISO for this session.';

function current() {
    const value = localStorage.getItem(KEY) || '';
    const database = value.startsWith('db:');
    const name = database ? value.slice(3) : value;
    return OWN_FILE.test(name) ? { name, database } : { name: LEGACY, database: false };
}

async function directory(slot, create = false) {
    if (slot.database) return (await import('./blocks.js')).discDatabase();
    const root = await navigator.storage.getDirectory();
    return slot.name === LEGACY ? root : root.getDirectoryHandle(DIR, { create });
}

async function removeSlot(slot) {
    const dir = await directory(slot);
    try { await dir.removeEntry(slot.name); } finally { dir.close?.(); }
}

async function removeInactive(dir, keep) {
    for await (const name of dir.keys()) {
        if (name !== keep && OWN_FILE.test(name)) await dir.removeEntry(name).catch(() => {});
    }
}

async function exclusive(task) {
    if (!navigator.locks?.request) return task(false);
    return navigator.locks.request(KEY, { mode: 'exclusive' }, () => task(true));
}

export async function storedImage() {
    let dir, blob, slot = { name: LEGACY, database: false };
    try {
        try { slot = current(); } catch { /* A pre-update file may still be available. */ }
        dir = await directory(slot);
        blob = await (await dir.getFileHandle(slot.name)).getFile();
    } catch (e) {
        if (e.name === 'NotFoundError' || e.name === 'SecurityError' || e instanceof TypeError) return null;
        throw Error('The saved disc is unavailable. Reopen the app or choose your disc again.');
    } finally {
        dir?.close?.();
    }
    return openImage(blob, slot.name !== LEGACY);
}

function stageFile(file, folder, token, progress) {
    return new Promise((resolve, reject) => {
        const worker = new Worker(new URL('./import-worker.js', import.meta.url), { type: 'module' });
        const fail = (message, storage = false, unsupported = false) => {
            worker.terminate();
            reject(Object.assign(Error(message), { storage, unsupported }));
        };
        worker.onmessage = ({ data }) => {
            if (data.type === 'progress') progress(data.label, data.fraction);
            else if (data.type === 'done' && OWN_FILE.test(data.name) && data.name.startsWith(token)) {
                worker.terminate();
                resolve(data.name);
            } else fail(data.message || STORE_ERROR, data.storage, data.unsupported);
        };
        worker.onerror = () => fail('The disc reader could not start. Reopen the app while online and try again.', true);
        worker.onmessageerror = () => fail(STORE_ERROR, true);
        try { worker.postMessage({ file, folder, token }); }
        catch { fail(STORE_ERROR, true, true); }
    });
}

async function stageImport(file, previous, progress, locked, database) {
    const token = crypto.randomUUID().replaceAll('-', '');
    let dir;
    try {
        dir = await directory({ database }, true);
    } catch {
        throw Object.assign(Error(STORE_ERROR), { storage: true, unsupported: true });
    }
    try {
        // Clear only interrupted imports under the lock, never the active file.
        if (locked) await removeInactive(dir, previous.database === database ? previous.name : null).catch(() => {});
        const name = await stageFile(file, database ? null : dir, token, progress);
        progress('Checking game files', 1);
        const blob = await (await dir.getFileHandle(name)).getFile();
        const source = await openImage(blob, true);
        try { localStorage.setItem(KEY, (database ? 'db:' : '') + name); }
        catch { throw Object.assign(Error(STORE_ERROR), { storage: true }); }
        if (locked) await removeSlot(previous).catch(() => {});
        return { source, saved: true };
    } catch (e) {
        for (const suffix of ['.compact', '.entry']) await dir.removeEntry(token + suffix).catch(() => {});
        throw e;
    } finally {
        dir.close?.();
    }
}

export async function importImage(file, progress) {
    const kind = await identify(file);
    navigator.storage?.persist?.().catch(() => {});
    return exclusive(async locked => {
        let previous;
        try {
            previous = current();
            if (!previous.database) {
                try { return await stageImport(file, previous, progress, locked, false); }
                catch (error) { if (!error.unsupported) throw error; }
            }
            return await stageImport(file, previous, progress, locked, true);
        } catch (error) {
            if (!previous || error.storage) {
                if (kind === 'iso') return { source: await openImage(file), saved: false };
                throw Error(STORE_ERROR);
            }
            throw error;
        }
    });
}

export async function forgetImage() {
    await exclusive(async locked => {
        const slot = current();
        await removeSlot(slot).catch(e => { if (e.name !== 'NotFoundError') throw e; });
        localStorage.removeItem(KEY);
        if (slot.name !== LEGACY) await removeSlot({ name: LEGACY }).catch(() => {});
        if (locked) {
            const dir = await directory({ database: slot.database }).catch(() => null);
            if (dir) {
                try { await removeInactive(dir, null); } finally { dir.close?.(); }
            }
        }
    });
}
