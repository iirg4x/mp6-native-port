// Only the five contiguous visual spans of include/mp6_disc_art.def go
// into a player's local import. Never include either source executable.
import { readRange } from "./byte-source.js";

export const VISUALS_PATH = "sys/visuals-v1.bin";
export const VISUALS_SIZE = 119528;

export async function readVisuals(dol, rel) {
    const visuals = new Uint8Array(VISUALS_SIZE);
    let pos = 0;
    for (const [part, offset, size] of [
        [dol, 2202624, 8192],
        [dol, 2213088, 44992],
        [dol, 2260359, 2048],
        [dol, 2292752, 29976],
        [rel, 36608, 34320],
    ]) {
        if (!part || part.offset < 0 || offset + size > part.size) {
            throw new Error("Select a complete USA disc image or folder with sys/main.dol and files/dll/bootDll.rel.");
        }
        const data = await readRange(part.source, part.offset + offset, size);
        if (!data.some(b => b !== 0)) {
            throw new Error("Disc graphics are missing. Select a complete USA disc image or extracted folder.");
        }
        visuals.set(data, pos);
        pos += size;
    }
    return visuals;
}
