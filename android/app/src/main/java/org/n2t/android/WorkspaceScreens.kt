package org.n2t.android

import android.graphics.Bitmap
import androidx.activity.compose.BackHandler
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.spring
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.gestures.detectHorizontalDragGestures
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.GridItemSpan
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.*
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.AbsoluteAlignment
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.MotionDurationScale
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.clipToBounds
import androidx.compose.ui.draw.rotate
import androidx.compose.ui.graphics.RectangleShape
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.hapticfeedback.HapticFeedbackType
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalHapticFeedback
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.semantics.*
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.window.Dialog
import kotlin.math.roundToInt

internal enum class WorkspacePage(val title: String) {
    Hub("Workspace Hub"), Overview("Overview"), Tree("Session tree"), Tabs("Tabs")
}

// The Hub follows the last tab at index tabCount and never enters the saved tab list.
internal fun workspaceStep(index: Int, tabCount: Int, offset: Int): Int? {
    if (index !in 0 until tabCount || (offset != -1 && offset != 1)) return null
    return (index + offset).takeIf { it >= 0 }
}

internal fun tabAnnouncement(index: Int, tabCount: Int): String {
    if (index !in 0 until tabCount) return ""
    val position = "${index + 1} of $tabCount"
    return if (index + 1 == tabCount) "$position · Hub →" else position
}

// The key identifies a specific session incarnation, including its launch ID when available.
internal data class WorkspaceRow(
    val key: String,
    val title: String,
    val detail: String = "",
    val group: String = "",
    val active: Boolean = false,
    val actions: Set<RowAction> = emptySet(),
    val spectator: Boolean = false,
    val open: Boolean = active,
    val pinned: Boolean = false,
    val activity: Long? = null,
    val searchTerms: String = ""
)

private data class WorkspaceSection(val title: String, val local: Boolean = false)

private val openSessions = WorkspaceSection("Open")
private val pinnedSessions = WorkspaceSection("Pinned")
private val otherSessions = WorkspaceSection("Other running")

private fun workspaceSections(rows: List<WorkspaceRow>, groups: List<String>, query: String):
    Map<WorkspaceSection, List<WorkspaceRow>> {
    val sections = linkedMapOf<WorkspaceSection, MutableList<WorkspaceRow>>()
    for (section in listOf(openSessions, pinnedSessions, otherSessions)) sections[section] = mutableListOf()
    for (name in groups) if (name.isNotBlank() && name.contains(query, true)) {
        sections[WorkspaceSection(name, local = true)] = mutableListOf()
    }
    for (row in rows) {
        // Each launch appears once, even when its local group has a built-in section's name.
        val section = when {
            row.group.isNotBlank() -> WorkspaceSection(row.group, local = true)
            row.open -> openSessions
            row.pinned -> pinnedSessions
            else -> otherSessions
        }
        if (row.title.contains(query, true) || row.detail.contains(query, true) ||
            row.searchTerms.contains(query, true) || section.title.contains(query, true)) {
            sections.getOrPut(section) { mutableListOf() }.add(row)
        }
    }
    return sections.filter { (section, entries) -> section.local || entries.isNotEmpty() }
}

internal enum class RowAction(val label: String, val icon: Int) {
    Open("Open", R.drawable.ic_terminal),
    Spectate("Open read only", R.drawable.ic_lock),
    Rename("Rename", R.drawable.ic_edit),
    Persist("Toggle persistence", R.drawable.ic_terminal),
    Detach("Detach", R.drawable.ic_detach),
    Close("Close", R.drawable.ic_close),
    Stop("Stop session", R.drawable.ic_stop);

    val needsPrompt get() = this == Stop || this == Close || this == Rename
}

internal sealed interface WorkspaceAction : ViewerAction {
    data object Dismiss : WorkspaceAction
    data class Session(val row: WorkspaceRow, val action: RowAction, val name: String = "") : WorkspaceAction
    data class NewInFolder(val folderId: String) : WorkspaceAction
    // A null row targets the current tab. An empty name removes a row from its local group.
    data class LocalGroup(val name: String, val row: WorkspaceRow? = null) : WorkspaceAction
}

private val workspaceSpring = spring<Float>(dampingRatio = 1f, stiffness = 700f, visibilityThreshold = .0005f)

@Composable
internal fun Modifier.springEntrance(fromBottom: Boolean): Modifier {
    val progress = remember(fromBottom) { Animatable(if (fromBottom) 1f else -1f) }
    LaunchedEffect(progress) { progress.animateTo(0f, workspaceSpring) }
    return graphicsLayer { translationY = size.height * progress.value }
}

@Composable
internal fun WorkspaceScreen(
    page: WorkspacePage,
    rows: List<WorkspaceRow>,
    onAction: (ViewerAction) -> Unit,
    modifier: Modifier = Modifier,
    groups: List<String> = emptyList(),
    canCreate: Boolean = true,
    folders: Map<String, String> = emptyMap(),
    thumbnails: OverviewThumbnails<Bitmap>? = null,
    hostName: String = "",
    backDescription: String = "Back to Hosts"
) {
    fun dismiss() = onAction(WorkspaceAction.Dismiss)
    val header: @Composable () -> Unit = {
        PanelTitle(page.title, ::dismiss) {
            IconButton({ onAction(ViewerCommand.Disconnect) }, Modifier.size(48.dp)) {
                Icon(painterResource(R.drawable.ic_left), backDescription, tint = MaterialTheme.colorScheme.onSurface)
            }
        }
    }
    BackHandler { dismiss() }
    if (page == WorkspacePage.Hub) {
        WorkspaceHub(modifier, hostName, rows.firstOrNull { it.active }, canCreate, onAction, header)
        return
    }
    var search by remember(page) { mutableStateOf("") }
    var selected by remember(page) { mutableStateOf<String?>(null) }
    var prompt by remember(page) { mutableStateOf<RowAction?>(null) }
    var create by remember(page) { mutableStateOf(false) }
    val query = search.trim()
    val sections = remember(rows, groups, query) { workspaceSections(rows, groups, query) }
    val collapsed = remember(page) { mutableStateMapOf<WorkspaceSection, Boolean>() }
    val motion = rememberCoroutineScope().coroutineContext[MotionDurationScale]?.scaleFactor != 0f
    val entrance = if (!motion) Modifier else when (page) {
        WorkspacePage.Overview -> Modifier.springEntrance(fromBottom = true)
        WorkspacePage.Tree -> Modifier.springEntrance(fromBottom = false)
        WorkspacePage.Tabs, WorkspacePage.Hub -> Modifier.pageEntrance()
    }
    val overview = page == WorkspacePage.Overview
    Surface(modifier.fillMaxSize()) {
        Column(Modifier.fillMaxSize().usableScreenPadding().imePadding().clipToBounds()
            .then(entrance).padding(horizontal = 16.dp)) {
            header()
            WorkspaceSearch(search) { search = it }
            if (sections.isEmpty()) {
                Text(if (query.isBlank()) "No sessions" else "No matching sessions",
                    Modifier.padding(vertical = 24.dp), color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
            Box(Modifier.fillMaxWidth().weight(1f).clipToBounds()) {
                val columns = if (overview) GridCells.Adaptive(156.dp) else GridCells.Fixed(1)
                LazyVerticalGrid(columns,
                    contentPadding = PaddingValues(top = 12.dp, bottom = 80.dp),
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                    verticalArrangement = Arrangement.spacedBy(if (overview) 12.dp else 0.dp)) {
                    for ((section, entries) in sections) {
                        val collapsible = page == WorkspacePage.Tree && query.isEmpty() && entries.isNotEmpty()
                        val hidden = collapsible && collapsed[section] == true
                        item(key = "section:${section.local}:${section.title}", span = { GridItemSpan(maxLineSpan) }) {
                            SectionHeader(section, entries.size, collapsible, hidden) {
                                collapsed[section] = !hidden
                            }
                        }
                        if (hidden) continue
                        items(entries, key = { it.key }) { row ->
                            SessionCard(row, overview, thumbnails, motion, { selected = row.key }) {
                                if (it.needsPrompt) {
                                    selected = row.key
                                    prompt = it
                                } else onAction(WorkspaceAction.Session(row, it))
                            }
                        }
                    }
                }
                FloatingAddButton(description = "Quick create", onClick = { create = true },
                    modifier = Modifier.align(Alignment.BottomEnd).padding(bottom = 16.dp))
            }
        }
    }
    val names = (groups + rows.map { it.group }).filter { it.isNotBlank() }.distinct()
    if (create) {
        Dialog({ create = false }) {
            Surface(shape = MaterialTheme.shapes.extraLarge) {
                QuickCreate({ create = false }, {
                    create = false
                    onAction(it)
                }, names, canCreate, folders)
            }
        }
    }
    if (selected != null) {
        val row = rows.firstOrNull { it.key == selected }
        fun closeMenu() {
            selected = null
            prompt = null
        }
        fun send(action: WorkspaceAction) {
            closeMenu()
            onAction(action)
        }
        val action = prompt
        when {
            row == null || action != null && action !in row.actions -> LaunchedEffect(selected) { closeMenu() }
            action != null -> SessionPrompt(row, action, ::closeMenu, ::send)
            else -> key(row.key) { SessionMenu(row, names, ::closeMenu, { prompt = it }, ::send) }
        }
    }
}

@Composable
private fun WorkspaceSearch(search: String, onChange: (String) -> Unit) {
    val colors = MaterialTheme.colorScheme
    OutlinedTextField(search, onChange,
        Modifier.fillMaxWidth().semantics { contentDescription = "Search sessions and groups" },
        singleLine = true,
        placeholder = { Text("Search", maxLines = 1) },
        leadingIcon = { Icon(painterResource(R.drawable.ic_search), null) },
        trailingIcon = {
            Box(Modifier.size(48.dp)) {
                if (search.isNotEmpty()) IconButton({ onChange("") }) {
                    Icon(painterResource(R.drawable.ic_close), "Clear search")
                }
            }
        },
        shape = MaterialTheme.shapes.medium,
        colors = OutlinedTextFieldDefaults.colors(
            focusedContainerColor = colors.surfaceContainerHigh, unfocusedContainerColor = colors.surfaceContainerHigh,
            focusedBorderColor = colors.onSurface, unfocusedBorderColor = colors.outline,
            focusedTextColor = colors.onSurface, unfocusedTextColor = colors.onSurface,
            cursorColor = colors.onSurface,
            focusedLeadingIconColor = colors.onSurface, unfocusedLeadingIconColor = colors.onSurface,
            focusedTrailingIconColor = colors.onSurface, unfocusedTrailingIconColor = colors.onSurface,
            focusedPlaceholderColor = colors.onSurfaceVariant, unfocusedPlaceholderColor = colors.onSurfaceVariant
        ))
}

@Composable
private fun WorkspaceHub(modifier: Modifier, hostName: String, active: WorkspaceRow?, canCreate: Boolean,
                         onAction: (ViewerAction) -> Unit, header: @Composable () -> Unit) {
    val send by rememberUpdatedState(onAction)
    fun dismiss() = send(WorkspaceAction.Dismiss)
    Surface(modifier.fillMaxSize().pointerInput(Unit) {
        awaitEachGesture {
            val first = awaitFirstDown(pass = PointerEventPass.Initial)
            var swipe: TabSwipe? = null
            while (true) {
                val changes = awaitPointerEvent(PointerEventPass.Initial).changes
                if (changes.size > 3 || changes.any { !it.pressed }) break
                if (changes.size < 3) {
                    if ((changes.first().position - first.position).getDistance() > viewConfiguration.touchSlop) break
                    continue
                }
                changes.forEach { it.consume() }
                val center = (changes[0].position + changes[1].position + changes[2].position) / 3f
                val point = Cursor(center.x, center.y)
                if (swipe == null) swipe = TabSwipe(point, density)
                else if (swipe.update(point) == 'p') {
                    dismiss()
                    break
                }
            }
        }
    }) {
        val session = active?.title?.ifBlank { "Unnamed session" }
        Column(Modifier.fillMaxSize().usableScreenPadding().imePadding().verticalScroll(rememberScrollState())
            .padding(16.dp), verticalArrangement = Arrangement.SpaceBetween) {
            Column(Modifier.padding(bottom = 24.dp)) {
                header()
                if (hostName.isNotBlank()) Text(hostName, style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.secondary, maxLines = 1, overflow = TextOverflow.Ellipsis)
                Text(session ?: "No active tab", style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant, maxLines = 2, overflow = TextOverflow.Ellipsis)
            }
            Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                N2tHorizonRule()
                MenuAction("New terminal", R.drawable.ic_add, enabled = canCreate,
                    detail = if (canCreate) null else "Creating a terminal requires write access.") {
                    send(ViewerCommand.NewTerminal)
                }
                for (item in listOf(ViewerCommand.Overview, ViewerCommand.Tree, ViewerCommand.Tabs)) {
                    N2tHairline()
                    MenuAction(item.label, item.icon) { send(item) }
                }
                N2tHairline()
                MenuAction(if (session == null) "Return to session" else "Return to $session",
                    R.drawable.ic_left, enabled = active != null, onClick = ::dismiss)
            }
        }
    }
}

@Composable
private fun SectionHeader(section: WorkspaceSection, count: Int, collapsible: Boolean, collapsed: Boolean,
                          toggle: () -> Unit) {
    val touch = if (!collapsible) Modifier else Modifier.heightIn(min = 48.dp)
        .clip(MaterialTheme.shapes.small)
        .clickable(role = Role.Button, onClickLabel = if (collapsed) "Expand" else "Collapse", onClick = toggle)
        .semantics { stateDescription = if (collapsed) "Collapsed" else "Expanded" }
    Row(Modifier.fillMaxWidth().then(touch).padding(vertical = 8.dp).semantics(mergeDescendants = true) {
        heading()
        if (section.local) contentDescription = "Local group, ${section.title}, $count"
    }, verticalAlignment = Alignment.CenterVertically) {
        if (section.local) Icon(Icons.Outlined.Folder, null, Modifier.padding(end = 8.dp).size(16.dp),
            tint = MaterialTheme.colorScheme.outline)
        N2tEyebrow(section.title, Modifier.weight(1f))
        Text(count.toString(), style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.outline)
        if (collapsible) {
            val angle by animateFloatAsState(if (collapsed) -90f else 0f, label = "Expand section")
            Icon(Icons.Outlined.ExpandMore, null, Modifier.rotate(angle))
        }
    }
}

@Composable
private fun SessionCard(row: WorkspaceRow, overview: Boolean, thumbnails: OverviewThumbnails<Bitmap>?, motion: Boolean,
                        menu: () -> Unit, invoke: (RowAction) -> Unit) {
    val reveal = when {
        RowAction.Detach in row.actions -> RowAction.Detach
        RowAction.Close in row.actions -> RowAction.Close
        else -> null
    }
    val haptic by rememberUpdatedState(LocalHapticFeedback.current)
    val distance = with(LocalDensity.current) { 96.dp.toPx() }
    var open by remember(reveal) { mutableStateOf(false) }
    var drag by remember(reveal, distance) { mutableStateOf<Float?>(null) }
    val target = if (open) -1f else 0f
    var settle by remember(reveal, distance) { mutableStateOf(Animatable(target)) }
    fun release(commit: Boolean) {
        val from = drag ?: return
        if (commit) {
            val next = from < -.5f
            if (next && !open) haptic.performHapticFeedback(HapticFeedbackType.KeyboardTap)
            open = next
        }
        // Start at the last finger position, even when the final move and release share a frame.
        settle = Animatable(from)
        drag = null
    }
    if (drag == null) LaunchedEffect(settle, target, motion) {
        if (!motion) settle.snapTo(target)
        else if (settle.value != target) settle.animateTo(target, workspaceSpring)
    }
    fun offset() = (drag ?: if (motion) settle.value else target) * distance
    val shape = if (overview) MaterialTheme.shapes.medium else RectangleShape
    val colors = MaterialTheme.colorScheme
    val swipe = if (reveal == null) Modifier else Modifier.pointerInput(distance, reveal) {
        detectHorizontalDragGestures(
            onDragStart = { drag = settle.value },
            onDragCancel = { release(false) },
            onDragEnd = { release(true) }
        ) { change, dx ->
            change.consume()
            drag = ((drag ?: settle.value) + dx / distance).coerceIn(-1f, 0f)
        }
    }
    Box(Modifier.fillMaxWidth().clip(shape).then(swipe)) {
        if (reveal != null && (open || drag != null || offset() < 0f)) {
            Surface(onClick = {
                open = false
                invoke(reveal)
            }, modifier = Modifier.matchParentSize(), enabled = open && drag == null,
                color = colors.secondaryContainer) {
                Box(contentAlignment = AbsoluteAlignment.CenterRight) {
                    Text(reveal.label, Modifier.padding(horizontal = 16.dp), style = MaterialTheme.typography.labelLarge)
                }
            }
        }
        Surface(modifier = Modifier.fillMaxWidth().absoluteOffset {
            IntOffset(offset().roundToInt(), 0)
        }, shape = shape, color = if (overview) colors.surfaceContainerHigh else colors.surface,
            border = if (overview && row.active) BorderStroke(1.dp, colors.primary) else null) {
            val touch = Modifier.combinedClickable(
                role = Role.Button, onClickLabel = when {
                    open -> "Hide actions"
                    row.spectator -> "Open read only"
                    else -> "Open session"
                },
                onClick = { if (open) open = false else invoke(if (row.spectator) RowAction.Spectate else RowAction.Open) },
                onLongClickLabel = "Session actions", onLongClick = menu
            ).semantics {
                if (row.active) stateDescription = "Active session"
                customActions = listOf(CustomAccessibilityAction("Session actions") {
                    menu()
                    true
                })
            }
            @Composable fun details() {
                if (row.detail.isNotBlank()) Text(row.detail, maxLines = 2, color = colors.onSurfaceVariant,
                    overflow = TextOverflow.Ellipsis, style = MaterialTheme.typography.bodySmall, fontSize = 12.5.sp)
                row.activity?.let { ActivityBadge(it) }
            }
            val title = row.title.ifBlank { "Unnamed session" }
            Column(touch) {
                if (overview) Box(Modifier.fillMaxWidth().aspectRatio(16f / 9f).background(colors.surfaceContainerLowest),
                    contentAlignment = Alignment.Center) {
                    val thumbnail = thumbnails?.get(row.key)
                    if (thumbnail != null) Image(thumbnail.asImageBitmap(), null, Modifier.fillMaxSize())
                    else Icon(painterResource(R.drawable.ic_terminal), null, tint = colors.outline)
                    N2tHairline(Modifier.align(Alignment.BottomCenter))
                }
                Row(Modifier.padding(vertical = if (overview) 0.dp else 8.dp),
                    verticalAlignment = Alignment.CenterVertically) {
                    if (!overview) Icon(painterResource(if (row.active) R.drawable.ic_check else R.drawable.ic_terminal),
                        null, tint = if (row.active) colors.primary else colors.outline)
                    Column(Modifier.weight(1f).padding(start = 12.dp)) {
                        Text(title, maxLines = 2, overflow = TextOverflow.Ellipsis,
                            color = if (row.active) colors.primary else colors.onSurface,
                            style = MaterialTheme.typography.titleMedium, fontSize = 15.sp)
                        if (!overview) details()
                    }
                    IconButton(menu, Modifier.size(48.dp)) {
                        Icon(painterResource(R.drawable.ic_more), "Actions for $title")
                    }
                }
                if (overview) Column(Modifier.padding(start = 12.dp, end = 12.dp, bottom = 12.dp)) { details() }
                else N2tHairline()
            }
        }
    }
}

@Composable
private fun ActivityBadge(activity: Long) {
    // Wire values from libn2t/n2t_activity.h.
    val (label, icon) = when (activity) {
        1L -> "Working" to Icons.Outlined.HourglassTop
        2L -> "Attention" to Icons.Outlined.Notifications
        4L -> "Error" to Icons.Outlined.ErrorOutline
        else -> return
    }
    val colors = MaterialTheme.colorScheme
    Badge(Modifier.padding(top = 4.dp), containerColor = when (activity) {
        2L -> colors.secondary
        4L -> colors.errorContainer
        else -> colors.tertiaryContainer
    }) {
        Icon(icon, null, Modifier.size(16.dp))
        Text(label, Modifier.padding(horizontal = 4.dp, vertical = 2.dp), style = MaterialTheme.typography.labelMedium)
    }
}

@Composable
private fun SessionMenu(row: WorkspaceRow, groups: List<String>, dismiss: () -> Unit,
                        prompt: (RowAction) -> Unit, send: (WorkspaceAction) -> Unit) {
    var grouping by remember { mutableStateOf(false) }
    Dialog(dismiss) {
        Surface(shape = MaterialTheme.shapes.extraLarge) {
            Column(Modifier.verticalScroll(rememberScrollState()).padding(horizontal = 16.dp, vertical = 20.dp)) {
                PanelTitle(if (grouping) "Local group" else row.title.ifBlank { "Unnamed session" }, dismiss)
                if (grouping) {
                    for (group in groups) {
                        MenuAction(group, if (group == row.group) R.drawable.ic_check else R.drawable.ic_folder) {
                            send(WorkspaceAction.LocalGroup(group, row))
                        }
                    }
                    if (row.group.isNotBlank()) MenuAction("Remove from group", R.drawable.ic_close) {
                        send(WorkspaceAction.LocalGroup("", row))
                    }
                    GroupForm(groups) { send(WorkspaceAction.LocalGroup(it, row)) }
                } else {
                    MenuAction("Move to local group", R.drawable.ic_folder) { grouping = true }
                    for (action in RowAction.entries) {
                        if (action != RowAction.Open && action !in row.actions) continue
                        val label = if (row.spectator && action == RowAction.Open) "Open for writing" else action.label
                        MenuAction(label, action.icon, destructive = action == RowAction.Stop) {
                            if (action.needsPrompt) prompt(action)
                            else send(WorkspaceAction.Session(row, action))
                        }
                    }
                }
            }
        }
    }
}

@Composable
internal fun QuickCreate(onDismiss: () -> Unit, onAction: (ViewerAction) -> Unit,
                         groups: List<String>, canCreate: Boolean, folders: Map<String, String>,
                         showFolders: Boolean = false) {
    var local by remember { mutableStateOf(false) }
    var picking by remember(showFolders) { mutableStateOf(showFolders) }
    BackHandler(local || (picking && !showFolders)) {
        local = false
        picking = false
    }
    if (picking) {
        Column(Modifier.padding(horizontal = 16.dp, vertical = 20.dp)) {
            PanelTitle("New terminal in folder", onDismiss)
            if (folders.isEmpty()) Text("No folders available on this host")
            LazyVerticalGrid(GridCells.Fixed(1)) {
                for ((id, label) in folders) {
                    item(key = id) {
                        MenuAction(label.ifBlank { id }, R.drawable.ic_folder, enabled = canCreate) {
                            onAction(WorkspaceAction.NewInFolder(id))
                        }
                    }
                }
            }
        }
        return
    }
    Column(Modifier.verticalScroll(rememberScrollState()).padding(horizontal = 16.dp, vertical = 20.dp)) {
        PanelTitle(if (local) "New local group" else "Quick create", onDismiss)
        if (local) {
            GroupForm(groups) { onAction(WorkspaceAction.LocalGroup(it)) }
        } else {
            if (canCreate) {
                val tab = ViewerCommand.NewTerminal
                MenuAction(tab.label, tab.icon) { onAction(tab) }
                MenuAction("New terminal in folder", R.drawable.ic_folder) { picking = true }
            }
            MenuAction("New local group", R.drawable.ic_add) { local = true }
        }
    }
}

@Composable
private fun GroupForm(groups: List<String>, create: (String) -> Unit) {
    var input by remember { mutableStateOf("") }
    val name = input.trim()
    val duplicate = groups.any { it.equals(name, ignoreCase = true) }
    Text("Groups are stored on this device.", style = MaterialTheme.typography.bodySmall)
    OutlinedTextField(input, { input = it }, Modifier.fillMaxWidth(), singleLine = true,
        label = { Text("Group name") }, isError = duplicate,
        supportingText = { if (duplicate) Text("This group already exists") })
    Button({ create(name) }, enabled = HostProfile.validName(name) && !duplicate) { Text("Create group") }
}

@Composable
internal fun SessionPrompt(row: WorkspaceRow, action: RowAction, dismiss: () -> Unit,
                           send: (WorkspaceAction.Session) -> Unit) {
    val name = row.title.ifBlank { "this session" }
    val rename = action == RowAction.Rename
    var input by remember(row.key) { mutableStateOf(row.title) }
    val valid = HostProfile.validName(input.trim()) && input.trim() != row.title &&
        input.trim().toByteArray().size <= 1800 && !input.trim().all { it in '0'..'9' }
    AlertDialog(onDismissRequest = dismiss,
        title = { Text(when (action) {
            RowAction.Rename -> "Rename session"
            RowAction.Close -> "Close $name?"
            else -> "Stop $name?"
        }) },
        text = {
            when (action) {
                RowAction.Rename -> OutlinedTextField(input, { input = it }, singleLine = true,
                    label = { Text("Session name") })
                RowAction.Close -> Text("Closing the last tab can end a nonpersistent session. Unsaved work may be lost.")
                else -> Text("This ends the session for all viewers. Unsaved work may be lost.")
            }
        },
        confirmButton = {
            TextButton({ send(WorkspaceAction.Session(row, action, if (rename) input.trim() else "")) },
                enabled = !rename || valid) {
                if (rename) Text("Rename")
                else Text(if (action == RowAction.Stop) "Stop for everyone" else "Close tab",
                    color = MaterialTheme.colorScheme.error)
            }
        }, dismissButton = { TextButton(dismiss) { Text("Cancel") } })
}

@Composable
internal fun PanelTitle(title: String, dismiss: () -> Unit, leading: @Composable (() -> Unit)? = null) {
    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
        leading?.invoke()
        Text(title, Modifier.weight(1f).semantics { heading() }, style = MaterialTheme.typography.titleLarge,
            maxLines = 2, overflow = TextOverflow.Ellipsis)
        IconButton(dismiss) { Icon(painterResource(R.drawable.ic_close), "Dismiss") }
    }
}

@Composable
internal fun MenuAction(label: String, icon: Int, enabled: Boolean = true,
                        destructive: Boolean = false, detail: String? = null, onClick: () -> Unit) {
    val colors = MaterialTheme.colorScheme
    val color = when {
        !enabled -> colors.onSurface.copy(alpha = .38f)
        destructive -> colors.error
        else -> colors.onSurface
    }
    Row(Modifier.fillMaxWidth().heightIn(min = 48.dp)
        .clickable(enabled = enabled, role = Role.Button, onClick = onClick).padding(vertical = 8.dp),
        verticalAlignment = Alignment.CenterVertically) {
        Icon(painterResource(icon), null, tint = color)
        Column(Modifier.padding(start = 16.dp)) {
            Text(label, color = color, style = MaterialTheme.typography.bodyLarge)
            if (detail != null) Text(detail, color = colors.onSurfaceVariant, style = MaterialTheme.typography.bodySmall,
                maxLines = 2, overflow = TextOverflow.Ellipsis)
        }
    }
}

internal fun MobileState.find(row: WorkspaceRow) = sessions.find { it.key.rowKey == row.key }

internal fun MobileSession.workspaceRow(tab: MobileTab?, group: String, active: Boolean, readOnly: Boolean): WorkspaceRow {
    val spectator = tab?.spectator == true || active && readOnly
    val detail = listOfNotNull(program.takeIf { it.isNotBlank() },
        if (persistent) "Persistent" else null, if (spectator) "Read only" else null,
        if (viewers > 1) "$viewers viewing" else null).joinToString(" · ")
    val actions = buildSet {
        add(RowAction.Open)
        add(RowAction.Spectate)
        if (!spectator) {
            add(RowAction.Rename)
            add(RowAction.Persist)
            if (tab != null) add(RowAction.Detach)
        }
        if (tab != null) add(RowAction.Close)
        if (!spectator) add(RowAction.Stop)
    }
    return WorkspaceRow(key.rowKey, name, detail, group, active, actions, spectator,
        open = tab != null || active, pinned = persistent, activity = activity,
        searchTerms = "#${key.id} · $viewers viewing")
}
