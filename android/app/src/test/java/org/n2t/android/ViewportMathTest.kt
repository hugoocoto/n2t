package org.n2t.android

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotSame
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test

class ViewportMathTest {
    private val output = Output(1000, 800, ScalePreset.NORMAL.factor)

    @Test fun horizontalSwipeSwitchesOnceAfterDensityScaledTravel() {
        val left = TabSwipe(Cursor(200f, 50f), 2f)
        assertNull(left.update(Cursor(105f, 51f)))
        assertEquals('n', left.update(Cursor(104f, 73f)))
        assertNull(left.update(Cursor(10f, 50f)))
        assertNull(left.update(Cursor(400f, 50f)))
        val right = TabSwipe(Cursor(10f, 80f), 1f)
        assertEquals('p', right.update(Cursor(60f, 60f)))
    }

    @Test fun verticalOrDiagonalTravelCannotTurnIntoATabSwipe() {
        for (x in listOf(5f, 60f)) {
            val swipe = TabSwipe(Cursor(0f, 0f), 1f)
            assertNull(swipe.update(Cursor(x, -50f)))
            assertNull(swipe.update(Cursor(120f, 0f)))
        }
    }

    @Test fun fingerScrollIgnoresTapJitterThenKeepsFractionalStepsAndStopsEachMovedAxis() {
        val start = Cursor(20f, 60f)
        assertNull(scrollDelta(start, Cursor(23f, 64f), 2f, 5))
        val point = Cursor(20f, 44f)
        val first = requireNotNull(scrollDelta(start, point, 2f, 5))
        assertEquals(-0.25f, first.dy, 0f)
        assertEquals(64, first.stops)
        val next = requireNotNull(scrollDelta(point, Cursor(21f, 44f), 2f, 0))
        assertEquals(1f / 64f, next.dx, 0f)
        assertEquals(32, next.stops)
        assertEquals(96, requireNotNull(scrollDelta(start, Cursor(21f, 44f), 2f, 5)).stops)
        assertNull(scrollDelta(point, point, 2f, 0))
    }

    @Test fun directDragMovesWithOneFingerAndEndsOnRelease() {
        val gesture = RecordingGesture(directDrag = true)
        val start = Cursor(120f, 130f)
        val end = Cursor(190f, 170f)
        gesture.update(listOf(start))
        gesture.update(listOf(end))
        assertFalse(gesture.release(false, 2400f, 50))
        assertEquals(listOf(Pointer(start, PRESS, LEFT), Pointer(end, MOVE, LEFT),
            Pointer(end, RELEASE, LEFT)), gesture.events)
    }

    @Test fun trackpadScrollContinuesWithDecreasingFrameDeltasAndStopsBothAxes() {
        val cursor = Cursor(250f, 200f)
        val gesture = RecordingGesture(cursor)
        gesture.update(contacts.take(2))
        gesture.update(contacts.take(2).map { Cursor(it.x + 16f, it.y - 24f) })
        assertEquals(listOf(Scroll(cursor, 0.5f, -0.75f)), gesture.events)
        assertTrue(gesture.release(inTime = false, speed = 2400f, minimum = 50))
        assertTrue(gesture.flinging)
        assertEquals(1, gesture.events.size)

        // Cumulative offsets from release at successive animation frames.
        gesture.frame(18, -30, finished = false)
        gesture.frame(30, -50, finished = false)
        gesture.frame(37, -62, finished = false)
        gesture.frame(40, -67, finished = true)
        assertFalse(gesture.flinging)
        gesture.frame(41, -68, finished = true)
        gesture.cancel()

        assertEquals(listOf(
            Scroll(cursor, 0.5f, -0.75f),
            Scroll(cursor, 18f / 32f, -30f / 32f),
            Scroll(cursor, 12f / 32f, -20f / 32f),
            Scroll(cursor, 7f / 32f, -12f / 32f),
            Scroll(cursor, 3f / 32f, -5f / 32f),
            Scroll(cursor, 0f, 0f, STOP_X or STOP_Y),
        ), gesture.events)
    }

    @Test fun trackpadPinchOnlyZoomsEvenWhenTheFingersThenMoveTogether() {
        val gesture = RecordingGesture(Cursor(100f, 100f))
        fun pair(radius: Float, y: Float = 200f) = listOf(Cursor(250f - radius, y), Cursor(250f + radius, y))
        gesture.update(pair(40f))
        gesture.update(pair(44f))
        assertTrue(gesture.events.isEmpty())
        gesture.update(pair(80f))
        gesture.update(pair(80f, 220f))
        gesture.update(pair(200f))
        gesture.update(pair(20f))
        assertFalse(gesture.release(inTime = true, speed = 900f, minimum = 50))
        assertEquals(listOf(Zoom(2f), Zoom(2f, panY = 20f), Zoom(4f), Zoom()), gesture.events)
    }

    @Test fun trackpadScrollStaysScrollWhenTheSpanChanges() {
        val cursor = Cursor(250f, 200f)
        val gesture = RecordingGesture(cursor)
        gesture.update(listOf(Cursor(100f, 200f), Cursor(180f, 200f)))
        gesture.update(listOf(Cursor(124f, 200f), Cursor(220f, 200f)))
        gesture.update(listOf(Cursor(100f, 200f), Cursor(244f, 200f)))
        assertFalse(gesture.release(inTime = true, speed = 0f, minimum = 50))
        assertEquals(listOf(Scroll(cursor, 1f, 0f), Scroll(cursor, 0f, 0f, STOP_X)), gesture.events)
    }

    @Test fun cancellingFlingStopsOnlyTheUsedAxisAndIgnoresLaterFrames() {
        val cursor = Cursor(250f, 200f)
        val gesture = RecordingGesture(cursor)
        gesture.update(contacts.take(2))
        gesture.update(contacts.take(2).map { Cursor(it.x, it.y + 16f) })
        assertTrue(gesture.release(inTime = false, speed = 900f, minimum = 50))
        gesture.frame(0, 12, finished = false)
        gesture.cancel()
        assertFalse(gesture.flinging)
        gesture.frame(0, 20, finished = false)
        gesture.frame(0, 25, finished = true)
        gesture.cancel()

        assertEquals(listOf(
            Scroll(cursor, 0f, 0.5f),
            Scroll(cursor, 0f, 12f / 32f),
            Scroll(cursor, 0f, 0f, STOP_Y),
        ), gesture.events)
    }

    @Test fun scrollReleasedBelowMinimumSpeedStopsWithoutInertia() {
        val cursor = Cursor(250f, 200f)
        val gesture = RecordingGesture(cursor)
        gesture.update(contacts.take(2))
        gesture.update(contacts.take(2).map { Cursor(it.x + 16f, it.y) })
        assertFalse(gesture.release(inTime = false, speed = 49f, minimum = 50))
        assertFalse(gesture.flinging)
        gesture.frame(12, 0, finished = false)

        assertEquals(listOf(Scroll(cursor, 0.5f, 0f), Scroll(cursor, 0f, 0f, STOP_X)), gesture.events)
    }

    @Test fun longPressArmsSilentlyAndRightClicksOnLift() {
        val gesture = RecordingGesture()
        val anchor = contacts.first()
        gesture.update(listOf(anchor))
        assertTrue(gesture.arm())
        assertTrue(gesture.events.isEmpty())
        assertFalse(gesture.release(inTime = false, speed = 0f, minimum = 50))
        assertEquals(listOf(Pointer(anchor, PRESS, RIGHT), Pointer(anchor, RELEASE, RIGHT)), gesture.events)
    }

    @Test fun movingAnArmedLongPressStartsALeftDragAtTheAnchor() {
        val gesture = RecordingGesture()
        val anchor = contacts.first()
        val jitter = Cursor(anchor.x + 2f, anchor.y)
        val moved = Cursor(anchor.x + 16f, anchor.y)
        gesture.update(listOf(anchor))
        assertTrue(gesture.arm())
        gesture.update(listOf(jitter))
        assertTrue(gesture.events.isEmpty())
        gesture.update(listOf(moved))
        assertEquals(listOf(Pointer(anchor, PRESS, LEFT), Pointer(moved, MOVE, LEFT)), gesture.events)
        assertFalse(gesture.release(inTime = false, speed = 0f, minimum = 50))
        assertEquals(listOf(
            Pointer(anchor, PRESS, LEFT), Pointer(moved, MOVE, LEFT), Pointer(moved, RELEASE, LEFT),
        ), gesture.events)
    }

    @Test fun timedTwoAndThreeFingerTapsClickAtTheirCentroids() {
        for ((count, point, button) in listOf(
            Triple(2, Cursor(130f, 200f), RIGHT),
            Triple(3, Cursor(160f, 210f), MIDDLE),
        )) {
            val gesture = RecordingGesture()
            for (size in 1..count) gesture.update(contacts.take(size))
            assertTrue(gesture.events.isEmpty())
            assertFalse(gesture.release(inTime = true, speed = 0f, minimum = 50))
            assertEquals(listOf(Pointer(point, PRESS, button), Pointer(point, RELEASE, button)), gesture.events)
        }
    }

    @Test fun threeFingerHorizontalSwipesOnlySwitchTabsOnce() {
        for ((distance, suffix) in listOf(-64f to 'n', 64f to 'p')) {
            val gesture = RecordingGesture()
            for (size in 1..3) gesture.update(contacts.take(size))
            gesture.update(contacts.map { Cursor(it.x + distance, it.y) })
            gesture.update(contacts.map { Cursor(it.x + distance * 1.5f, it.y) })
            assertFalse(gesture.release(inTime = true, speed = 0f, minimum = 50))
            assertEquals(listOf(suffix), gesture.events)
        }
    }

    @Test fun threeFingerUpOpensOverviewOnceOnlyForAWorkspace() {
        val stamp = DesktopStamp(7, 4)
        for (desktop in listOf(stamp, null)) {
            val gesture = RecordingGesture(target = Fit(output, 500, 400, stamp = desktop))
            for (size in 1..3) gesture.update(contacts.take(size))
            gesture.update(contacts.map { Cursor(it.x, it.y - 47f) })
            assertTrue(gesture.events.isEmpty())
            gesture.update(contacts.map { Cursor(it.x, it.y - 48f) })
            assertEquals(listOfNotNull(desktop), gesture.events)
            gesture.update(contacts.map { Cursor(it.x, it.y - 80f) })
            gesture.update(contacts.map { Cursor(it.x + 64f, it.y) })
            assertFalse(gesture.release(inTime = true, speed = 0f, minimum = 50))
            assertEquals(listOfNotNull(desktop), gesture.events)
        }
    }

    @Test fun lateThirdFingerEndsCommittedInputWithoutSwitchingTabsOrOpeningOverview() {
        val target = Fit(output, 500, 400, stamp = DesktopStamp(7, 4))
        val cursor = output.center
        val moved = contacts.map { Cursor(it.x + 16f, it.y) }
        fun finish(gesture: RecordingGesture, points: List<Cursor>, up: Boolean) {
            val chord = points + contacts.drop(points.size)
            for (size in points.size + 1..3) gesture.update(chord.take(size))
            gesture.update(chord.map { if (up) Cursor(it.x, it.y - 64f) else Cursor(it.x + 64f, it.y) })
            assertFalse(gesture.release(inTime = true, speed = 900f, minimum = 50))
        }

        for (up in listOf(true, false)) {
            val scroll = RecordingGesture(cursor, target)
            scroll.update(contacts.take(2))
            scroll.update(moved.take(2))
            finish(scroll, moved.take(2), up)
            assertEquals(listOf(Scroll(cursor, 0.5f, 0f), Scroll(cursor, 0f, 0f, STOP_X)), scroll.events)

            val drag = RecordingGesture(target = target)
            drag.update(contacts.take(1))
            assertTrue(drag.arm())
            drag.update(moved.take(1))
            finish(drag, moved.take(1), up)
            assertEquals(listOf(Pointer(contacts.first(), PRESS, LEFT), Pointer(moved.first(), MOVE, LEFT),
                Pointer(moved.first(), RELEASE, LEFT)), drag.events)

            val pointer = RecordingGesture(cursor, target)
            pointer.update(contacts.take(1))
            pointer.update(moved.take(1))
            finish(pointer, moved.take(1), up)
            assertEquals(listOf(Pointer(Cursor(cursor.x + 16f, cursor.y), MOVE, 0)), pointer.events)

            val pan = RecordingGesture(target = target.withZoom(Zoom(2f)))
            pan.update(contacts.take(2))
            pan.update(moved.take(2))
            finish(pan, moved.take(2), up)
            assertEquals(listOf(Zoom(2f, panX = 16f)), pan.events)

            val pinch = RecordingGesture(cursor, target)
            val spread = listOf(Cursor(70f, 160f), Cursor(190f, 240f))
            pinch.update(contacts.take(2))
            pinch.update(spread)
            finish(pinch, spread, up)
            assertEquals(2f, (pinch.events.single() as Zoom).factor, 0.001f)
        }
    }

    @Test fun multiFingerLiftDoesNotClickAfterTimeoutOrTravelPastTapSlop() {
        val target = Fit(output, 500, 400, stamp = DesktopStamp(7, 4))
        for (count in 2..3) {
            val gesture = RecordingGesture(target = target)
            gesture.update(contacts.take(count))
            assertFalse(gesture.release(inTime = false, speed = 0f, minimum = 50))
            assertTrue(gesture.events.isEmpty())
        }

        for (movement in listOf(Cursor(20f, 0f), Cursor(0f, 64f))) {
            val gesture = RecordingGesture(target = target)
            gesture.update(contacts)
            gesture.update(contacts.map { Cursor(it.x + movement.x, it.y + movement.y) })
            assertFalse(gesture.release(inTime = true, speed = 0f, minimum = 50))
            assertTrue(gesture.events.isEmpty())
        }
    }

    @Test fun presetsRoundLogicalPixelsWithoutCollapsingSmallSurfaces() {
        assertEquals(ScalePreset.NATIVE, ScalePreset.defaultFor(1f))
        assertEquals(ScalePreset.NORMAL, ScalePreset.defaultFor(2f))
        assertEquals(ScalePreset.NORMAL, ScalePreset.defaultFor(3.5f))
        assertEquals(listOf(1.4f, 2f, 2.5f, 1f), ScalePreset.entries.map { it.factor })
        assertEquals(listOf(771, 540, 432, 1080), ScalePreset.entries.map {
            Output(1080, 1920, it.factor).width
        })
        assertEquals(400, output.height)
        assertEquals(1, Output(1, 1, ScalePreset.LARGE.factor).height)
    }

    @Test fun onlyResizeReplacesOutputEvenWhenLogicalDimensionsRoundToTheSameSize() {
        val frame = ViewerSurface.Viewport(output)
        val moved = frame.copy(zoom = Zoom(2f), cursor = Cursor(20f, 30f))
        assertNotSame(frame, moved)
        assertSame(frame.output, moved.output)
        val resized = Output(999, 800, 2f)
        assertEquals(output.width, resized.width)
        assertNotSame(frame.output, resized)
        assertFalse(Fit(output, 500, 400).matches(Fit(resized, 500, 400)))
    }

    @Test fun pinchKeepsTheRemotePointUnderTheMovingFingers() {
        val base = Fit(output, 500, 400)
        val start = Cursor(300f, 250f)
        val end = Cursor(400f, 280f)
        val fit = Fit(output, 500, 400, base.zoomAt(start, end, 2f))
        assertEquals(4f, fit.scale, 0f)
        assertEquals(base.x(start.x), fit.x(end.x), 0.001f)
        assertEquals(base.y(start.y), fit.y(end.y), 0.001f)
        assertEquals(Zoom(), fit.zoomAt(end, start, 0.01f))
        assertEquals(4f, fit.zoomAt(end, start, 10f).factor, 0f)
    }

    @Test fun panStopsAtEdgesAndCentersTheLetterboxedAxis() {
        val base = Fit(output, 500, 100, Zoom(2f))
        val zoom = base.zoomAt(output.center, Cursor(-2000f, 3000f), 1f)
        val fit = Fit(output, 500, 100, zoom)
        assertEquals(-1000f, fit.left, 0f)
        assertEquals(200f, fit.top, 0f)
        assertFalse(fit.contains(0f, 199f))
        assertTrue(fit.contains(0f, 200f))
        assertEquals(250f, fit.x(0f), 0f)
        assertEquals(499f, fit.x(2000f), 0f)
        assertEquals(0f, fit.y(-1f), 0f)
        assertEquals(99f, fit.y(800f), 0f)
    }

    @Test fun twoFingerTouchPanClampsAtTheEdgeAndKeepsTheLetterboxCentered() {
        val gesture = RecordingGesture(target = Fit(output, 500, 100, Zoom(2f)))
        gesture.update(listOf(Cursor(720f, 300f), Cursor(760f, 300f)))
        gesture.update(listOf(Cursor(20f, 580f), Cursor(60f, 580f)))
        val zoom = gesture.events.single() as Zoom
        val fit = Fit(output, 500, 100, zoom)
        assertEquals(2f, zoom.factor, 0f)
        assertEquals(-1000f, fit.left, 0f)
        assertEquals(200f, fit.top, 0f)
        assertFalse(gesture.release(inTime = true, speed = 0f, minimum = 50))
        assertEquals(listOf(zoom), gesture.events)
    }

    @Test fun pinchAfterClampedPanKeepsTheRemotePointUnderTheFingers() {
        val target = Fit(Output(1000, 1000, 1f), 1000, 1000, Zoom(2f))
        val gesture = RecordingGesture(target = target)
        val center = Cursor(600f, 500f)
        gesture.update(listOf(Cursor(140f, center.y), Cursor(260f, center.y)))
        gesture.update(listOf(Cursor(740f, center.y), Cursor(860f, center.y)))
        gesture.update(listOf(Cursor(540f, center.y), Cursor(660f, center.y)))
        val before = target.withZoom(gesture.events.last() as Zoom)

        gesture.update(listOf(Cursor(528f, center.y), Cursor(672f, center.y)))
        val after = target.withZoom(gesture.events.last() as Zoom)
        assertEquals(2.4f, after.zoom.factor, 0.001f)
        assertEquals(before.x(center.x), after.x(center.x), 0.001f)
        assertEquals(before.y(center.y), after.y(center.y), 0.001f)
    }

    @Test fun cursorStaysInTheVisibleImageAtEveryZoom() {
        val base = Fit(output, 200, 400)
        assertEquals(Cursor(300f, 799f), base.clamp(Cursor(-50f, 900f)))
        assertEquals(Cursor(699f, 0f), base.clamp(Cursor(950f, -1f)))
        val zoomed = Fit(output, 200, 400, Zoom(3f))
        assertEquals(Cursor(999f, 0f), zoomed.clamp(Cursor(1600f, -100f)))
        assertEquals(output.center, zoomed.clamp(output.center))
    }

    @Test fun staleTargetsCannotInheritGestures() {
        val fit = Fit(output, 500, 400, stamp = DesktopStamp(1, 2))
        assertTrue(fit.matches(Fit(output, 500, 400, Zoom(2f), DesktopStamp(1, 2))))
        assertFalse(fit.matches(Fit(output, 500, 400, stamp = DesktopStamp(2, 2))))
        assertFalse(fit.matches(Fit(output, 500, 400, stamp = DesktopStamp(1, 3))))
        assertFalse(fit.matches(null))
        assertFalse(Fit(output, 500, 400, root = 1).matches(Fit(output, 500, 400, root = 2)))
    }

    @Test fun pasteNormalizesMixedLineEndingsWithoutChangingOtherCharacters() {
        assertEquals("a\n\nb\nc\t ", normalizePaste("a\r\n\rb\nc\t "))
    }

    @Test fun retryOnlyAnEstablishedLostConnectionThreeTimes() {
        assertEquals(listOf(null, 1000L, 2000L, 4000L, null), (-1..3).map {
            reconnectDelayMillis(it, "Connection lost", true)
        })
        assertNull(reconnectDelayMillis(0, "Connection lost", false))
        for (reason in listOf("Disconnected", "SSH authentication failed.",
                "SSH host key does not match the saved fingerprint.", "Unable to establish a secure connection",
                "Cannot reach the SSH host. Check the address, port and network.", "Connection lost!"))
            assertNull(reconnectDelayMillis(0, reason, true))
    }

    private class RecordingGesture(
        cursor: Cursor? = null,
        target: Fit = Fit(Output(500, 400, 1f), 500, 400),
        directDrag: Boolean = false
    ) : ViewerGesture(target, cursor, 1f, 5, directDrag) {
        val events = mutableListOf<Any>()

        override fun pointer(point: Cursor, action: Int, button: Int): Boolean {
            events.add(Pointer(point, action, button))
            return true
        }

        override fun scroll(point: Cursor, dx: Float, dy: Float, stops: Int) {
            events.add(Scroll(point, dx, dy, stops))
        }

        override fun transform(zoom: Zoom) {
            events.add(zoom)
        }

        override fun switchTab(suffix: Char) {
            events.add(suffix)
        }

        override fun openOverview(stamp: DesktopStamp) {
            events.add(stamp)
        }
    }

    private data class Pointer(val point: Cursor, val action: Int, val button: Int)
    private data class Scroll(val point: Cursor, val dx: Float, val dy: Float, val stops: Int = 0)

    private companion object {
        val contacts = listOf(Cursor(100f, 180f), Cursor(160f, 220f), Cursor(220f, 230f))
        const val MOVE = 0
        const val PRESS = 1
        const val RELEASE = 2
        const val LEFT = 1
        const val MIDDLE = 2
        const val RIGHT = 3
        const val STOP_X = 32
        const val STOP_Y = 64
    }
}
