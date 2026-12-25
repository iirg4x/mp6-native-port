// Run the shipped pre-js with controllable IndexedDB completion times.
import { readFileSync } from "node:fs";
import { runInNewContext } from "node:vm";
import { strict as assert } from "node:assert";
import { test } from "./tiny-test.js";

const script = readFileSync(new URL("../../pwa/content.js", import.meta.url), "utf8");
const config = "/mp6/mp6_config.json";
const settle = () => new Promise((resolve) => setImmediate(resolve));

function launch({ savedConfig, mountError, node = false } = {}) {
    const files = new Map(), requests = [], events = {}, status = [];
    const Module = { mp6SaveStatus: (value) => status.push(value) };
    const on = (event, fn) => { events[event] = fn; };
    const document = { hidden: false, addEventListener: on };
    let starting = 0, interval, throwNext = false;
    const FS = {
        mkdirTree() {},
        mount() { if (mountError) throw mountError; },
        readdir: () => [],
        analyzePath: (path) => ({ exists: files.has(path) }),
        writeFile: (path, value) => files.set(path, value),
        syncfs(read, done) {
            if (throwNext) {
                throwNext = false;
                throw Error("storage unavailable");
            }
            requests.push({ read, done, snapshot: new Map(files) });
        },
    };
    runInNewContext(script, {
        Module, FS, ENV: {}, IDBFS: {}, ENVIRONMENT_IS_NODE: node, document,
        console: { warn() {}, error() {} }, addEventListener: on,
        addRunDependency: () => ++starting, removeRunDependency: () => --starting,
        setInterval(fn, ms) { assert.equal(ms, 5000); interval = fn; },
    });
    for (const run of Module.preRun) run();
    return {
        files, Module, requests, status,
        starting: () => starting,
        tick() { interval?.(); },
        visible(visible) { document.hidden = !visible; events.visibilitychange?.(); },
        leave() { events.pagehide?.(); },
        throwOnWrite() { throwNext = true; },
        async finish(read, error) {
            const request = requests.shift();
            assert.ok(request, read ? "missing read" : "missing write");
            assert.equal(request.read, read);
            if (read && savedConfig) files.set(config, savedConfig);
            request.done(error);
            await settle();
            return request.snapshot;
        },
    };
}

test("PWA saves: do not write during a slow load, preserve an existing config", async () => {
    const savedConfig = '{"enhancements.sfx_voices":16}';
    const app = launch({ savedConfig });
    assert.equal(app.starting(), 1);
    app.tick();
    app.visible(false);
    app.leave();
    assert.equal(app.requests.length, 1);
    await app.finish(true);
    assert.equal(app.starting(), 0);
    assert.equal(app.files.get(config), savedConfig);
    app.visible(true);
    assert.equal(app.requests.length, 0);
    app.tick();
    assert.equal((await app.finish(false)).get(config), savedConfig);
});

test("PWA saves: show FPS only after the player opts in", async () => {
    const app = launch();
    await app.finish(true);
    assert.equal(JSON.parse(app.files.get(config))["video.show_fps"], false);
    const returning = launch({ savedConfig: '{"video.show_fps":true}' });
    await returning.finish(true);
    assert.equal(JSON.parse(returning.files.get(config))["video.show_fps"], true);
});

test("PWA saves: hide during a write queues one fresh snapshot for the latest changes", async () => {
    const app = launch();
    await app.finish(true);
    assert.equal(JSON.parse(app.files.get(config))["enhancements.sfx_voices"], 32);
    app.files.set("card", "turn 1");
    app.tick();
    app.files.set("card", "turn 2");
    app.visible(false);
    app.leave();
    app.tick();
    assert.equal(app.requests.length, 1);
    assert.equal((await app.finish(false)).get("card"), "turn 1");
    assert.equal(app.requests.length, 1);
    assert.equal((await app.finish(false)).get("card"), "turn 2");
    assert.equal(app.requests.length, 0);
});

test("PWA saves: an update waits for the last write, even on a slow device", async () => {
    const app = launch();
    await app.finish(true);
    app.tick();
    let result;
    const updating = app.Module.mp6FlushSaves().then((ok) => { result = ok; });
    await app.finish(false);
    assert.equal(result, undefined);
    app.tick(); // a slow write must not keep an update waiting forever
    await app.finish(false);
    assert.equal(result, true);
    assert.equal(app.requests.length, 0);
    await updating;
});

test("PWA saves: a failed load never writes an empty session back to storage", async () => {
    for (const mountError of [null, Error("cannot mount")]) {
        const app = launch({ mountError });
        if (!mountError) await app.finish(true, Error("cannot read"));
        await settle();
        assert.equal(app.starting(), 0);
        assert.equal(app.status.at(-1), "read");
        app.tick();
        app.leave();
        app.visible(false);
        assert.equal(await app.Module.mp6FlushSaves(), false);
        assert.equal(app.requests.length, 0);
    }
});

test("PWA saves: surface a failed write and clear the notice after a successful retry", async () => {
    const app = launch();
    await app.finish(true);
    const update = app.Module.mp6FlushSaves();
    await app.finish(false, Error("out of space"));
    assert.equal(await update, false);
    assert.equal(app.status.at(-1), "write");
    app.throwOnWrite();
    assert.equal(await app.Module.mp6FlushSaves(), false);
    app.tick();
    await app.finish(false);
    assert.equal(app.status.at(-1), "");
    assert.equal(app.requests.length, 0);
});

test("PWA saves: the Node build never mounts browser storage", async () => {
    const app = launch({ node: true });
    assert.equal(app.starting(), 0);
    assert.equal(app.requests.length, 0);
    assert.equal(app.Module.mp6FlushSaves, undefined);
});
