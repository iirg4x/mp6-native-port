// Some browsers expose file handles but cannot write them. Store the disc
// as ordered Blob parts in a dedicated database, separate from IDBFS saves.
// Keep the same file interface so gameplay can still use cheap Blob slices.
const DATABASE = 'starlit-discs-v1';
const STORE = 'parts';
const PART_SIZE = 4 * 1024 * 1024;
const range = name => IDBKeyRange.bound([name, 0], [name, Number.MAX_SAFE_INTEGER]);

function connect() {
    return new Promise((resolve, reject) => {
        const request = indexedDB.open(DATABASE, 1);
        request.onupgradeneeded = () => request.result.createObjectStore(STORE);
        request.onsuccess = () => resolve(request.result);
        request.onerror = () => reject(request.error);
    });
}

function transact(db, mode, operation) {
    return new Promise((resolve, reject) => {
        const tx = db.transaction(STORE, mode);
        const request = operation(tx.objectStore(STORE));
        tx.oncomplete = () => resolve(request.result);
        tx.onabort = () => reject(tx.error || Error('Could not store this disc.'));
    });
}

// A worker writes to a fresh name. Commit one part at a time to bound
// memory even when the ZIP stream produces thousands of small chunks.
function writer(db, name) {
    let index = 0, used = 0;
    const buffer = new Uint8Array(PART_SIZE);
    async function flush() {
        if (!used) return;
        const blob = new Blob([buffer.subarray(0, used)]);
        await transact(db, 'readwrite', store => store.add(blob, [name, index++]));
        used = 0;
    }
    return {
        async write(bytes) {
            for (let at = 0; at < bytes.length;) {
                const n = Math.min(bytes.length - at, buffer.length - used);
                buffer.set(bytes.subarray(at, at + n), used);
                at += n;
                used += n;
                if (used === buffer.length) await flush();
            }
        },
        close: flush,
        abort: () => transact(db, 'readwrite', store => store.delete(range(name))),
    };
}

export async function discDatabase() {
    const db = await connect();
    db.onversionchange = () => db.close();
    return {
        close: () => db.close(),
        async *keys() {
            const ids = await transact(db, 'readonly', store => store.getAllKeys());
            yield* new Set(ids.map(([name]) => name));
        },
        removeEntry: name => transact(db, 'readwrite', store => store.delete(range(name))),
        async getFileHandle(name) {
            return {
                createWritable: async () => writer(db, name),
                async getFile() {
                    const parts = await transact(db, 'readonly', store => store.getAll(range(name)));
                    if (!parts.length) throw new DOMException('Missing disc', 'NotFoundError');
                    return new Blob(parts);
                },
            };
        },
    };
}
