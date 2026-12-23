package com.h2ae.android

import org.junit.Assert.*
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class GameFolderTest {
    @get:Rule val tmp = TemporaryFolder()

    @Test fun primaryStorageFolders() {
        assertEquals("/storage/emulated/0/h2androidevolved", GameFolder.pathFromTreeDocumentId("primary:h2androidevolved"))
        assertEquals("/storage/emulated/0/Games/Hitman 2", GameFolder.pathFromTreeDocumentId("primary:Games/Hitman 2/"))
        assertEquals("/storage/emulated/0", GameFolder.pathFromTreeDocumentId("primary:"))
    }
    @Test fun sdCardFolders() {
        assertEquals("/storage/1A2B-3C4D/Juegos/H2", GameFolder.pathFromTreeDocumentId("1A2B-3C4D:Juegos/H2"))
    }
    @Test fun rejectsWhatIsNotAFilesystemFolder() {
        assertNull(GameFolder.pathFromTreeDocumentId("home:Documents"))
        assertNull(GameFolder.pathFromTreeDocumentId("msf:1234"))
        assertNull(GameFolder.pathFromTreeDocumentId("nocolon"))
        assertNull(GameFolder.pathFromTreeDocumentId("primary:../../data"))
    }
    @Test fun findsTheGameInThePickedFolderOrItsOnlyChild() {
        val direct = tmp.newFolder("direct"); java.io.File(direct, "hitman2.exe").writeText("x")
        assertEquals(direct, GameFolder.findGameRoot(direct))
        val parent = tmp.newFolder("parent"); val child = java.io.File(parent, "Hitman 2 Silent Assassin").apply { mkdirs() }
        java.io.File(child, "hitman2.exe").writeText("x")
        assertEquals(child, GameFolder.findGameRoot(parent))
    }
    @Test fun doesNotGuessWhenAmbiguousOrAbsent() {
        val parent = tmp.newFolder("two")
        for (n in listOf("a", "b")) java.io.File(parent, n).apply { mkdirs() }.let { java.io.File(it, "hitman2.exe").writeText("x") }
        assertNull(GameFolder.findGameRoot(parent))
        assertNull(GameFolder.findGameRoot(tmp.newFolder("empty")))
    }
}
