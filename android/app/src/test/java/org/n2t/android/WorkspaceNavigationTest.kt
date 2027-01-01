package org.n2t.android

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class WorkspaceNavigationTest {
    @Test fun sessionDetailsHideIdsAndOnlyCountMultipleViewers() {
        val key = MobileKey(42, "a".repeat(32))
        val session = MobileSession(key, "Editor", "vim", true, 1, 1, 0)
        fun row(viewers: Long) = session.copy(viewers = viewers).workspaceRow(null, "", active = true, readOnly = true)
        assertEquals("vim · Persistent · Read only", row(0).detail)
        assertEquals("vim · Persistent · Read only", row(1).detail)
        assertEquals("vim · Persistent · Read only · 2 viewing", row(2).detail)
        assertEquals("", session.copy(program = "", persistent = false).workspaceRow(null, "", false, false).detail)
    }

    @Test fun previousStopsAtFirstAndNextMovesOneTabAtATime() {
        assertNull(workspaceStep(0, 3, -1))
        assertEquals(0, workspaceStep(1, 3, -1))
        assertEquals(1, workspaceStep(0, 3, 1))
        assertEquals(2, workspaceStep(1, 3, 1))
        assertEquals("2 of 3", tabAnnouncement(1, 3))
    }

    @Test fun lastTabLeadsToHubEvenWithOnlyOneTab() {
        for (count in listOf(1, 3)) {
            assertEquals(count, workspaceStep(count - 1, count, 1))
            assertEquals("$count of $count · Hub →", tabAnnouncement(count - 1, count))
        }
        assertNull(workspaceStep(0, 1, -1))
    }

    @Test fun missingOrRemovedSelectionHasNoDestination() {
        for (index in listOf(-1, 2)) {
            assertNull(workspaceStep(index, 2, 1))
            assertNull(workspaceStep(index, 2, -1))
            assertEquals("", tabAnnouncement(index, 2))
        }
        assertNull(workspaceStep(-1, 0, 1))
    }
}
