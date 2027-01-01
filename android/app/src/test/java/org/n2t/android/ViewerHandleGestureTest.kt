package org.n2t.android

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ViewerHandleGestureTest {
    private val origin = Cursor(0f, 0f)
    private fun gesture() = ViewerHandleGesture(origin, 2f, 10, 500L)

    @Test fun eachDirectionArmsAtItsExactDistance() {
        val directions = listOf(
            Triple(ViewerHandleAction.PREVIOUS, Cursor(-79.5f, 0f), Cursor(-80f, 0f)),
            Triple(ViewerHandleAction.NEXT, Cursor(79.5f, 0f), Cursor(80f, 0f)),
            Triple(ViewerHandleAction.OVERVIEW, Cursor(0f, -71.5f), Cursor(0f, -72f)),
            Triple(ViewerHandleAction.TREE, Cursor(0f, 47.5f), Cursor(0f, 48f)),
        )
        for ((action, below, exact) in directions) {
            assertNull(action.name, gesture().up(below, 100))
            val preview = gesture()
            preview.move(below)
            assertNull(action.name, preview.armed)
            preview.move(exact)
            assertEquals(action.name, action, preview.armed)
            assertEquals(action, preview.up(exact, 100))
            assertNull(preview.armed)
            assertNull(preview.up(exact, 101))
            assertEquals(action, gesture().up(exact, 100))
        }
    }

    @Test fun previewDisarmsBelowItsRetentionThresholdAndRequiresFullTravelToRearm() {
        val gesture = gesture()
        assertNull(gesture.armed)
        assertTrue(gesture.canHold)
        gesture.move(Cursor(-80f, 0f))
        assertEquals(ViewerHandleAction.PREVIOUS, gesture.armed)
        assertFalse(gesture.canHold)
        gesture.hold(500)
        assertEquals(ViewerHandleAction.PREVIOUS, gesture.armed)
        gesture.move(Cursor(-60f, 0f))
        assertEquals(ViewerHandleAction.PREVIOUS, gesture.armed)
        gesture.move(Cursor(-59.5f, 0f))
        assertNull(gesture.armed)
        gesture.move(Cursor(-60f, 0f))
        assertNull(gesture.armed)
        gesture.move(Cursor(-80f, 0f))
        assertEquals(ViewerHandleAction.PREVIOUS, gesture.armed)
        gesture.move(Cursor(60f, 0f))
        assertNull(gesture.armed)
        assertEquals(ViewerHandleAction.NEXT, gesture.up(Cursor(80f, 0f), 600))
    }

    @Test fun exactDominanceRatioArmsAndDiagonalReleaseClearsEarlierPreview() {
        assertEquals(ViewerHandleAction.NEXT, gesture().up(Cursor(90f, 60f), 100))
        assertNull(gesture().up(Cursor(90f, 60.5f), 100))
        assertEquals(ViewerHandleAction.OVERVIEW, gesture().up(Cursor(60f, -90f), 100))
        assertNull(gesture().up(Cursor(60.5f, -90f), 100))

        val gesture = gesture()
        val diagonal = Cursor(90f, 90f)
        gesture.move(Cursor(90f, 0f))
        assertEquals(ViewerHandleAction.NEXT, gesture.armed)
        gesture.move(diagonal)
        assertNull(gesture.armed)
        gesture.move(Cursor(90f, 0f))
        assertNull(gesture.up(diagonal, 600))
    }

    @Test fun tapAtTouchSlopDispatchesOnceAndLeavingSlopRevokesTapAndHold() {
        val edge = Cursor(6f, 8f)
        val tap = gesture()
        tap.move(edge)
        assertTrue(tap.canHold)
        tap.hold(499)
        assertNull(tap.armed)
        assertEquals(ViewerHandleAction.TAP, tap.up(edge, 499))
        assertNull(tap.up(edge, 500))
        tap.hold(500)
        assertNull(tap.armed)

        val moved = gesture()
        moved.move(Cursor(6.5f, 8f))
        moved.move(origin)
        assertFalse(moved.canHold)
        moved.hold(500)
        assertNull(moved.armed)
        assertNull(moved.up(origin, 501))
    }

    @Test fun holdOnlyArmsAndReleaseCommitsOnceEvenAtTouchSlop() {
        val timer = gesture()
        timer.hold(499)
        assertNull(timer.armed)
        timer.hold(500)
        assertEquals(ViewerHandleAction.NEW_TAB, timer.armed)
        assertFalse(timer.canHold)
        val edge = Cursor(6f, 8f)
        timer.move(edge)
        assertEquals(ViewerHandleAction.NEW_TAB, timer.armed)
        assertEquals(ViewerHandleAction.NEW_TAB, timer.up(edge, 501))
        assertNull(timer.armed)
        assertNull(timer.up(edge, 502))
    }

    @Test fun releaseAtTimeoutBeforeTimerStillCommitsOnce() {
        val release = gesture()
        assertEquals(ViewerHandleAction.NEW_TAB, release.up(origin, 500))
        release.hold(501)
        assertNull(release.armed)
        assertNull(release.up(origin, 502))
    }

    @Test fun leavingSlopAfterHoldRevokesNewTabAndAllowsDirectionalRelease() {
        val moved = gesture()
        moved.hold(500)
        moved.move(Cursor(6.5f, 8f))
        assertNull(moved.armed)
        moved.move(origin)
        assertNull(moved.up(origin, 600))

        val swipe = gesture()
        swipe.hold(500)
        val down = Cursor(0f, 48f)
        swipe.move(down)
        assertEquals(ViewerHandleAction.TREE, swipe.armed)
        assertEquals(ViewerHandleAction.TREE, swipe.up(down, 600))

        val release = gesture()
        release.hold(500)
        assertEquals(ViewerHandleAction.PREVIOUS, release.up(Cursor(-80f, 0f), 600))
    }

    @Test fun unavailableGesturesNeverArmOrCommitAsTaps() {
        fun restricted() = ViewerHandleGesture(origin, 2f, 10, 500L, setOf(ViewerHandleAction.TREE))
        val swipe = restricted()
        val left = Cursor(-80f, 0f)
        swipe.move(left)
        assertNull(swipe.armed)
        assertNull(swipe.up(left, 100))

        val hold = restricted()
        hold.hold(500)
        assertNull(hold.armed)
        assertNull(hold.up(origin, 501))
        assertNull(restricted().up(origin, 500))
        assertEquals(ViewerHandleAction.TAP, restricted().up(origin, 499))
        assertEquals(ViewerHandleAction.TREE, restricted().up(Cursor(0f, 48f), 100))
    }

    @Test fun cancelClearsAnArmedPreviewAndRevokesAPendingHold() {
        val moved = gesture()
        val swipe = Cursor(0f, 48f)
        moved.move(swipe)
        assertEquals(ViewerHandleAction.TREE, moved.armed)
        moved.cancel()
        assertNull(moved.armed)
        moved.move(swipe)
        assertNull(moved.armed)
        assertNull(moved.up(swipe, 100))

        val stationary = gesture()
        stationary.cancel()
        stationary.cancel()
        assertFalse(stationary.canHold)
        stationary.hold(500)
        assertNull(stationary.armed)
        assertNull(stationary.up(origin, 100))

        val held = gesture()
        held.hold(500)
        held.cancel()
        assertNull(held.armed)
        assertNull(held.up(origin, 501))
    }
}
