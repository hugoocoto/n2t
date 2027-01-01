package org.n2t.android

import kotlin.math.abs
import kotlin.math.hypot

internal enum class ViewerHandleAction { TAP, NEXT, PREVIOUS, OVERVIEW, TREE, NEW_TAB }

// One pointer from DOWN to UP. Only up returns an action to dispatch.
internal class ViewerHandleGesture(private val start: Cursor, private val density: Float,
                                  private val slop: Int, private val holdMillis: Long,
                                  private val actions: Collection<ViewerHandleAction> = ViewerHandleAction.entries) {
    private var finished = false
    var canHold = true
        private set
    var armed: ViewerHandleAction? = null
        private set

    fun move(point: Cursor) {
        if (finished) return
        val dx = point.x - start.x
        val dy = point.y - start.y
        if (hypot(dx, dy) <= slop) {
            if (armed != ViewerHandleAction.NEW_TAB) armed = null
            return
        }
        canHold = false
        val x = abs(dx)
        val y = abs(dy)
        armed = when {
            x >= 1.5f * y -> {
                val tab = if (dx < 0) ViewerHandleAction.PREVIOUS else ViewerHandleAction.NEXT
                arm(tab, x, 40f)
            }
            y >= 1.5f * x && dy < 0 -> arm(ViewerHandleAction.OVERVIEW, y, 36f)
            y >= 1.5f * x -> arm(ViewerHandleAction.TREE, y, 24f)
            else -> null
        }
    }

    private fun arm(action: ViewerHandleAction, travel: Float, dp: Float): ViewerHandleAction? {
        val threshold = if (armed == action) dp * 0.75f else dp
        return action.takeIf { action in actions && travel >= threshold * density }
    }

    fun hold(elapsedMillis: Long) {
        if (!canHold || elapsedMillis < holdMillis) return
        canHold = false
        armed = ViewerHandleAction.NEW_TAB.takeIf { it in actions }
    }

    fun up(point: Cursor, elapsedMillis: Long): ViewerHandleAction? {
        move(point)
        hold(elapsedMillis)
        val action = if (canHold) ViewerHandleAction.TAP else armed
        cancel()
        return action
    }

    fun cancel() {
        finished = true
        canHold = false
        armed = null
    }
}
