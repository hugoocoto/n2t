package org.n2t.android

import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.width
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.hapticfeedback.HapticFeedback
import androidx.compose.ui.hapticfeedback.HapticFeedbackType
import androidx.compose.ui.platform.LocalHapticFeedback
import androidx.compose.ui.platform.LocalWindowInfo
import androidx.compose.ui.platform.WindowInfo
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.SemanticsActions
import androidx.compose.ui.test.*
import androidx.compose.ui.test.junit4.createComposeRule
import androidx.compose.ui.unit.dp
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test

class ViewerChromeTest {
    @get:Rule val compose = createComposeRule()

    private val state = mutableStateOf(ViewerChromeState(DesktopStamp(1, 1), imeVisible = false))
    private val focused = mutableStateOf(true)
    private val actions = mutableListOf<ViewerAction>()
    private val pulses = mutableListOf<HapticFeedbackType>()

    private fun show() {
        val window = object : WindowInfo {
            override val isWindowFocused get() = focused.value
        }
        val feedback = object : HapticFeedback {
            override fun performHapticFeedback(hapticFeedbackType: HapticFeedbackType) {
                pulses.add(hapticFeedbackType)
            }
        }
        compose.setContent {
            CompositionLocalProvider(LocalHapticFeedback provides feedback, LocalWindowInfo provides window) {
                DarkMirrorTheme {
                    Box(Modifier.width(320.dp)) {
                        ViewerChrome(state.value, { actions.add(it) }) {
                            Box(Modifier.fillMaxSize().testTag("viewer"))
                        }
                    }
                }
            }
        }
    }

    private fun SemanticsNodeInteraction.targetBounds() = assertIsDisplayed()
        .assertWidthIsAtLeast(48.dp).assertHeightIsAtLeast(48.dp).fetchSemanticsNode().boundsInRoot

    @Test fun backToHostsStaysAtTopLeftAboveTheKeyboardDock() {
        val status = "Connecting to a remote terminal session"
        state.value = state.value.copy(status = status)
        show()
        val back = compose.onNodeWithContentDescription("Back to Hosts")
        val bounds = back.assertIsDisplayed().assertWidthIsEqualTo(48.dp).assertHeightIsEqualTo(48.dp)
            .fetchSemanticsNode().boundsInRoot
        val viewer = compose.onNodeWithTag("viewer").fetchSemanticsNode().boundsInRoot
        assertTrue(bounds.right < viewer.center.x && bounds.bottom < viewer.center.y)
        assertTrue(bounds.right < compose.onNodeWithText(status).fetchSemanticsNode().boundsInRoot.left)
        compose.runOnIdle { state.value = state.value.copy(imeVisible = true) }
        compose.onNodeWithContentDescription("Hide keyboard").assertIsDisplayed()
        assertEquals(bounds, back.targetBounds())
        back.performTouchInput { click() }
        compose.runOnIdle { assertEquals(listOf(ViewerCommand.Disconnect), actions) }
    }

    @Test fun standaloneBackButtonDisconnects() {
        compose.setContent {
            DarkMirrorTheme {
                ViewerChrome(state.value.copy(workspace = false), { actions.add(it) },
                    backDescription = "Back to Standalone sessions")
            }
        }
        compose.onNodeWithContentDescription("Back to Hosts").assertDoesNotExist()
        compose.onNodeWithContentDescription("Back to Standalone sessions").assertIsDisplayed().performClick()
        compose.runOnIdle { assertEquals(listOf(ViewerCommand.Disconnect), actions) }
    }

    @Test fun showKeyboardBesideControlsRequiresAFocusedWritableTarget() {
        show()
        val keyboard = compose.onNodeWithContentDescription("Show keyboard")
        val pill = compose.onNodeWithText("Controls").targetBounds()
        val button = keyboard.targetBounds()
        assertTrue(pill.right <= button.left)
        assertEquals(pill.center.y, button.center.y, 1f)
        keyboard.assertIsEnabled().performTouchInput { click() }
        compose.runOnIdle { assertEquals(listOf(ViewerCommand.Keyboard), actions) }
        val ready = state.value
        for (blocked in listOf(ready.copy(ready = false), ready.copy(readOnly = true), ready.copy(stamp = null))) {
            compose.runOnIdle { state.value = blocked }
            keyboard.assertIsNotEnabled().performTouchInput { click() }
        }
        compose.runOnIdle { state.value = ready.copy(workspace = false, stamp = null) }
        keyboard.assertIsEnabled().performTouchInput { click() }
        compose.runOnIdle { focused.value = false }
        keyboard.assertIsNotEnabled().performTouchInput { click() }
        compose.runOnIdle { assertEquals(listOf(ViewerCommand.Keyboard, ViewerCommand.Keyboard), actions) }
    }

    @Test fun dockCyclesWithoutMovingControlsOrResizingTheViewer() {
        state.value = state.value.copy(imeVisible = true)
        show()
        compose.onNodeWithContentDescription("Show keyboard").assertDoesNotExist()
        val ctrl = compose.onNodeWithText("Ctrl")
        val hide = compose.onNodeWithContentDescription("Hide keyboard")
        fun bounds(next: String) = listOf(ctrl.targetBounds(), compose.onNodeWithContentDescription(next).targetBounds(),
            hide.targetBounds(), compose.onNodeWithTag("viewer").fetchSemanticsNode().boundsInRoot)
        val original = bounds("Arrows")
        val (toggle, switch, close, viewer) = original
        assertTrue(toggle.right <= switch.left && switch.right <= close.left)
        fun checkRow(key: SemanticsNodeInteraction) {
            val rect = key.targetBounds()
            assertEquals(viewer.bottom, rect.top, 1f)
            assertEquals(toggle.bottom, rect.bottom, 1f)
        }
        checkRow(ctrl)
        checkRow(compose.onNodeWithContentDescription("Arrows"))
        checkRow(hide)
        val esc = compose.onNodeWithText("Esc")
        val start = esc.getUnclippedBoundsInRoot().left
        checkRow(esc)
        checkRow(compose.onNodeWithText("Tab"))
        ctrl.performClick()
        esc.performClick()
        compose.onNodeWithContentDescription("Arrows").performClick()
        assertEquals(original, bounds("Symbols"))
        ctrl.assertIsOn()
        checkRow(compose.onNodeWithContentDescription("Left arrow"))
        compose.onNodeWithContentDescription("Left arrow").performClick()
        checkRow(compose.onNodeWithContentDescription("Right arrow").performScrollTo())
        compose.onNodeWithContentDescription("Symbols").performClick()
        assertEquals(original, bounds("Basic"))
        ctrl.assertIsOn()
        assertEquals(start, compose.onNodeWithText("|").getUnclippedBoundsInRoot().left)
        compose.onNodeWithText("`").assertIsNotDisplayed()
        val symbols = listOf("|", "~", "-", "/", "_", "\\", "`")
        for (symbol in symbols) {
            val key = compose.onNodeWithText(symbol).performScrollTo()
            checkRow(key)
            key.performTouchInput { click() }
        }
        assertEquals(original, bounds("Basic"))
        compose.onNodeWithContentDescription("Basic").performClick()
        assertEquals(original, bounds("Arrows"))
        ctrl.assertIsOn()
        compose.onNodeWithText("Tab").performClick()
        hide.performClick()
        compose.runOnIdle { state.value = state.value.copy(imeVisible = false) }
        compose.runOnIdle {
            assertEquals(listOf(ViewerAction.Ctrl(true), ViewerAction.Key(41), ViewerAction.Key(80)) +
                symbols.map { ViewerAction.Symbol(it) } +
                listOf(ViewerAction.Key(43), ViewerCommand.HideKeyboard, ViewerAction.Ctrl(false)), actions)
        }
    }

    @Test fun losingWindowFocusReleasesCtrlWhileDockRemainsVisible() {
        state.value = state.value.copy(imeVisible = true)
        show()
        val ctrl = compose.onNodeWithText("Ctrl")
        ctrl.performClick().assertIsOn()
        compose.runOnIdle { focused.value = false }
        ctrl.assertIsOff()
        compose.runOnIdle { assertEquals(listOf(ViewerAction.Ctrl(true), ViewerAction.Ctrl(false)), actions) }
    }

    @Test fun controlsOpenWorkspaceDestinationsDirectlyWhenReady() {
        state.value = state.value.copy(ready = false)
        show()
        val handle = compose.onNodeWithText("Controls")
        val overview = compose.onNodeWithText("Overview")
        val tree = compose.onNodeWithText("Session tree")
        handle.performClick()
        overview.assertIsNotEnabled()
        tree.assertIsNotEnabled()
        compose.runOnIdle { state.value = state.value.copy(ready = true, readOnly = true) }
        for (destination in listOf(overview, tree)) {
            destination.performScrollTo().assertIsEnabled().targetBounds()
            destination.performClick()
            handle.performClick()
        }
        compose.runOnIdle { state.value = state.value.copy(workspace = false) }
        overview.assertDoesNotExist()
        tree.assertDoesNotExist()
        compose.runOnIdle { assertEquals(listOf(ViewerCommand.Overview, ViewerCommand.Tree), actions) }
    }

    @Test fun controlsExposeTheCurrentInputModeAndSeparateDisconnect() {
        show()
        val handle = compose.onNodeWithText("Controls")
        val mode = compose.onNodeWithText("Input mode")
        handle.performClick()
        compose.onNodeWithContentDescription("Back to Hosts").assertDoesNotExist()
        mode.performScrollTo().assertIsOff().assert(hasStateDescription("Touch")).targetBounds()
        mode.performClick()
        compose.runOnIdle { state.value = state.value.copy(trackpad = true) }
        handle.performClick()
        mode.performScrollTo().assertIsOn().assert(hasStateDescription("Trackpad"))
        val disconnect = compose.onNodeWithText("Disconnect")
        val bounds = disconnect.performScrollTo().targetBounds()
        assertTrue(compose.onNodeWithText("More").targetBounds().bottom < bounds.top)
        disconnect.performClick()
        compose.runOnIdle { assertEquals(listOf(ViewerCommand.Trackpad, ViewerCommand.Disconnect), actions) }
    }

    @Test fun firstTabKeepsNextAvailableAndMoreOpensHub() {
        state.value = state.value.copy(canGoPrevious = false)
        show()
        val handle = compose.onNodeWithText("Controls")
        val labels = handle.fetchSemanticsNode().config[SemanticsActions.CustomActions].map { it.label }
        assertTrue("Previous tab" !in labels && "Next tab" in labels)
        handle.performTouchInput { swipeLeft() }
        compose.runOnIdle { assertTrue(actions.isEmpty()) }
        handle.performTouchInput { swipeRight() }
        handle.performClick()
        compose.onNodeWithText("More").performScrollTo().performClick()
        compose.onNodeWithText("Previous tab").assertIsNotEnabled()
        compose.onNodeWithText("Next tab").assertIsEnabled()
        compose.onNodeWithText("Hub").performScrollTo().assertIsEnabled().performClick()
        compose.runOnIdle { assertEquals(listOf(ViewerCommand.Next, ViewerCommand.Hub), actions) }
    }

    @Test fun middleTabSwipesLeftForPreviousAndRightForNext() {
        state.value = state.value.copy(tabPosition = "2 of 3", canSwitch = true, canGoPrevious = true)
        show()
        val handle = compose.onNodeWithText("Controls")
        handle.performTouchInput { swipeLeft() }
        handle.performTouchInput { swipeRight() }
        compose.runOnIdle {
            assertEquals(listOf(ViewerCommand.Previous, ViewerCommand.Next), actions)
        }
    }

    @Test fun changingThePresentedTabCancelsAnArmedHandleDrag() {
        show()
        val handle = compose.onNodeWithText("Controls")
        handle.performTouchInput {
            down(center)
            moveBy(Offset(width / 2f, 0f))
        }
        compose.onNodeWithText("Next tab").assertIsDisplayed()
        compose.runOnIdle { state.value = state.value.copy(stamp = DesktopStamp(2, 2)) }
        compose.onRoot().performTouchInput { up() }
        handle.assertIsDisplayed()
        compose.runOnIdle {
            assertTrue(actions.isEmpty())
            assertTrue(pulses.isEmpty())
        }
    }

    @Test fun onlyCommittedHandleActionsGiveFeedbackOnce() {
        show()
        val handle = compose.onNodeWithText("Controls")
        handle.performTouchInput {
            down(center)
            moveBy(Offset(width / 2f, 0f))
            cancel()
        }
        compose.runOnIdle { state.value = state.value.copy(canSwitch = false) }
        handle.performTouchInput { swipeLeft() }
        handle.performTouchInput { swipeRight() }
        compose.runOnIdle { state.value = state.value.copy(canSwitch = true) }
        handle.performTouchInput { swipeRight() }
        compose.runOnIdle { state.value = state.value.copy(status = "Updated") }
        handle.performTouchInput { longClick() }
        compose.onNodeWithText("Quick create").assertIsDisplayed()
        compose.runOnIdle {
            assertEquals(listOf(ViewerCommand.Next), actions)
            assertEquals(listOf(HapticFeedbackType.KeyboardTap, HapticFeedbackType.LongPress), pulses)
        }
    }
}
