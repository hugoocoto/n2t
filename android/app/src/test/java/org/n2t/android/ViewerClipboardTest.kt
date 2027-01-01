package org.n2t.android

import org.junit.Assert.assertEquals
import org.junit.Test

class ViewerClipboardTest {
    private val target = ClipboardTarget(Any(), Any(), Any(), root = 0, epoch = 5)
    private val selection = "猫\n🚀"
    private val update = ClipboardUpdate(target, selection.toByteArray(Charsets.UTF_8))
    private val writes = mutableListOf<String>()

    @Test fun focusedWriterReceivesStandardUtf8IncludingEmoji() {
        update.deliver(target.copy(), focused = true, readOnly = false) { writes.add(it) }
        assertEquals(listOf(selection), writes)
    }

    @Test fun focusLossEvenWithRegainAndReadOnlyChangesDropQueuedText() {
        update.deliver(target, focused = false, readOnly = false) { writes.add(it) }
        update.deliver(target.copy(focus = Any()), true, false) { writes.add(it) }
        update.deliver(target, focused = true, readOnly = true) { writes.add(it) }
        update.deliver(target.copy(writer = Any()), true, false) { writes.add(it) }
        assertEquals(emptyList<String>(), writes)
    }

    @Test fun tabSwitchDisconnectAndReconnectDropQueuedText() {
        update.deliver(target.copy(epoch = 6), true, false) { writes.add(it) }
        update.deliver(null, true, false) { writes.add(it) }
        update.deliver(target.copy(connection = Any()), true, false) { writes.add(it) }
        assertEquals(emptyList<String>(), writes)
    }

    @Test fun standaloneRootReplacementAndIdReuseDropQueuedText() {
        val root = target.copy(root = 3)
        val queued = ClipboardUpdate(root, selection.toByteArray())
        queued.deliver(root.copy(root = 4), true, false) { writes.add(it) }
        queued.deliver(root.copy(epoch = 6), true, false) { writes.add(it) }
        queued.deliver(root, true, false) { writes.add(it) }
        assertEquals(listOf(selection), writes)
    }

    @Test fun deniedClipboardWriteDoesNotPreventTheNextUpdate() {
        update.deliver(target, true, false) { throw SecurityException() }
        update.deliver(target, true, false) { writes.add(it) }
        assertEquals(listOf(selection), writes)
    }
}
