package org.n2t.android

import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.focusGroup
import androidx.compose.foundation.focusable
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.Text
import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.FocusDirection
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toPixelMap
import androidx.compose.ui.test.*
import androidx.compose.ui.test.junit4.createComposeRule
import androidx.compose.ui.unit.dp
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test

class StartupTest {
    @get:Rule val compose = createComposeRule()

    private val starting = mutableStateOf(true)
    private val page = mutableStateOf("Loading hosts…")
    private var finishes = 0
    private var clicks = 0
    private val logo get() = compose.onNodeWithContentDescription("n2t")

    private fun launch(motion: Boolean = true) {
        compose.mainClock.autoAdvance = false
        compose.setContent {
            DarkMirrorTheme {
                Startup(starting.value, { finishes++; starting.value = false }, motion) {
                    Box(Modifier.fillMaxSize().background(Color.White).clickable { clicks++ }) {
                        Text(page.value)
                    }
                }
            }
        }
        compose.mainClock.advanceTimeByFrame()
    }

    @Test fun sweepAndFadeRevealTheLatestPageOnce() {
        launch()
        compose.mainClock.advanceTimeBy(160)
        logo.assertIsDisplayed().performTouchInput { click() }
        val initial = logo.captureToImage().toPixelMap()
        val x = initial.width / 2
        val y = initial.height / 2
        assertEquals(0x91 / 255f, initial[x, y].green, 0.02f)
        val zoom = with(compose.density) {
            (initial.width * 0.2f).coerceIn(168.dp.toPx(), 264.dp.toPx())
                .coerceAtMost(minOf(initial.width * 0.85f, initial.height.toFloat())) / 240f
        }
        // Sample the left stem of the slate n before the sweep.
        assertEquals(0xE1 / 255f, initial[x - (99 * zoom).toInt(), y].blue, 0.02f)
        // The reflected lower bar of the 2 sits below the bright horizon.
        val reflection = initial[x, y + (50 * zoom).toInt()]
        assertTrue(reflection.red in 0.22f..0.48f)
        assertTrue(initial[x, y + (66 * zoom).toInt()].red < 0.15f)
        compose.runOnIdle {
            assertEquals(0, clicks)
            page.value = "Hosts"
        }
        compose.mainClock.advanceTimeBy(640)
        val sweep = logo.captureToImage().toPixelMap()
        // A frame of timing variation moves the narrow highlight several pixels.
        val highlight = (0 until sweep.width).maxOf { sweep[it, y].green - initial[it, y].green }
        assertTrue(highlight > 0.07f)
        compose.mainClock.advanceTimeBy(640)
        val fade = logo.captureToImage().toPixelMap()
        assertTrue(fade[x, y / 4].green in 0.2f..0.8f)
        compose.mainClock.advanceTimeBy(160)
        logo.assertDoesNotExist()
        compose.onNodeWithText("Hosts").assertIsDisplayed()
        compose.runOnIdle { page.value = "Add host" }
        compose.mainClock.advanceTimeByFrame()
        logo.assertDoesNotExist()
        compose.onNodeWithText("Add host").assertIsDisplayed()
        compose.runOnIdle { assertEquals(1, finishes) }
    }

    @Test fun splashBlocksFocusUntilThePageIsRevealed() {
        val focus = FocusRequester()
        compose.mainClock.autoAdvance = false
        compose.setContent {
            Startup(starting.value, { starting.value = false }, motionEnabled = true) {
                Box(Modifier.focusGroup()) {
                    Text("Add host", Modifier.focusRequester(focus).focusable())
                }
            }
        }
        compose.mainClock.advanceTimeByFrame()
        logo.assertIsDisplayed()
        compose.runOnIdle { assertFalse(focus.requestFocus(FocusDirection.Next)) }
        compose.mainClock.advanceTimeBy(1800)
        compose.runOnIdle { assertTrue(focus.requestFocus(FocusDirection.Next)) }
    }

    @Test fun reducedMotionImmediatelyShowsLoading() {
        launch(motion = false)
        logo.assertDoesNotExist()
        compose.onNodeWithText("Loading hosts…").assertIsDisplayed()
        compose.runOnIdle { assertEquals(1, finishes) }
    }

    @Test fun restoredLaunchSkipsLogoAndDoesNotReplaceScanResult() {
        starting.value = false
        page.value = "Review scan"
        launch()
        logo.assertDoesNotExist()
        compose.mainClock.advanceTimeBy(1800)
        compose.onNodeWithText("Review scan").assertIsDisplayed()
        compose.runOnIdle { assertEquals(0, finishes) }
    }

    @Test fun storageErrorCancelsPendingFinish() {
        launch()
        compose.mainClock.advanceTimeBy(400)
        logo.assertIsDisplayed()
        compose.runOnIdle {
            page.value = "Could not access saved hosts"
            starting.value = false
        }
        compose.mainClock.advanceTimeByFrame()
        logo.assertDoesNotExist()
        compose.onNodeWithText("Could not access saved hosts").assertIsDisplayed()
        compose.mainClock.advanceTimeBy(1800)
        compose.runOnIdle { assertEquals(0, finishes) }
    }
}
