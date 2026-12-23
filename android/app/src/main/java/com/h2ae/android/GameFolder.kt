package com.h2ae.android

import java.io.File

/**
 * Turns what the system folder picker returns into a plain path the engine can read, and finds the game inside it.
 * The engine reads files directly (all-files access), so a picked folder must be converted to its filesystem path.
 */
internal object GameFolder {
    /** "primary:Games/H2" -> /storage/emulated/0/Games/H2; "1A2B-3C4D:Games" -> /storage/1A2B-3C4D/Games; null if it has no plain path. */
    fun pathFromTreeDocumentId(documentId: String, primaryRoot: String = "/storage/emulated/0"): String? {
        val colon = documentId.indexOf(':')
        if (colon <= 0) return null
        val volume = documentId.substring(0, colon)
        val rest = documentId.substring(colon + 1).trim('/')
        if (rest.split('/').any { it == ".." }) return null
        val root = when {
            volume.equals("primary", ignoreCase = true) -> primaryRoot
            Regex("[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}").matches(volume) -> "/storage/$volume"
            else -> return null                                      // home:, raw:, cloud providers ...: not a filesystem folder
        }
        return if (rest.isEmpty()) root else "$root/$rest"
    }

    /** The folder holding hitman2.exe: `dir` itself, or its only immediate subfolder that has it (people pick the parent). */
    fun findGameRoot(dir: File): File? {
        if (File(dir, "hitman2.exe").isFile) return dir
        val hits = dir.listFiles { f -> f.isDirectory && File(f, "hitman2.exe").isFile }.orEmpty()
        return hits.singleOrNull()
    }
}
