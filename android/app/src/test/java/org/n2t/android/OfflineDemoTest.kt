package org.n2t.android

import org.junit.Assert.*
import org.junit.Test

class OfflineDemoTest {
    private val demo = OfflineDemo()
    private val output = Output(480, 800, 1f)
    private val scene = Scene()
    private val terminal = demo.groups.tabs.first().key
    private val graphics = demo.groups.tabs.last().key

    private fun draw(): ByteArray {
        demo.draw(scene, output, checkNotNull(demo.state.selected))
        assertTrue(demo.state.matches(scene.desktopStamp))
        return scene.committedCommands(1).single()
    }

    @Test fun demoUsesRealSceneAndRetainsOnlyLocalTerminalStateAcrossSwitches() {
        assertEquals(listOf("Terminal", "Graphics"), demo.state.sessions.map { it.name })
        assertEquals(terminal, demo.state.selected)
        val originalTerminal = draw()
        val initial = scene.desktopStamp
        demo.edit(0, "helx")
        demo.edit(1, "p")
        demo.key(40, 0)
        assertTrue("echo hello" in draw().decodeToString())
        demo.edit(0, "ls\necho hello\n")
        val typed = draw()
        assertTrue("Documents" in typed.decodeToString())
        assertEquals(initial, scene.desktopStamp)
        assertTrue(demo.command(MobileAction.OPEN, graphics, "", 0))
        assertFalse(demo.state.matches(initial))
        val original = draw()
        demo.pointer(output, 300f, 115f, 1, 1)
        val recolored = draw()
        assertFalse(original.contentEquals(recolored))
        demo.pointer(output, 140f, 250f, 1, 0)
        assertFalse(recolored.contentEquals(draw()))
        assertTrue(demo.command(MobileAction.OPEN, terminal, "", 0))
        assertArrayEquals(typed, draw())
        assertFalse(demo.state.matches(initial))
        val fresh = OfflineDemo()
        val freshScene = Scene()
        fresh.draw(freshScene, output, terminal)
        assertArrayEquals(originalTerminal, freshScene.committedCommands(1).single())
        assertEquals(terminal, fresh.state.selected)
    }

    @Test fun commandsStayWithinTheInMemoryWorkspace() {
        assertFalse(demo.command(MobileAction.OPEN, MobileKey(17, "a".repeat(32)), "", 0))
        demo.groups.move(terminal, "Local")
        assertTrue(demo.command(MobileAction.OPEN, graphics, "", 1))
        assertTrue(demo.readOnly)
        assertTrue(demo.command(MobileAction.CLOSE, graphics, "", 0))
        assertFalse(demo.readOnly)
        assertEquals(terminal, demo.state.selected)
        assertTrue(demo.command(MobileAction.DETACH, terminal, "", 0))
        assertNull(demo.state.selected)
        assertTrue(demo.command(MobileAction.OPEN, terminal, "", 0))
        assertTrue(demo.command(MobileAction.CLOSE, terminal, "", 0))
        assertTrue(demo.state.sessions.single { it.key == terminal }.persistent)
        assertTrue(demo.command(MobileAction.NEW, null, "", 0))
        assertNotEquals(terminal, demo.state.selected)
        assertEquals("Local", demo.groups.group(terminal))
        assertTrue(OfflineDemo().groups.names.isEmpty())
    }

    @Test fun oversizedEditLeavesTheExistingPromptIntact() {
        assertTrue(demo.edit(0, "helx"))
        assertFalse(demo.edit(1, "a".repeat(256)))
        assertTrue(demo.edit(1, "p"))
        demo.key(40, 0)
        assertTrue("echo hello" in draw().decodeToString())
    }
}
