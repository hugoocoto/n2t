package org.n2t.android

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Color
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.width
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.mutableStateOf
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.graphics.toPixelMap
import androidx.compose.ui.hapticfeedback.HapticFeedback
import androidx.compose.ui.hapticfeedback.HapticFeedbackType
import androidx.compose.ui.platform.LocalHapticFeedback
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.semantics.SemanticsActions
import androidx.compose.ui.semantics.SemanticsProperties
import androidx.compose.ui.test.*
import androidx.compose.ui.test.junit4.createComposeRule
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.width
import androidx.compose.ui.viewinterop.AndroidView
import androidx.compose.ui.window.DialogWindowProvider
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.test.platform.app.InstrumentationRegistry
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test

class WorkspaceUiTest {
    @get:Rule val compose = createComposeRule()

    private val actions = mutableListOf<ViewerAction>()
    private lateinit var surface: SurfaceView

    private fun coloredSurface(context: Context) = SurfaceView(context).also {
        surface = it
        it.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) = Unit
            override fun surfaceDestroyed(holder: SurfaceHolder) = Unit
            override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
                val canvas = holder.lockCanvas() ?: return
                canvas.drawColor(Color.MAGENTA)
                holder.unlockCanvasAndPost(canvas)
            }
        })
    }

    private fun showViewer(overlay: @Composable () -> Unit = {}) {
        val state = ViewerChromeState(DesktopStamp(1, 1), imeVisible = false)
        compose.setContent {
            DarkMirrorTheme {
                ViewerChrome(state, { actions.add(it) }) {
                    AndroidView(factory = ::coloredSurface, modifier = Modifier.fillMaxSize())
                }
                overlay()
            }
        }
        compose.waitUntil(5_000) {
            compose.runOnUiThread { surface.hasWindowFocus() && surface.holder.surface.isValid }
        }
    }

    @Test fun overviewCoversTheViewerEvenDuringWindowBlending() {
        val open = mutableStateOf(false)
        var initialAnimations = -1
        showViewer {
            if (open.value) FullScreenDialog({ open.value = false }) {
                val window = (LocalView.current.parent as DialogWindowProvider).window
                DisposableEffect(window) {
                    initialAnimations = window.attributes.windowAnimations
                    onDispose {}
                }
                WorkspaceScreen(WorkspacePage.Overview, listOf(editor), {
                    if (it == WorkspaceAction.Dismiss) open.value = false
                })
            }
        }
        val pill = compose.onNodeWithText("Controls").fetchSemanticsNode().boundsInRoot.center
        compose.runOnIdle { open.value = true }
        compose.onNodeWithText("Overview").assertIsDisplayed()
        assertEquals(0, initialAnimations)
        // Capture the Activity alone, as if the dialog were completely transparent.
        val viewer = compose.onNode(isRoot() and hasAnyDescendant(hasText("Controls")))
        val pixels = viewer.captureToImage().toPixelMap()
        val backing = surface.context.getColor(R.color.n2t_surface)
        assertEquals(backing, pixels[pixels.width / 2, 0].toArgb())
        assertEquals(backing, pixels[pill.x.toInt(), pill.y.toInt()].toArgb())
        // The system can tint the whole navigation bar, including its corners.
        val navigationBar = compose.runOnIdle {
            ViewCompat.getRootWindowInsets(surface)?.getInsets(WindowInsetsCompat.Type.navigationBars())?.bottom ?: 0
        }
        assertEquals(backing, pixels[pixels.width / 8, pixels.height - navigationBar - 1].toArgb())
        compose.onNodeWithContentDescription("Dismiss").performClick()
        compose.waitUntil(5_000) { compose.runOnUiThread { surface.hasWindowFocus() } }
    }

    @Test fun controlsCoverTheLiveSurfaceAndReceiveTaps() {
        showViewer()
        // Only a display screenshot includes both the Compose window and the separate surface.
        val point = compose.runOnIdle {
            IntArray(2).also {
                surface.getLocationOnScreen(it)
                it[0] += surface.width / 2
                it[1] += surface.height * 4 / 5
            }
        }
        val automation = InstrumentationRegistry.getInstrumentation().uiAutomation
        fun expectSurface(visible: Boolean) {
            compose.waitUntil(5_000) {
                val screen = automation.takeScreenshot() ?: return@waitUntil false
                val pixel = screen.getPixel(point[0], point[1])
                screen.recycle()
                val magenta = minOf(Color.red(pixel), Color.blue(pixel)) - Color.green(pixel)
                if (visible) magenta > 200 else magenta < 50
            }
        }
        expectSurface(true)
        compose.onNodeWithText("Controls").assertIsDisplayed().performTouchInput { click() }
        val keyboard = compose.onNodeWithText("Keyboard").assertIsDisplayed()
        compose.runOnIdle { assertTrue(surface.holder.surface.isValid) }
        expectSurface(false)
        keyboard.performTouchInput { click() }
        expectSurface(true)
        compose.runOnIdle { assertEquals(listOf(ViewerCommand.Keyboard), actions) }
    }

    @Test fun controlsGesturesDispatchOnceAndLongPressOpensQuickCreate() {
        showViewer()
        val controls = compose.onNodeWithText("Controls")
        controls.performTouchInput { swipeLeft() }
        controls.performTouchInput { swipeRight() }
        controls.performTouchInput { swipeUp() }
        controls.performTouchInput { swipeDown() }
        controls.performTouchInput { longClick() }
        compose.onNodeWithText("Quick create").assertIsDisplayed()
        compose.onNodeWithText("New Tab").performClick()
        compose.runOnIdle {
            assertEquals(listOf(ViewerCommand.Previous, ViewerCommand.Next, ViewerCommand.Overview,
                ViewerCommand.Tree, ViewerCommand.NewTerminal), actions)
        }
    }

    private val editor = WorkspaceRow("1:10", "Editor", group = "Work")
    private val shell = WorkspaceRow("2:20", "Shell", group = "Work")
    private val sessionPages = listOf(WorkspacePage.Overview, WorkspacePage.Tree, WorkspacePage.Tabs)

    @Test fun workspaceHeadersSeparateExitFromDismiss() {
        val page = mutableStateOf(WorkspacePage.Overview)
        val destination = mutableStateOf("Back to Hosts")
        compose.setContent {
            DarkMirrorTheme {
                WorkspaceScreen(page.value, listOf(editor), { actions.add(it) }, backDescription = destination.value)
            }
        }
        val pages = sessionPages + WorkspacePage.Hub
        val labels = listOf("Back to Hosts", "Back to Standalone sessions")
        for (label in labels) {
            for (current in pages) {
                compose.runOnIdle {
                    destination.value = label
                    page.value = current
                }
                val back = compose.onNodeWithContentDescription(label).assertIsDisplayed()
                    .assertWidthIsEqualTo(48.dp).assertHeightIsEqualTo(48.dp)
                val title = compose.onNode(hasText(current.title) and
                    SemanticsMatcher.keyIsDefined(SemanticsProperties.Heading)).getUnclippedBoundsInRoot()
                val close = compose.onNodeWithContentDescription("Dismiss").assertIsDisplayed()
                assertTrue(back.getUnclippedBoundsInRoot().right <= title.left)
                assertTrue(title.right <= close.getUnclippedBoundsInRoot().left)
                back.performClick()
                close.performClick()
            }
        }
        compose.runOnIdle {
            assertEquals(List(pages.size * labels.size) { listOf(ViewerCommand.Disconnect, WorkspaceAction.Dismiss) }
                .flatten(), actions)
        }
    }

    private fun showWorkspace(page: WorkspacePage) {
        compose.setContent {
            DarkMirrorTheme {
                WorkspaceScreen(page, listOf(editor, shell), { actions.add(it) })
            }
        }
    }

    @Test fun hubShowsContextAndDispatchesDestinationsWithWriteAccessGated() {
        compose.setContent {
            DarkMirrorTheme {
                WorkspaceScreen(WorkspacePage.Hub, listOf(editor.copy(active = true)), { actions.add(it) },
                    canCreate = false, hostName = "Studio")
            }
        }
        compose.onNodeWithText("Studio").assertIsDisplayed()
        compose.onNodeWithText("Editor").assertIsDisplayed()
        compose.onNodeWithText("New terminal").assertIsNotEnabled()
        for (label in listOf("Overview", "Session tree", "Tabs", "Return to Editor")) {
            compose.onNodeWithText(label).performScrollTo().assertHeightIsAtLeast(48.dp).performClick()
        }
        compose.runOnIdle {
            assertEquals(listOf(ViewerCommand.Overview, ViewerCommand.Tree, ViewerCommand.Tabs,
                WorkspaceAction.Dismiss), actions)
        }
    }

    @Test fun overviewKeepsThePreviewAtSixteenByNineWhenTheThumbnailArrives() {
        val key = MobileKey(1, "a".repeat(32))
        val cache = OverviewThumbnails<Bitmap>()
        val row = editor.copy(key = key.rowKey, title = "sh")
        compose.setContent {
            DarkMirrorTheme {
                WorkspaceScreen(WorkspacePage.Overview, listOf(row), {}, thumbnails = cache)
            }
        }
        val card = compose.onNodeWithText(row.title)
        val overflow = compose.onNodeWithContentDescription("Actions for sh")
        val before = card.getUnclippedBoundsInRoot()
        val previewHeight = overflow.getUnclippedBoundsInRoot().top - before.top
        assertEquals(before.width.value * 9f / 16f, previewHeight.value, 1f)
        compose.runOnIdle {
            val stamp = DesktopStamp(1, 1)
            val state = MobileState(1, key, stamp.epoch, emptyList(), emptyList())
            cache.request(state, stamp)
            cache.capture(state, stamp, { stamp }) { Bitmap.createBitmap(160, 90, Bitmap.Config.ARGB_8888) }
        }
        assertEquals(before, card.getUnclippedBoundsInRoot())
        overflow.assertWidthIsAtLeast(48.dp).assertHeightIsAtLeast(48.dp).performClick()
        compose.onNodeWithText("Move to local group").assertIsDisplayed()
    }

    @Test fun sessionBadgesShowOnlyWorkingAttentionAndError() {
        val activity = mutableStateOf(0L)
        compose.setContent {
            DarkMirrorTheme {
                WorkspaceScreen(WorkspacePage.Tree, listOf(editor.copy(activity = activity.value)), {})
            }
        }
        compose.onNodeWithText("Idle").assertDoesNotExist()
        for ((value, label) in listOf(1L to "Working", 2L to "Attention", 4L to "Error")) {
            compose.runOnIdle { activity.value = value }
            compose.onNodeWithText(label).assertIsDisplayed()
        }
        compose.runOnIdle { activity.value = 3L }
        compose.onNodeWithText("Done").assertDoesNotExist()
        compose.runOnIdle { activity.value = 99L }
        compose.onNodeWithText("Unknown").assertDoesNotExist()
    }

    @Test fun overviewCardOpensTheSelectedSession() {
        showWorkspace(WorkspacePage.Overview)
        compose.onNodeWithText("Overview").assertIsDisplayed()
        compose.onNodeWithText(editor.title).assertIsDisplayed().performClick()
        compose.runOnIdle { assertEquals(listOf(WorkspaceAction.Session(editor, RowAction.Open)), actions) }
    }

    @Test fun onlyOpeningTheRevealAndLongPressingGiveOnePulseEach() {
        val row = mutableStateOf(editor.copy(actions = setOf(RowAction.Detach)))
        val pulses = mutableListOf<HapticFeedbackType>()
        val feedback = object : HapticFeedback {
            override fun performHapticFeedback(hapticFeedbackType: HapticFeedbackType) {
                pulses.add(hapticFeedbackType)
            }
        }
        compose.setContent {
            CompositionLocalProvider(LocalHapticFeedback provides feedback) {
                DarkMirrorTheme {
                    WorkspaceScreen(WorkspacePage.Tabs, listOf(row.value), { actions.add(it) })
                }
            }
        }
        val card = compose.onNodeWithText(editor.title)
        card.performTouchInput {
            down(center)
            moveBy(Offset(-width / 2f, 0f))
            cancel()
        }
        compose.onNodeWithText("Detach").assertDoesNotExist()
        compose.runOnIdle { assertTrue(pulses.isEmpty()) }
        card.performTouchInput { swipeLeft() }
        compose.runOnIdle {
            assertEquals(listOf(HapticFeedbackType.KeyboardTap), pulses)
            row.value = row.value.copy(detail = "Updated")
        }
        compose.onNodeWithText("Detach").assertIsDisplayed()
        card.performTouchInput { swipeRight() }
        compose.onNodeWithText("Detach").assertDoesNotExist()
        card.performTouchInput { longClick() }
        compose.onNodeWithText("Move to local group").assertIsDisplayed()
        compose.runOnIdle {
            assertEquals(listOf(HapticFeedbackType.KeyboardTap, HapticFeedbackType.LongPress), pulses)
            assertTrue(actions.isEmpty())
        }
    }

    @Test fun narrowWorkspacesShareFullWidthSingleLineSearchAndOneBottomCornerAddButton() {
        val page = mutableStateOf(sessionPages.first())
        compose.setContent {
            DarkMirrorTheme {
                Box(Modifier.usableScreenPadding()) {
                    WorkspaceScreen(page.value, emptyList(), { actions.add(it) },
                        Modifier.width(280.dp).testTag("workspace"))
                }
            }
        }
        val search = compose.onNodeWithContentDescription("Search sessions and groups")
        val bounds = sessionPages.map { current ->
            compose.runOnIdle { page.value = current }
            compose.onNodeWithText(current.title).assertIsDisplayed()
            compose.onNodeWithText("Search", useUnmergedTree = true).assertIsDisplayed()
            val screen = compose.onNodeWithTag("workspace").getUnclippedBoundsInRoot()
            val field = search.assertIsDisplayed().getUnclippedBoundsInRoot()
            assertEquals(16f, (field.left - screen.left).value, 1f)
            assertEquals(16f, (screen.right - field.right).value, 1f)
            val add = compose.onNodeWithContentDescription("Quick create").assertIsDisplayed()
                .assertWidthIsEqualTo(48.dp).assertHeightIsEqualTo(48.dp)
            val button = add.getUnclippedBoundsInRoot()
            assertEquals(field.right.value, button.right.value, 1f)
            assertEquals(16f, (screen.bottom - button.bottom).value, 1f)
            add.performClick()
            compose.onNodeWithText("New Tab").performClick()
            // Set text without opening the keyboard during the bounds comparison.
            search.performSemanticsAction(SemanticsActions.SetText) { it(AnnotatedString("Long query ".repeat(8))) }
            compose.onNodeWithText("No matching sessions").assertIsDisplayed()
            assertEquals(field, search.getUnclippedBoundsInRoot())
            field
        }
        assertEquals(1, bounds.distinct().size)
        compose.runOnIdle { assertEquals(List(sessionPages.size) { ViewerCommand.NewTerminal }, actions) }
    }

    @Test fun readOnlyWorkspacesOfferOnlyLocalGroupCreation() {
        val page = mutableStateOf(sessionPages.first())
        compose.setContent {
            DarkMirrorTheme {
                WorkspaceScreen(page.value, listOf(editor), {}, canCreate = false)
            }
        }
        for (current in sessionPages) {
            compose.runOnIdle { page.value = current }
            compose.onNodeWithContentDescription("Quick create").performClick()
            compose.onNodeWithText("New local group").assertIsDisplayed().assertHasClickAction()
            compose.onNodeWithText("New Tab").assertDoesNotExist()
            compose.onNodeWithText("New terminal in folder").assertDoesNotExist()
        }
    }

    @Test fun treeSearchFiltersSessionsAndClearingRestoresThem() {
        showWorkspace(WorkspacePage.Tree)
        compose.onNodeWithText("Session tree").assertIsDisplayed()
        compose.onNodeWithText(editor.title).assertIsDisplayed()
        val clear = compose.onNodeWithContentDescription("Clear search")
        clear.assertDoesNotExist()
        val search = compose.onNode(hasSetTextAction())
        search.performTextInput("shel")
        compose.onNodeWithText(shell.title).assertIsDisplayed()
        compose.onNodeWithText(editor.title).assertDoesNotExist()
        search.performTextInput("xyz")
        compose.onNodeWithText("No matching sessions").assertIsDisplayed()
        compose.onNodeWithContentDescription("Quick create").assertIsDisplayed()
        clear.assertIsDisplayed().performClick()
        clear.assertDoesNotExist()
        compose.onNodeWithText(editor.title).assertIsDisplayed()
    }
}
