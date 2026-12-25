import { test, assertEqual } from "./tiny-test.js";
import { fetchLatestEngineRelease } from "../js/github-release.js";

test("an engine download never picks the browser archive as the PC build", async () => {
    const previous = globalThis.fetch;
    const web = "starlit-party-v0.6.0-abc1234-web.zip";
    const windows = "starlit-party-v0.6.0-abc1234-win-x64.zip";
    const android = "starlit-party-v0.6.0-abc1234-android-arm64.apk";
    const release = { tag_name: "v0.6.0", assets: [web, android, windows].map(name => ({ name })) };
    try {
        globalThis.fetch = async () => ({ ok: true, json: async () => release });
        assertEqual((await fetchLatestEngineRelease("win")).asset.name, windows);
        assertEqual((await fetchLatestEngineRelease("android")).asset.name, android);
        release.assets.pop();
        assertEqual((await fetchLatestEngineRelease("win")).reason, "no-asset");
    } finally {
        globalThis.fetch = previous;
    }
});
