// Mirrors the native disc importer. Paths are relative to files/.
// Skip empty placeholders and version control metadata that are absent
// in some extracted folders. The packager handles sys/ separately.
const EXACT_MATCHES = new Set(["opening.bnr", "sound/MP6_SND.msm", "sound/MP6_Str.pdt"]);
const PREFIX_MATCHES = ["data", "mess", "mic", "movie"];

/** Mirrors content_import.cpp's path_has_prefix(). */
export function pathHasPrefix(path, prefix) {
    if (!path.startsWith(prefix)) return false;
    const next = path.charAt(prefix.length);
    return next === "" || next === "/";
}

/**
 * Mirrors content_import.cpp's wanted_file(). `rel` is a files/-relative
 * POSIX path, e.g. "data/title.bin", "sound/MP6_SND.msm", "dll/bootDll.rel".
 */
export function wantedFile(rel) {
    if (rel.endsWith("/dummy") || rel.includes("/CVS/")) return false;
    if (EXACT_MATCHES.has(rel)) return true;
    return PREFIX_MATCHES.some((prefix) => pathHasPrefix(rel, prefix));
}

/** Filters a list of {path, ...} objects (e.g. parseFst()'s `files`) down to the wanted set. */
export function filterWanted(files) {
    return files.filter((f) => wantedFile(f.path));
}
