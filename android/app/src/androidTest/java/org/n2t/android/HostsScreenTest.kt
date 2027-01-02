package org.n2t.android

import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.SemanticsProperties
import androidx.compose.ui.test.*
import androidx.compose.ui.test.junit4.createComposeRule
import androidx.compose.ui.unit.dp
import org.junit.Assert.assertEquals
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test

class HostsScreenTest {
    @get:Rule val compose = createComposeRule()

    private val id = "y".repeat(52)
    private val newId = "b".repeat(51) + "o"
    private val ssh = HostProfile("Desk", "desk.local", 22, "", "", "alice", "SHA256:" + "Ab".repeat(21) + "c",
        irohId = id)

    @Test fun emptyHostsUsesInlineActions() {
        checkHosts(emptyList(), hasText("Add host"))
        compose.onNodeWithContentDescription("Add host").assertDoesNotExist()
        compose.onNodeWithText("Pick up where you left off.").assertDoesNotExist()
        compose.onNodeWithText("Scan a QR code or add a host to connect.").assertDoesNotExist()
    }

    private fun assertNoP2pField() {
        for (text in listOf("Iroh P2P ID", id, newId)) {
            compose.onAllNodesWithText(text, substring = true, useUnmergedTree = true).assertCountEquals(0)
        }
    }

    @Test fun addSshAndEditTcpHaveNoAdvancedOverride() {
        val saved = mutableStateOf<HostProfile?>(null)
        compose.setContent {
            DarkMirrorTheme {
                HostEditorScreen(saved.value, saved.value == null, false, "", null, {}, {}, {}, {})
            }
        }
        compose.onNodeWithText("Add SSH host").assertExists()
        assertNoP2pField()
        compose.onNodeWithText("Advanced").assertDoesNotExist()
        compose.runOnIdle { saved.value = HostProfile("Desk", "desk.local", 7420, "a".repeat(64), "b".repeat(64)) }
        compose.onNodeWithText("Edit TCP host").assertExists()
        assertNoP2pField()
        compose.onNodeWithText("Advanced").assertDoesNotExist()
    }

    @Test fun editSshKeepsSavedRouteUnlessExplicitlyOverridden() {
        val submitted = mutableListOf<HostProfile>()
        compose.setContent {
            DarkMirrorTheme {
                HostEditorScreen(ssh, true, false, "", null, {}, { submitted.add(it) }, {}, {})
            }
        }
        assertNoP2pField()
        val verify = compose.onNodeWithText("Verify and save")
        verify.performClick()
        compose.onNodeWithText("Advanced").performScrollTo().performClick()
        val field = compose.onNode(hasSetTextAction() and hasText("Iroh P2P ID"))
        field.performScrollTo().assertTextContains(id).performTextReplacement("invalid")
        verify.performClick()
        compose.onNodeWithText("Enter a 52-character lowercase z-base-32 ID").assertExists()
        field.performTextReplacement(newId)
        compose.onNodeWithText("Hide advanced").performScrollTo().performClick()
        assertNoP2pField()
        verify.performClick()
        compose.onNodeWithText("Advanced").performScrollTo().performClick()
        field.performScrollTo().performTextClearance()
        verify.performClick()
        compose.runOnIdle { assertEquals(listOf(ssh, ssh.copy(irohId = newId), ssh.copy(irohId = null)), submitted) }
    }

    @Test fun reviewShowsRouteChangeAndVerifiesOnlyScannedRoutes() {
        val saved = ssh.copy(altHost = "tail")
        val incoming = mutableStateOf(ssh.copy(name = "desk.local", irohId = newId))
        val submitted = mutableListOf<HostProfile>()
        compose.setContent {
            DarkMirrorTheme {
                PairingReviewScreen(incoming.value, listOf(saved), true, false, "", null, {}, { candidate, previous ->
                    assertSame(saved, previous)
                    submitted.add(candidate)
                }, {})
            }
        }
        val availability = if (BuildConfig.IROH_ENABLED) "Available" else "Unavailable on this device"
        assertNoP2pField()
        compose.onAllNodes(hasSetTextAction()).assertCountEquals(0)
        compose.onNodeWithText("$availability · replaces saved route").assertExists()
        compose.onNodeWithText("Pair & Connect").performScrollTo().performClick()
        compose.runOnIdle { incoming.value = incoming.value.copy(irohId = null) }
        assertNoP2pField()
        compose.onNodeWithText("$availability · keeping saved route").assertExists()
        compose.onNodeWithText("Pair & Connect").performScrollTo().performClick()
        compose.runOnIdle { assertEquals(listOf(ssh.copy(irohId = newId), ssh.copy(irohId = null)), submitted) }
    }

    @Test fun conflictingSavedP2pRoutesStillBlockImport() {
        val other = ssh.copy(host = "tail", irohId = newId)
        compose.setContent {
            DarkMirrorTheme {
                PairingReviewScreen(ssh.copy(altHost = "tail"), listOf(ssh, other), false, false, "", null,
                    {}, { _, _ -> error("Unexpected verification") }, {})
            }
        }
        assertNoP2pField()
        compose.onNodeWithText("Resolve duplicates", substring = true).assertExists()
        compose.onNodeWithText("Verify and save").assertDoesNotExist()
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
                    { actions.add("report") }, { actions.add("privacy") }, {}, { _, _ -> })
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

        val scan = compose.onNodeWithText("Scan QR")
        val addHost = compose.onNode(add)
        val privacy = compose.onNodeWithText("Privacy policy")
        val privacyTop = privacy.fetchSemanticsNode().boundsInRoot.top
        assertTrue("Privacy policy must be below Scan QR",
            privacyTop >= scan.fetchSemanticsNode().boundsInRoot.bottom)
        assertTrue("Privacy policy must be below Add host",
            privacyTop >= addHost.fetchSemanticsNode().boundsInRoot.bottom)

        for (action in listOf(scan, addHost, privacy)) {
            action.assertIsDisplayed().assertHasClickAction()
                .assertWidthIsAtLeast(48.dp).assertHeightIsAtLeast(48.dp).performClick()
        }
        compose.onNode(hasContentDescription("Report a problem") or hasText("Report a problem"))
            .assertIsDisplayed().assertHasClickAction().performClick()
        assertEquals(listOf("scan", "add", "privacy", "report"), actions)
        compose.runOnIdle { message.value = "Host unavailable" }
        compose.onNodeWithText("Host unavailable").assertIsDisplayed()
    }
}
