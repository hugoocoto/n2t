package org.n2t.android

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class WorkspaceNavigationTest {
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
