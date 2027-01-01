package org.n2t.android

import androidx.activity.compose.BackHandler
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.VectorConverter
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.spring
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.KeyboardArrowLeft
import androidx.compose.material.icons.automirrored.outlined.KeyboardArrowRight
import androidx.compose.material.icons.outlined.Abc
import androidx.compose.material.icons.outlined.OpenWith
import androidx.compose.material.icons.outlined.Tag
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.MotionDurationScale
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.hapticfeedback.HapticFeedbackType
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalAccessibilityManager
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalHapticFeedback
import androidx.compose.ui.platform.LocalWindowInfo
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.semantics.*
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.zIndex
import kotlin.math.roundToInt
import kotlinx.coroutines.delay

internal data class ViewerChromeState(
    val stamp: DesktopStamp?,
    val workspace: Boolean = true,
    val ready: Boolean = true,
    val active: WorkspaceRow? = null,
    val canSwitch: Boolean = true,
    val readOnly: Boolean = false,
    val imeVisible: Boolean? = null,
    val trackpad: Boolean = false,
    val scale: ScalePreset = ScalePreset.NORMAL,
    val status: String = "",
    val retry: Boolean = false,
    val disconnected: Boolean = false,
    val groups: List<String> = emptyList(),
    val folders: Map<String, String> = emptyMap(),
    val tabPosition: String = "",
    val canGoPrevious: Boolean = true
)

private val ViewerChromeState.canInput: Boolean
    get() = ready && !readOnly && (!workspace || stamp != null)

private val ViewerChromeState.previousEnabled: Boolean
    get() = canSwitch && canGoPrevious

internal sealed interface ViewerAction {
    data class Key(val hid: Int) : ViewerAction
    data class Symbol(val text: String) : ViewerAction
    data class Ctrl(val pressed: Boolean) : ViewerAction
    data class Scale(val preset: ScalePreset) : ViewerAction
}

internal enum class ViewerCommand(val label: String, val icon: Int) : ViewerAction {
    Keyboard("Keyboard", R.drawable.ic_keyboard),
    HideKeyboard("Hide keyboard", R.drawable.ic_keyboard),
    Paste("Paste", R.drawable.ic_paste),
    NewTerminal("New Tab", R.drawable.ic_terminal),
    Overview("Overview", R.drawable.ic_overview),
    Tree("Session tree", R.drawable.ic_tree),
    Hub("Hub", R.drawable.ic_workspaces),
    Tabs("Tabs", R.drawable.ic_tabs),
    Previous("Previous tab", R.drawable.ic_left),
    Next("Next tab", R.drawable.ic_right),
    Trackpad("Input mode", R.drawable.ic_input),
    ResetZoom("Reset zoom", R.drawable.ic_refresh),
    Report("Report a problem", R.drawable.ic_report),
    Retry("Retry", R.drawable.ic_refresh),
    Disconnect("Disconnect", R.drawable.ic_disconnect)
}

private enum class Panel(val title: String) {
    Controls("Controls"), More("More"), Create("Quick create"),
    CreateFromMore("Quick create"), Folders("New terminal in folder")
}

// A dialog-backed sheet would revoke the window focus checked before reading and sending Paste.
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun ViewerChrome(
    state: ViewerChromeState,
    onAction: (ViewerAction) -> Unit,
    modifier: Modifier = Modifier,
    backDescription: String = "Back to Hosts",
    content: @Composable (controlsOpen: Boolean) -> Unit = {}
) {
    var panel by remember(state.disconnected) { mutableStateOf<Panel?>(null) }
    var dialog by remember(state.disconnected) { mutableStateOf<WorkspaceAction.Session?>(null) }
    val usable = usableSystemAndCornerInsets()
    // Resize the remote output once at the IME destination, never on each animation frame.
    val ime = WindowInsets.imeAnimationTarget
    val imeVisible = state.imeVisible ?: (ime.getBottom(LocalDensity.current) > 0)
    val dock = imeVisible && !state.readOnly && !state.disconnected && panel == null
    val focused = LocalWindowInfo.current.isWindowFocused
    val motion = rememberCoroutineScope().coroutineContext[MotionDurationScale]?.scaleFactor != 0f
    val dispatch: (ViewerAction) -> Unit = {
        panel = null
        onAction(it)
    }
    fun back() {
        panel = when (panel) {
            Panel.Folders, Panel.CreateFromMore -> Panel.More
            Panel.More -> Panel.Controls
            else -> null
        }
    }
    fun handle(action: ViewerHandleAction) {
        when (action) {
            ViewerHandleAction.TAP -> panel = Panel.Controls
            ViewerHandleAction.NEW_TAB -> panel = Panel.Create
            ViewerHandleAction.OVERVIEW -> dispatch(ViewerCommand.Overview)
            ViewerHandleAction.TREE -> dispatch(ViewerCommand.Tree)
            ViewerHandleAction.NEXT -> dispatch(ViewerCommand.Next)
            ViewerHandleAction.PREVIOUS -> dispatch(ViewerCommand.Previous)
        }
    }
    BackHandler(panel != null) { back() }
    Box(modifier.fillMaxSize()) {
        Column(Modifier.fillMaxSize()
            .then(if (dock) Modifier.windowInsetsPadding(ime) else Modifier)
            .then(if (panel == null) Modifier else Modifier.clearAndSetSemantics {})) {
            Box(Modifier.fillMaxWidth().weight(1f).clipToBounds()) {
                content(panel != null)
                Column(Modifier.align(Alignment.BottomCenter).windowInsetsPadding(usable.union(WindowInsets.safeContent)),
                    horizontalAlignment = Alignment.CenterHorizontally) {
                    TabAnnouncement(state, panel != null)
                    if (!dock && panel == null) {
                        Row(Modifier.padding(bottom = 28.dp), verticalAlignment = Alignment.CenterVertically) {
                            ViewerControls(state, focused, motion, imeVisible, ::handle) {
                                dispatch(ViewerCommand.Keyboard)
                            }
                        }
                    }
                }
                if (panel == null) Box(Modifier.fillMaxSize().windowInsetsPadding(usable)) {
                    FloatingCircleIconButton(R.drawable.ic_left, backDescription, { dispatch(ViewerCommand.Disconnect) },
                        Modifier.align(Alignment.TopStart).padding(start = 12.dp, top = 8.dp))
                    ViewerStatus(state, dispatch)
                }
            }
            if (dock) key(state.stamp) { KeyboardDock(focused, onAction, usable) }
        }
        panel?.let { current ->
            val sheetInsets = usable.union(WindowInsets.ime)
            val focus = remember { FocusRequester() }
            LaunchedEffect(current) { focus.requestFocus() }
            Surface(onClick = { panel = null }, modifier = Modifier.fillMaxSize().semantics {
                contentDescription = "Dismiss controls"
                traversalIndex = 1f
            }, color = MaterialTheme.colorScheme.scrim.copy(alpha = .52f)) {}
            Surface(Modifier.align(Alignment.BottomCenter)
                .windowInsetsPadding(sheetInsets.only(WindowInsetsSides.Horizontal + WindowInsetsSides.Top))
                .widthIn(max = 540.dp).fillMaxWidth()
                .then(if (motion) Modifier.springEntrance(fromBottom = true) else Modifier)
                .focusRequester(focus).semantics {
                    paneTitle = current.title
                    isTraversalGroup = true
                    dismiss { panel = null; true }
                }, shape = RoundedCornerShape(topStart = 24.dp, topEnd = 24.dp), tonalElevation = 4.dp) {
                Box(Modifier.windowInsetsPadding(sheetInsets.only(WindowInsetsSides.Bottom))) {
                    when (current) {
                        Panel.Create, Panel.CreateFromMore, Panel.Folders -> QuickCreate(::back, dispatch, state.groups,
                            state.ready && !state.readOnly, state.folders, current == Panel.Folders)
                        Panel.Controls, Panel.More -> ControlMenu(state, current == Panel.More,
                            ::back, { panel = it }, { dialog = it }, dispatch)
                    }
                }
            }
            // The dialog itself can cause a focus epoch change. Keep the original launch as its target.
            dialog?.let { target ->
                SessionPrompt(target.row, target.action, { dialog = null }) {
                    dialog = null
                    dispatch(it)
                }
            }
        }
    }
}

@Composable
private fun ColumnScope.TabAnnouncement(state: ViewerChromeState, controlsOpen: Boolean) {
    val active = state.active
    val accessibility = LocalAccessibilityManager.current
    var previous by remember(state.disconnected) { mutableStateOf<String?>(null) }
    var announce by remember { mutableStateOf(false) }
    // A resize can briefly clear the presented stamp without changing the selected launch.
    LaunchedEffect(active?.key) {
        announce = false
        if (active == null || active.key == previous) return@LaunchedEffect
        val changed = previous != null
        previous = active.key
        if (changed) {
            announce = true
            delay(accessibility?.calculateRecommendedTimeoutMillis(2000L, containsText = true) ?: 2000L)
            announce = false
        }
    }
    if (controlsOpen || !announce || active == null) return
    val title = active.title.ifBlank { "Unnamed session" }
    val message = if (state.tabPosition.isBlank()) title else "${state.tabPosition} · $title"
    Surface(Modifier.weight(1f, fill = false).padding(horizontal = 12.dp).padding(bottom = 8.dp),
        shape = MaterialTheme.shapes.medium, tonalElevation = 4.dp) {
        Text(message, Modifier.padding(horizontal = 12.dp, vertical = 8.dp)
            .semantics { liveRegion = LiveRegionMode.Polite },
            style = MaterialTheme.typography.labelLarge, overflow = TextOverflow.Ellipsis, maxLines = 1)
    }
}

@Composable
private fun BoxScope.ViewerStatus(state: ViewerChromeState, onAction: (ViewerAction) -> Unit) {
    val message = listOfNotNull(
        "Read only".takeIf { state.readOnly },
        state.status.takeIf { it.isNotBlank() }
    ).joinToString(" · ")
    if (message.isEmpty() && !state.retry && !state.disconnected) return
    Surface(Modifier.align(Alignment.TopCenter).padding(horizontal = 68.dp, vertical = 12.dp),
        shape = MaterialTheme.shapes.medium, tonalElevation = 4.dp) {
        Row(Modifier.padding(horizontal = 12.dp), verticalAlignment = Alignment.CenterVertically) {
            Text(message, Modifier.weight(1f, fill = false).padding(vertical = 8.dp)
                .semantics { liveRegion = LiveRegionMode.Polite },
                style = MaterialTheme.typography.labelLarge, overflow = TextOverflow.Ellipsis,
                maxLines = if (state.disconnected) 4 else 1)
            if (state.retry) TextButton({ onAction(ViewerCommand.Retry) }) { Text("Retry") }
            else if (state.disconnected) TextButton({ onAction(ViewerCommand.Disconnect) }) { Text("Close") }
        }
    }
}

@Composable
private fun ControlMenu(state: ViewerChromeState, more: Boolean, back: () -> Unit,
                        show: (Panel) -> Unit, prompt: (WorkspaceAction.Session) -> Unit, dispatch: (ViewerAction) -> Unit) {
    val writable = state.ready && !state.readOnly
    @Composable fun command(item: ViewerCommand, enabled: Boolean = true) {
        MenuAction(item.label, item.icon, enabled, destructive = item == ViewerCommand.Disconnect) { dispatch(item) }
    }
    val scroll = key(more) { rememberScrollState() }
    Column(Modifier.verticalScroll(scroll).padding(16.dp)) {
        PanelTitle(if (more) "More" else "Controls", back)
        if (!more) {
            command(ViewerCommand.Keyboard, state.canInput)
            command(ViewerCommand.Paste, state.canInput)
            val mode = if (state.trackpad) "Trackpad" else "Touch"
            Row(Modifier.fillMaxWidth().heightIn(min = 48.dp).toggleable(state.trackpad, role = Role.Switch) {
                dispatch(ViewerCommand.Trackpad)
            }.semantics { stateDescription = mode },
                verticalAlignment = Alignment.CenterVertically) {
                Icon(painterResource(ViewerCommand.Trackpad.icon), null)
                Column(Modifier.weight(1f).padding(start = 16.dp, top = 6.dp, bottom = 6.dp)) {
                    Text(ViewerCommand.Trackpad.label, style = MaterialTheme.typography.bodyLarge)
                    Text(mode, Modifier.clearAndSetSemantics {}, color = MaterialTheme.colorScheme.primary,
                        style = MaterialTheme.typography.labelLarge)
                }
                Switch(state.trackpad, onCheckedChange = null)
            }
            if (state.workspace) {
                N2tHairline(Modifier.padding(vertical = 8.dp))
                command(ViewerCommand.NewTerminal, writable)
                command(ViewerCommand.Overview, state.ready)
                command(ViewerCommand.Tree, state.ready)
            }
            MenuAction("More", R.drawable.ic_more) { show(Panel.More) }
            N2tHairline(Modifier.padding(vertical = 8.dp))
            command(ViewerCommand.Disconnect)
        } else {
            if (state.workspace) {
                command(ViewerCommand.Hub, state.ready)
                command(ViewerCommand.Tabs, state.ready)
                command(ViewerCommand.Previous, state.previousEnabled)
                command(ViewerCommand.Next, state.canSwitch)
                MenuAction("New terminal in folder", R.drawable.ic_folder, writable) { show(Panel.Folders) }
                MenuAction("Quick create", R.drawable.ic_add, state.ready) { show(Panel.CreateFromMore) }
                N2tHairline(Modifier.padding(vertical = 8.dp))
            }
            N2tEyebrow("Scale")
            Row(Modifier.horizontalScroll(rememberScrollState()), Arrangement.spacedBy(8.dp)) {
                for (scale in ScalePreset.entries) {
                    FilterChip(scale == state.scale, { dispatch(ViewerAction.Scale(scale)) }, {
                        Text(if (scale == ScalePreset.NATIVE) "1:1" else scale.name.lowercase().replaceFirstChar { it.uppercase() })
                    })
                }
            }
            command(ViewerCommand.ResetZoom)
            command(ViewerCommand.Report)
            state.active?.let { row ->
                N2tHairline(Modifier.padding(vertical = 8.dp))
                for (action in row.actions) {
                    if (action == RowAction.Open || action == RowAction.Spectate) continue
                    MenuAction(action.label, action.icon, destructive = action == RowAction.Stop) {
                        val request = WorkspaceAction.Session(row, action)
                        if (action.needsPrompt) prompt(request) else dispatch(request)
                    }
                }
            }
        }
    }
}

private enum class DockPage {
    Basic, Arrows, Symbols
}

private val symbols = mapOf(
    "|" to "Pipe", "~" to "Tilde", "-" to "Hyphen", "/" to "Slash",
    "_" to "Underscore", "\\" to "Backslash", "`" to "Backtick"
)

@Composable
private fun KeyboardDock(focused: Boolean, onAction: (ViewerAction) -> Unit, usable: WindowInsets) {
    var ctrl by remember { mutableStateOf(false) }
    val send by rememberUpdatedState(onAction)
    DisposableEffect(focused) {
        onDispose {
            if (ctrl) {
                ctrl = false
                send(ViewerAction.Ctrl(false))
            }
        }
    }
    var page by remember { mutableStateOf(DockPage.Basic) }
    val style = MaterialTheme.typography.labelLarge
    val target = Modifier.height(48.dp).widthIn(min = 48.dp)
    val scroll = key(page) { rememberScrollState() }
    @Composable fun text(label: String, action: ViewerAction) {
        Box(target.clickable(role = Role.Button) { send(action) }, contentAlignment = Alignment.Center) {
            val description = symbols[label]
            Text(label, Modifier.semantics {
                if (description != null) contentDescription = description
            }, style = style)
        }
    }
    @Composable fun arrow(icon: Int, label: String, hid: Int) {
        IconButton({ send(ViewerAction.Key(hid)) }, target) { Icon(painterResource(icon), label) }
    }
    Surface(tonalElevation = 3.dp) {
        Row(Modifier.fillMaxWidth()
            .windowInsetsPadding(usable.only(WindowInsetsSides.Horizontal + WindowInsetsSides.Bottom))) {
            Box(Modifier.weight(1f)) {
                Row(Modifier.horizontalScroll(scroll)) {
                    when (page) {
                        DockPage.Basic -> {
                            text("Esc", ViewerAction.Key(41))
                            text("Tab", ViewerAction.Key(43))
                        }
                        DockPage.Arrows -> {
                            arrow(R.drawable.ic_left, "Left arrow", 80)
                            arrow(R.drawable.ic_down, "Down arrow", 81)
                            arrow(R.drawable.ic_up, "Up arrow", 82)
                            arrow(R.drawable.ic_right, "Right arrow", 79)
                        }
                        DockPage.Symbols -> for (symbol in symbols.keys) text(symbol, ViewerAction.Symbol(symbol))
                    }
                }
                val tint = LocalContentColor.current.copy(alpha = .55f)
                if (scroll.canScrollBackward) Icon(Icons.AutoMirrored.Outlined.KeyboardArrowLeft, null,
                    Modifier.align(Alignment.BottomStart).size(16.dp), tint)
                if (scroll.canScrollForward) Icon(Icons.AutoMirrored.Outlined.KeyboardArrowRight, null,
                    Modifier.align(Alignment.BottomEnd).size(16.dp), tint)
            }
            Surface(checked = ctrl, onCheckedChange = {
                ctrl = it
                send(ViewerAction.Ctrl(it))
            }, modifier = target, shape = MaterialTheme.shapes.medium,
                color = if (ctrl) MaterialTheme.colorScheme.primaryContainer else Color.Transparent) {
                Box(contentAlignment = Alignment.Center) { Text("Ctrl", style = style) }
            }
            val next = DockPage.entries[(page.ordinal + 1) % DockPage.entries.size]
            IconButton({ page = next }, target.semantics { stateDescription = page.name }) {
                Icon(when (next) {
                    DockPage.Arrows -> Icons.Outlined.OpenWith
                    DockPage.Symbols -> Icons.Outlined.Tag
                    DockPage.Basic -> Icons.Outlined.Abc
                }, next.name)
            }
            IconButton({ send(ViewerCommand.HideKeyboard) }, target) {
                Icon(painterResource(R.drawable.ic_keyboard), "Hide keyboard")
            }
        }
    }
}

private val gestures = mapOf(
    ViewerHandleAction.NEXT to "Next tab",
    ViewerHandleAction.PREVIOUS to "Previous tab",
    ViewerHandleAction.OVERVIEW to "Overview",
    ViewerHandleAction.TREE to "Session tree",
    ViewerHandleAction.NEW_TAB to "Quick create"
)

private val controlBacking = Modifier
    .background(Color(0xE611151E), CircleShape)
    .border(1.dp, Color(0x2EFFFFFF), CircleShape)

@Composable
private fun RowScope.ViewerControls(state: ViewerChromeState, focused: Boolean, motion: Boolean, imeVisible: Boolean,
                                    invoke: (ViewerHandleAction) -> Unit, showKeyboard: () -> Unit) {
    val haptic = LocalHapticFeedback.current
    val send by rememberUpdatedState { action: ViewerHandleAction ->
        haptic.performHapticFeedback(if (action == ViewerHandleAction.NEW_TAB)
            HapticFeedbackType.LongPress else HapticFeedbackType.KeyboardTap)
        invoke(action)
    }
    val actions = gestures.filterKeys {
        state.workspace && state.ready && when (it) {
            ViewerHandleAction.NEXT -> state.canSwitch && state.stamp != null
            ViewerHandleAction.PREVIOUS -> state.previousEnabled && state.stamp != null
            else -> true
        }
    }
    var armed by remember { mutableStateOf<ViewerHandleAction?>(null) }
    var drag by remember { mutableStateOf<Offset?>(null) }
    var settle by remember { mutableStateOf(Animatable(Offset.Zero, Offset.VectorConverter)) }
    fun release() {
        val from = drag ?: return
        settle = Animatable(from, Offset.VectorConverter)
        drag = null
        armed = null
    }
    BackHandler(drag != null) { release() }
    val scale by animateFloatAsState(if (!motion || armed == null) 1f else 1.06f,
        spring(dampingRatio = 1f, stiffness = 700f), label = "Pill scale")
    // Follow the finger directly. Start one return spring at the last displayed position.
    if (drag == null) LaunchedEffect(settle, motion) {
        if (!motion) settle.snapTo(Offset.Zero)
        else if (settle.value != Offset.Zero) settle.animateTo(Offset.Zero, spring(dampingRatio = 1f, stiffness = 700f))
    }
    fun previewOffset() = drag ?: if (motion) settle.value else Offset.Zero
    Box(Modifier.weight(1f, fill = false).zIndex(1f), contentAlignment = Alignment.Center) {
        Box(Modifier.widthIn(min = 144.dp).heightIn(min = 48.dp)
            .clickable(enabled = focused, role = Role.Button, onClickLabel = "Open controls") { send(ViewerHandleAction.TAP) }
            .pointerInput(state.stamp, actions, focused) {
                if (!focused) return@pointerInput
                awaitEachGesture {
                    val down = awaitFirstDown()
                    down.consume()
                    drag = Offset.Zero
                    val timeout = viewConfiguration.longPressTimeoutMillis
                    val gesture = ViewerHandleGesture(Cursor(down.position.x, down.position.y), density,
                        viewConfiguration.touchSlop.roundToInt(), timeout, actions.keys)
                    try {
                        while (true) {
                            val event = if (gesture.canHold) {
                                val elapsed = currentEvent.changes.first().uptimeMillis - down.uptimeMillis
                                withTimeoutOrNull((timeout - elapsed).coerceAtLeast(1L)) { awaitPointerEvent() }
                            } else awaitPointerEvent()
                            if (drag == null) break
                            if (event == null) {
                                gesture.hold(timeout)
                            } else {
                                val change = event.changes.singleOrNull() ?: break
                                if (change.id != down.id || change.isConsumed) break
                                change.consume()
                                val point = Cursor(change.position.x, change.position.y)
                                if (!change.pressed) {
                                    gesture.up(point, change.uptimeMillis - down.uptimeMillis)?.let(send)
                                    break
                                }
                                gesture.move(point)
                                val delta = change.position - down.position
                                val limit = 64.dp.toPx()
                                drag = Offset(delta.x.coerceIn(-limit, limit),
                                    delta.y.coerceIn(-limit, 24.dp.toPx()))
                            }
                            armed = gesture.armed
                        }
                    } finally {
                        gesture.cancel()
                        release()
                    }
                }
            }
            .semantics {
                if (focused) customActions = actions.map { (action, label) ->
                    CustomAccessibilityAction(label) {
                        send(action)
                        true
                    }
                }
            }, contentAlignment = Alignment.Center) {
            Text(actions[armed] ?: "Controls", Modifier.graphicsLayer {
                val preview = previewOffset()
                translationX = preview.x
                translationY = preview.y
                scaleX = scale
                scaleY = scale
            }.then(controlBacking).padding(horizontal = 22.dp, vertical = 7.dp),
                color = if (armed == null) MaterialTheme.colorScheme.onSurface else MaterialTheme.colorScheme.primary,
                style = MaterialTheme.typography.labelLarge)
        }
    }
    if (!imeVisible) {
        val enabled = focused && state.canInput
        IconButton(onClick = { if (enabled) showKeyboard() }, enabled = enabled,
            modifier = Modifier.size(48.dp).graphicsLayer {
                alpha = 1f - .9f * (previewOffset().getDistance() / 24.dp.toPx()).coerceAtMost(1f)
            }.then(controlBacking), colors = IconButtonDefaults.iconButtonColors(
                contentColor = MaterialTheme.colorScheme.onSurface)) {
            Icon(painterResource(R.drawable.ic_keyboard), "Show keyboard")
        }
    }
}
