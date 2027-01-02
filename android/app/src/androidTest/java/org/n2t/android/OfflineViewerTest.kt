package org.n2t.android

import android.view.ViewGroup
import androidx.compose.ui.test.*
import androidx.compose.ui.test.junit4.createAndroidComposeRule
import androidx.core.view.descendants
import org.junit.Assert.assertNotNull
import org.junit.Rule
import org.junit.Test

class OfflineViewerTest {
    @get:Rule val compose = createAndroidComposeRule<MainActivity>()

    @Test fun demoPresentsBothTabsAndReturnsToEntryScreen() {
        val entry = hasText("Try offline demo")
        compose.waitUntil(10_000) { compose.onAllNodes(entry).fetchSemanticsNodes().isNotEmpty() }
        compose.onNode(entry).performClick()
        val surface = compose.runOnIdle {
            compose.activity.findViewById<ViewGroup>(android.R.id.content)
                .descendants.filterIsInstance<ViewerSurface>().single()
        }
        fun awaitTab(name: String) {
            compose.waitUntil(5_000) {
                compose.runOnUiThread {
                    val state = checkNotNull(surface.client.mobileState)
                    surface.viewport.focused && state.matches(surface.presentedDesktop) &&
                        state.sessions.single { it.key == state.selected }.name == name
                }
            }
        }
        awaitTab("Terminal")
        val controls = compose.onNodeWithText("Controls")
        controls.performClick()
        compose.onNodeWithText("Paste").assertDoesNotExist()
        compose.onNodeWithText("Overview").performScrollTo().performClick()
        compose.runOnIdle {
            for (tab in surface.client.mobileGroups.tabs) assertNotNull(surface.client.thumbnails[tab.key.rowKey])
        }
        compose.onNodeWithText("Graphics").performScrollTo().performClick()
        awaitTab("Graphics")
        controls.performTouchInput { swipeLeft() }
        awaitTab("Terminal")
        controls.performClick()
        compose.onNodeWithText("Disconnect").performScrollTo().performClick()
        compose.onNode(entry).assertExists()
    }
}
