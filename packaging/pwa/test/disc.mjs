// Small, synthetic files only. Run with node --test packaging/pwa/test/disc.mjs.
import assert from 'node:assert/strict';
import { test } from 'node:test';
import { crc32, deflateRawSync } from 'node:zlib';
import { buildSyntheticIso } from '../../web/test/fixtures/make-fixture.js';
import { identify, zipDisc, unpackZip, DISC_CAPACITY } from '../disc/archive.js';
import { localReader } from '../disc/decode.js';
import { checkedHeader, table, padding, storeChunks } from '../disc/layout.js';
import { openImage } from '../disc/image.js';

function archive(members) {
    const files = [], central = [];
    let at = 0;
    for (const { name, data, method = 0, flags = 0, zip64 = false, crc = crc32(data) } of members) {
        const filename = Buffer.from(name);
        const payload = method === 8 ? deflateRawSync(data) : data;
        const header = Buffer.alloc(30);
        header.writeUInt32LE(0x04034b50);
        header.writeUInt16LE(zip64 ? 45 : 20, 4);
        header.writeUInt16LE(flags, 6);
        header.writeUInt16LE(method, 8);
        header.writeUInt32LE(crc, 14);
        header.writeUInt32LE(zip64 ? 0xffffffff : payload.length, 18);
        header.writeUInt32LE(zip64 ? 0xffffffff : data.length, 22);
        header.writeUInt16LE(filename.length, 26);
        const extra = Buffer.alloc(zip64 ? 20 : 0);
        if (zip64) {
            header.writeUInt16LE(extra.length, 28);
            extra.writeUInt16LE(1);
            extra.writeUInt16LE(16, 2);
            extra.writeBigUInt64LE(BigInt(data.length), 4);
            extra.writeBigUInt64LE(BigInt(payload.length), 12);
        }
        const record = Buffer.alloc(46);
        record.writeUInt32LE(0x02014b50);
        header.copy(record, 6, 4);
        record.writeUInt32LE(at, 42);
        central.push(record, filename, extra);
        files.push(header, filename, extra, payload);
        at += header.length + filename.length + extra.length + payload.length;
    }
    const directory = Buffer.concat(central);
    const end = Buffer.alloc(22);
    end.writeUInt32LE(0x06054b50);
    end.writeUInt16LE(members.length, 8);
    end.writeUInt16LE(members.length, 10);
    end.writeUInt32LE(directory.length, 12);
    end.writeUInt32LE(at, 16);
    return new Blob([...files, directory, end]);
}

const iso = buildSyntheticIso();
const member = { name: 'folder/game.GCM', data: iso.bytes };

test('identify by bytes and reject the wrong disc or a truncated RVZ', async () => {
    assert.equal(await identify(new File([iso.bytes], 'example.rvz')), 'iso');
    const wrong = iso.bootBytes.slice();
    wrong[3] = 80;
    await assert.rejects(identify(new Blob([wrong])), /GP6E01/);
    const rvz = Buffer.alloc(160);
    rvz.writeUInt32BE(0x52565a01);
    rvz.writeUInt32BE(1, 0x48);
    rvz.writeBigUInt64BE(BigInt(DISC_CAPACITY), 0x24);
    rvz.writeBigUInt64BE(BigInt(rvz.length), 0x2c);
    rvz.set(iso.bootBytes.subarray(0, 32), 0x58);
    assert.equal(await identify(new Blob([rvz])), 'rvz');
    await assert.rejects(identify(new Blob([rvz.subarray(0, 140)])), /invalid size/);
    await assert.rejects(identify(new Blob([rvz.subarray(0, 16)])), /incomplete/);
});

for (const method of [0, 8]) {
    test('ZIP method ' + method + ' streams just the disc and verifies CRC', async () => {
        const zip = archive([
            { name: '__MACOSX/folder/._game.GCM', data: Buffer.of(1) },
            { name: 'notes.txt', data: Buffer.of(2) },
            { ...member, method, zip64: true },
        ]);
        assert.equal(await identify(zip), 'zip');
        const entry = await zipDisc(zip);
        const chunks = [];
        await unpackZip(entry, chunk => chunks.push(chunk));
        assert.deepEqual(Buffer.concat(chunks), Buffer.from(iso.bytes));
        const broken = await zipDisc(archive([{ ...member, method, crc: 0 }]));
        await assert.rejects(unpackZip(broken, () => {}), /damaged/);
        await assert.rejects(unpackZip({ ...entry, size: entry.size - 1 }, () => {}), /damaged/);
    });
}

test('reject ambiguous, encrypted, unsupported and incomplete ZIP files', async () => {
    const file = { name: 'disc.rvz', data: Buffer.of(1) };
    await assert.rejects(zipDisc(archive([])), /one USA/);
    await assert.rejects(zipDisc(archive([file, member])), /multiple discs/);
    await assert.rejects(zipDisc(archive([{ ...file, flags: 1 }])), /password/);
    await assert.rejects(zipDisc(archive([{ ...file, method: 12 }])), /Store or Deflate/);
    await assert.rejects(zipDisc(archive([file]).slice(0, -2)), /damaged/);
});

test('RVZ input reuses a read window and handles short reads and seeks', () => {
    let reads = 0;
    const read = localReader({ size: iso.bytes.length }, (at, n) => {
        reads++;
        return iso.bytes.subarray(at, at + n);
    });
    for (const pos of [16, 30, 1400000, 2]) {
        const bytes = new Uint8Array(100);
        assert.equal(read(pos, bytes), 100);
        assert.deepEqual(bytes, iso.bytes.slice(pos, pos + 100));
    }
    assert.equal(reads, 3);
    const short = localReader({ size: 100 }, () => new Uint8Array(50));
    assert.equal(short(0, new Uint8Array(20)), 0);
});

async function store(bytes, step) {
    const chunks = [];
    await storeChunks(chunk => chunks.push(chunk), async write => {
        for (let i = 0; i < bytes.length; i += step) {
            await write(bytes.subarray(i, i + step));
        }
    });
    return new Blob(chunks);
}

const disc = buildSyntheticIso({ player: true, gap: 2 * 1024 * 1024 });

test('compact storage keeps the file table, startup graphics and every game file intact', async () => {
    const gap = padding(checkedHeader(disc.bootBytes), table(disc.fstBytes));
    assert.equal(gap.start, disc.fstOffset + disc.fstSize);
    assert.equal(gap.end, disc.allFiles[0].offset);
    const original = await openImage(new Blob([disc.bytes]));
    for (const step of [1019, disc.bytes.length]) {
        const blob = await store(disc.bytes, step);
        assert.equal(blob.size, disc.bytes.length - gap.length);
        const compact = await openImage(blob, true);
        assert.equal(compact.files.size, original.files.size);
        for (const [name, file] of original.files) {
            const copy = compact.files.get(name.toUpperCase());
            assert.deepEqual(await copy.arrayBuffer(), await file.arrayBuffer(), name);
        }
    }
});

test('a short file, incomplete export or invalid directory cannot replace a good disc', async () => {
    await assert.rejects(store(disc.bytes.subarray(0, 2000), 113), /ends early/);
    await assert.rejects(store(disc.bytes.subarray(0, disc.fstOffset + disc.fstSize + 500), 4096), /ends early/);
    await assert.rejects(openImage(new Blob([disc.bytes.subarray(0, -1)])), /files are missing/);
    await assert.rejects(openImage(new Blob([iso.bytes])), /files are missing/);
    const empty = disc.bytes.slice();
    empty.fill(0, 0x2000, disc.fstOffset);
    await assert.rejects(openImage(new Blob([empty])), /graphics/);
    const invalid = disc.fstBytes.slice();
    new DataView(invalid.buffer).setUint32(16, 1);
    assert.throws(() => table(invalid), /file list/);
});

test('a failed replacement leaves the previous file selected and discards the new slot', async t => {
    const previous = 'a'.repeat(32) + '.compact';
    const slots = new Map([[previous, await store(disc.bytes, 8192)]]);
    const folder = {
        keys: () => slots.keys(),
        getFileHandle: async name => ({ getFile: async () => slots.get(name) }),
        removeEntry: async name => slots.delete(name),
    };
    const root = { getDirectoryHandle: async () => folder };
    const globals = {
        Worker: class {
            postMessage({ token }) {
                const name = token + '.compact';
                slots.set(name, new Blob([iso.bytes]));
                this.onmessage({ data: { type: 'done', name } });
            }
            terminate() {}
        },
        navigator: {
            storage: { getDirectory: async () => root },
            locks: { request: (key, options, task) => task() },
        },
        localStorage: { getItem: () => previous, setItem: () => assert.fail('unexpected commit') },
    };
    for (const [key, value] of Object.entries(globals)) {
        const old = Object.getOwnPropertyDescriptor(globalThis, key);
        Object.defineProperty(globalThis, key, { configurable: true, value });
        t.after(() => {
            if (old) Object.defineProperty(globalThis, key, old);
            else delete globalThis[key];
        });
    }
    const { importImage, storedImage } = await import('../disc/storage.js');
    await assert.rejects(importImage(new Blob([iso.bytes]), () => {}), /files are missing/);
    assert.deepEqual([...slots.keys()], [previous]);
    assert.ok((await storedImage()).files.has('files/data/title.bin'));
});
