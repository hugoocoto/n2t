package org.n2t.android

import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.SemanticsProperties
import androidx.compose.ui.test.*
import androidx.compose.ui.test.junit4.createComposeRule
import androidx.compose.ui.unit.dp
import org.junit.Assert.assertEquals
import org.junit.Rule
import org.junit.Test

class HostsScreenTest {
    @get:Rule val compose = createComposeRule()

    @Test fun emptyHostsUsesInlineActions() {
        checkHosts(emptyList(), hasText("Add host"))
        compose.onNodeWithContentDescription("Add host").assertDoesNotExist()
    }

    @Test fun savedHostsUsesFloatingActions() {
        val host = HostProfile("Desk", "desk.local", 7420, "a".repeat(64), "b".repeat(64))
        checkHosts(listOf(host), hasContentDescription("Add host"))
        compose.onNodeWithText("Add host").assertDoesNotExist()
        compose.onNodeWithText("Desk").assertHasClickAction()
    }

    private fun checkHosts(profiles: List<HostProfile>, add: SemanticsMatcher) {
        val actions = mutableListOf<String>()
        val message = mutableStateOf("")
        compose.setContent {
            DarkMirrorTheme {
                HostsScreen(profiles, -1, message.value, { actions.add("scan") }, { actions.add("add") },
                    {}, {}, { _, _ -> })
            }
        }
        val dismiss = compose.onNodeWithContentDescription("Dismiss message")
        dismiss.assertDoesNotExist()
        compose.runOnIdle { message.value = "Connection failed" }
        compose.onNodeWithText("Connection failed").assert(
            SemanticsMatcher.expectValue(SemanticsProperties.LiveRegion, LiveRegionMode.Polite))
        dismiss.performClick()
        compose.onNodeWithText("Connection failed").assertDoesNotExist()
        dismiss.assertDoesNotExist()

        for (action in listOf(hasText("Scan QR"), add)) {
            compose.onNode(action).assertWidthIsAtLeast(48.dp).assertHeightIsAtLeast(48.dp).performClick()
        }
        assertEquals(listOf("scan", "add"), actions)
        compose.runOnIdle { message.value = "Host unavailable" }
        compose.onNodeWithText("Host unavailable").assertIsDisplayed()
    }
}
