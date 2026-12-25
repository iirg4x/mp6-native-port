package com.mp6.game;

import java.io.File;

/** File cleanup shared by the content installer and build-specific activities. */
final class Mp6Files {
    private Mp6Files() {}

    static boolean deleteTree(File file) {
        if (!file.exists()) return true;
        try {
            /* File.listFiles() follows directory symlinks. Never let
             * transactional cleanup walk through one into an unrelated tree. */
            if (java.nio.file.Files.isSymbolicLink(file.toPath())) return false;
        } catch (RuntimeException ignored) {
            return false; /* cannot prove the target is safe to recurse */
        }
        File[] children = file.listFiles();
        if (children != null) for (File child : children) if (!deleteTree(child)) return false;
        return file.delete();
    }
}
