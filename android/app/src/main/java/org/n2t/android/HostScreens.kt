package org.n2t.android

import android.animation.ValueAnimator
import android.os.Build
import android.text.InputType
import android.view.inputmethod.EditorInfo
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.tween
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.relocation.BringIntoViewRequester
import androidx.compose.foundation.relocation.bringIntoViewRequester
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.input.TextFieldLineLimits
import androidx.compose.foundation.text.input.TextFieldState
import androidx.compose.foundation.text.input.TextObfuscationMode
import androidx.compose.foundation.text.input.clearText
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.ExperimentalComposeUiApi
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.platform.InterceptPlatformTextInput
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.semantics.*
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView

private val placeholderFingerprint = Regex("""SHA256:(.)\1{42}""")
private val actionSize = Modifier.fillMaxWidth().heightIn(min = 48.dp)

// Animate only the incoming page. Never retain the previous credential screen for a transition.
@Composable
internal fun Modifier.pageEntrance(): Modifier {
    if (!ValueAnimator.areAnimatorsEnabled()) return this
    val offset = remember { Animatable(12f) }
    LaunchedEffect(Unit) { offset.animateTo(0f, tween(180)) }
    return graphicsLayer { translationY = offset.value.dp.toPx() }
}

@Composable
private fun Heading(title: String) {
    Text(title, Modifier.semantics { heading() }, style = MaterialTheme.typography.headlineSmall)
}

@Composable
private fun Status(message: String) {
    if (message.isNotEmpty()) Text(message, Modifier.semantics { liveRegion = LiveRegionMode.Polite },
        color = MaterialTheme.colorScheme.secondary)
}

@Composable
private fun Section(title: String, content: @Composable ColumnScope.() -> Unit) {
    Column(Modifier.fillMaxWidth(), verticalArrangement = Arrangement.spacedBy(12.dp)) {
        N2tHairline()
        N2tEyebrow(title)
        content()
    }
}

@Composable
private fun ActionLabel(icon: Int, label: String) {
    Icon(painterResource(icon), null)
    Spacer(Modifier.width(8.dp))
    Text(label)
}

// onAdd and onMore open the activity's action sheets. onOpen routes by transport and pin state.
@Composable
internal fun HostsScreen(
    profiles: List<HostProfile>, lastUsed: Int, message: String,
    onScan: () -> Unit, onAdd: () -> Unit, onReport: () -> Unit, onDemo: () -> Unit, onPrivacy: () -> Unit,
    onOpen: (HostProfile) -> Unit, onMore: (HostProfile, String) -> Unit
) {
    Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
        Column(Modifier.pageEntrance(), horizontalAlignment = Alignment.CenterHorizontally) {
            val width = Modifier.widthIn(max = 640.dp).fillMaxWidth()
            Row(width.padding(start = 16.dp, end = 8.dp, top = 4.dp, bottom = 4.dp),
                horizontalArrangement = Arrangement.SpaceBetween, verticalAlignment = Alignment.CenterVertically) {
                AndroidView({ N2tTheme(it).wordmark() }, Modifier.size(76.dp, 28.dp))
                Spacer(Modifier.weight(1f))
                TextButton(onPrivacy) { Text("Privacy policy") }
                IconButton(onClick = onReport, modifier = Modifier.size(48.dp)) {
                    Icon(painterResource(R.drawable.ic_report), "Report a problem",
                        tint = MaterialTheme.colorScheme.onSurfaceVariant)
                }
            }
            N2tHorizonRule(width)
            var dismissed by remember(message) { mutableStateOf(false) }
            val empty = profiles.isEmpty()
            Box(width.weight(1f)) {
                LazyColumn(Modifier.fillMaxSize(),
                    contentPadding = PaddingValues(16.dp, 16.dp, 16.dp, if (empty) 16.dp else 80.dp),
                    verticalArrangement = if (empty) Arrangement.Center else Arrangement.Top) {
                    if (message.isNotEmpty() && !dismissed) item {
                        HostNotice(message) { dismissed = true }
                    }
                    item {
                        if (empty) EmptyHosts(onScan, onAdd, onDemo)
                        else Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically) {
                            N2tEyebrow("Hosts")
                            TextButton(onDemo) { Text("Try offline demo") }
                        }
                    }
                    // Storage order must stay intact for HostProfiles.save's stale-write check.
                    val recent = profiles.getOrNull(lastUsed)
                    items(profiles.size) { position ->
                        val index = when {
                            recent == null || position > lastUsed -> position
                            position == 0 -> lastUsed
                            else -> position - 1
                        }
                        if (position > 0) N2tHairline()
                        HostRow(profiles[index], profiles, index == lastUsed, onOpen, onMore)
                    }
                }
                if (!empty) Row(Modifier.align(Alignment.BottomEnd).padding(16.dp),
                    horizontalArrangement = Arrangement.spacedBy(8.dp), verticalAlignment = Alignment.CenterVertically) {
                    HostAction(onScan, Modifier.weight(1f, fill = false)) {
                        ActionLabel(R.drawable.ic_qr, "Scan QR")
                    }
                    FloatingAddButton("Add host", onAdd)
                }
            }
        }
    }
}

@Composable
private fun HostNotice(message: String, onDismiss: () -> Unit) {
    Surface(Modifier.padding(bottom = 16.dp), shape = MaterialTheme.shapes.medium,
        color = MaterialTheme.colorScheme.errorContainer) {
        Row(Modifier.padding(start = 16.dp), verticalAlignment = Alignment.CenterVertically) {
            Text(message, Modifier.weight(1f).padding(vertical = 12.dp)
                .semantics { liveRegion = LiveRegionMode.Polite }, style = MaterialTheme.typography.bodyMedium)
            IconButton(onDismiss, Modifier.size(48.dp)) {
                Icon(painterResource(R.drawable.ic_close), "Dismiss message")
            }
        }
    }
}

@Composable
private fun EmptyHosts(onScan: () -> Unit, onAdd: () -> Unit, onDemo: () -> Unit) {
    Column(Modifier.fillMaxWidth(), horizontalAlignment = Alignment.CenterHorizontally) {
        Button(onScan, Modifier.heightIn(min = 48.dp)) { ActionLabel(R.drawable.ic_qr, "Scan QR") }
        TextButton(onAdd, Modifier.heightIn(min = 48.dp)) { Text("Add host") }
        TextButton(onDemo, Modifier.heightIn(min = 48.dp)) { Text("Try offline demo") }
    }
}

@Composable
private fun HostAction(onClick: () -> Unit, modifier: Modifier, content: @Composable () -> Unit) {
    val colors = MaterialTheme.colorScheme
    Surface(onClick = onClick, modifier = modifier.semantics { role = Role.Button },
        shape = CircleShape, color = colors.surfaceContainerHigh, contentColor = colors.onSurface,
        border = BorderStroke(1.dp, colors.outlineVariant), tonalElevation = 2.dp) {
        Row(Modifier.sizeIn(minWidth = 48.dp, minHeight = 48.dp).padding(horizontal = 12.dp),
            horizontalArrangement = Arrangement.Center, verticalAlignment = Alignment.CenterVertically) {
            ProvideTextStyle(MaterialTheme.typography.labelLarge, content)
        }
    }
}

@Composable
internal fun FloatingAddButton(
    description: String,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    HostAction(onClick, modifier.size(48.dp)) {
        Icon(painterResource(R.drawable.ic_add), description)
    }
}

@Composable
private fun HostRow(profile: HostProfile, profiles: List<HostProfile>, recent: Boolean,
                    onOpen: (HostProfile) -> Unit, onMore: (HostProfile, String) -> Unit) {
    val endpoint = profile.cardEndpoint(profiles)
    val name = if (endpoint == null) profile.name else "${profile.name} · $endpoint"
    val ssh = profile.sshUser != null
    val needsPin = profile.sshHostKey?.matches(placeholderFingerprint) == true
    val action = when {
        needsPin -> "Edit host"
        ssh -> "Open workspace on"
        else -> "Browse standalone sessions on"
    }
    val transport = when {
        profile.irohId != null -> if (IrohBridge.supported) "SSH · P2P" else "SSH · P2P unavailable"
        ssh -> "SSH"
        else -> "TCP"
    }
    val detail = transport + endpoint?.let { " · $it" }.orEmpty()
    Row(Modifier.fillMaxWidth(), verticalAlignment = Alignment.CenterVertically) {
        Column(Modifier.weight(1f).clickable(onClickLabel = "$action $name") { onOpen(profile) }
            .semantics { if (recent) stateDescription = "Last used" }
            .padding(vertical = 16.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text(profile.name, Modifier.weight(1f, fill = false), style = MaterialTheme.typography.titleMedium,
                    maxLines = 2, overflow = TextOverflow.Ellipsis)
                if (recent) Spacer(Modifier.padding(start = 8.dp).size(6.dp)
                    .background(MaterialTheme.colorScheme.primary, CircleShape))
            }
            Text(detail, style = MaterialTheme.typography.labelMedium, fontFamily = FontFamily.Monospace,
                color = MaterialTheme.colorScheme.secondary)
            if (needsPin) Text("Verify SSH fingerprint", color = MaterialTheme.colorScheme.secondary)
        }
        IconButton(onClick = { onMore(profile, name) }, modifier = Modifier.size(48.dp)) {
            Icon(painterResource(R.drawable.ic_more), "More actions for $name",
                tint = MaterialTheme.colorScheme.onSurfaceVariant)
        }
    }
}

// MainActivity already applies system bar and IME insets to the parent.
@Composable
private fun Form(title: String, footer: @Composable () -> Unit = {}, content: @Composable ColumnScope.() -> Unit) {
    Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
        Column(Modifier.pageEntrance(), horizontalAlignment = Alignment.CenterHorizontally) {
            val width = Modifier.widthIn(max = 640.dp).fillMaxWidth()
            Column(width.weight(1f).verticalScroll(rememberScrollState())
                .padding(16.dp), verticalArrangement = Arrangement.spacedBy(16.dp)) {
                Heading(title)
                content()
            }
            Box(width) { footer() }
        }
    }
}

@Composable
private fun Check(label: String, checked: Boolean, enabled: Boolean, change: (Boolean) -> Unit) {
    Row(actionSize.toggleable(checked, enabled = enabled, role = Role.Checkbox, onValueChange = change),
        verticalAlignment = Alignment.CenterVertically) {
        Checkbox(checked, onCheckedChange = null, enabled = enabled)
        Spacer(Modifier.width(12.dp))
        Text(label)
    }
}

@Composable
private fun Identity(value: String) {
    Surface(Modifier.fillMaxWidth(), shape = MaterialTheme.shapes.medium,
        color = MaterialTheme.colorScheme.surfaceContainerLow) {
        Text(value, Modifier.padding(12.dp), style = MaterialTheme.typography.bodyMedium,
            fontFamily = FontFamily.Monospace)
    }
}

@Composable
private fun DeviceKey(publicKey: String?, busy: Boolean, onCopyKey: (String) -> Unit) {
    Section("Device SSH key") {
        Text("Add this device’s public key to ~/.ssh/authorized_keys on the host.")
        if (publicKey != null) {
            Identity(publicKey)
            FilledTonalButton({ onCopyKey(publicKey) }, actionSize, enabled = !busy) {
                ActionLabel(R.drawable.ic_paste, "Copy SSH public key")
            }
        }
    }
}

// Use in-memory TextFieldState only. A credential draft must never enter a saved-state bundle.
private class Field(initial: String = "") {
    val state = TextFieldState(initial)
    val focus = FocusRequester()
    var error by mutableStateOf<String?>(null)
    val value get() = state.text.toString().trim()

    fun invalid(message: String) {
        error = message
        focus.requestFocus()
    }
}

@OptIn(ExperimentalComposeUiApi::class, ExperimentalMaterial3Api::class)
@Composable
private fun Field.Input(label: String, busy: Boolean, type: KeyboardType = KeyboardType.Text,
                        last: Boolean = false, hint: String? = null) {
    val modifier = Modifier.fillMaxWidth().focusRequester(focus)
    LaunchedEffect(state.text) { error = null }
    val support: (@Composable () -> Unit)? = (error ?: hint)?.let { message ->
        { Text(message, Modifier.semantics { if (error != null) liveRegion = LiveRegionMode.Polite }) }
    }
    val keyboard = KeyboardOptions(autoCorrectEnabled = false, keyboardType = type,
        imeAction = if (last) ImeAction.Done else ImeAction.Next)
    InterceptPlatformTextInput(interceptor = { request, next ->
        next.startInputMethod { info ->
            request.createInputConnection(info).also {
                info.imeOptions = info.imeOptions or EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING or
                    EditorInfo.IME_FLAG_NO_EXTRACT_UI
                if (type == KeyboardType.Text) info.inputType = info.inputType or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
            }
        }
    }) {
        if (type == KeyboardType.Password) {
            OutlinedSecureTextField(state, modifier, enabled = !busy, label = { Text(label) }, supportingText = support,
                isError = error != null, keyboardOptions = keyboard, textObfuscationMode = TextObfuscationMode.Hidden)
        } else {
            OutlinedTextField(state, modifier, enabled = !busy, label = { Text(label) }, supportingText = support,
                isError = error != null, keyboardOptions = keyboard, lineLimits = TextFieldLineLimits.SingleLine)
        }
    }
}

@Composable
internal fun PasteUriScreen(message: String, onReview: (String) -> Unit, onCancel: () -> Unit) {
    val uri = remember { Field() }
    val focus = LocalFocusManager.current
    Form("Paste URI") {
        Status(message)
        uri.Input("Pairing URI", false, KeyboardType.Password, last = true)
        Button({
            val input = uri.state.text.toString()
            uri.state.clearText()
            focus.clearFocus()
            onReview(input)
        }, actionSize) { Text("Review") }
        TextButton(onCancel, actionSize) { Text("Cancel") }
    }
}

private class HostDraft(private val saved: HostProfile?, private val ssh: Boolean) {
    val name = Field(saved?.name.orEmpty())
    val host = Field(saved?.host.orEmpty())
    val altHost = Field(saved?.altHost.orEmpty())
    val irohId = if (ssh && saved != null) Field(saved.irohId.orEmpty()) else null
    var advanced by mutableStateOf(false)
    val port = Field((saved?.port ?: if (ssh) 22 else 7420).toString())
    val login = Field(saved?.sshUser.orEmpty())
    val psk = Field()
    val pin = Field()
    val savedPin = saved?.let { it.sshHostKey ?: it.pin }
    val needsPin = savedPin == null || placeholderFingerprint.matches(savedPin)
    var replace by mutableStateOf(needsPin)

    fun validP2p(): Boolean {
        val field = irohId ?: return true
        if (field.value.isEmpty() || PairUri.irohId.matches(field.value)) return true
        field.invalid("Enter a 52-character lowercase z-base-32 ID")
        return false
    }

    fun verify(submit: (HostProfile) -> Unit) {
        val address = host.value
        val title = name.value.ifEmpty { address }
        val number = port.state.text.toString().toIntOrNull()
        val key = if (replace) pin.value else requireNotNull(savedPin)
        when {
            !HostProfile.validHost(address) -> host.invalid("Enter a host name or IP address")
            !HostProfile.validName(title) -> name.invalid("Enter a valid profile name")
            number == null || number !in 1..65535 -> port.invalid("Use a port from 1 to 65535")
            ssh -> {
                val alternate = altHost.value.ifEmpty { null }
                if (alternate != null && !PairUri.validAlternate(address, alternate))
                    return altHost.invalid("Enter a different host name or IP address")
                if (!validP2p()) return
                val endpoint = irohId?.value?.ifEmpty { null }
                val user = login.value
                if (!HostProfile.validHost(user) || user.startsWith('-'))
                    return login.invalid("Enter a valid SSH user")
                if (placeholderFingerprint.matches(key))
                    return pin.invalid("Enter a verified SSH fingerprint instead of the placeholder")
                val profile = try {
                    HostProfile(title, address, number, "", "", user, key, alternate, endpoint)
                } catch (_: IllegalArgumentException) {
                    return pin.invalid("Enter SHA256: followed by 43 base64 characters")
                }
                submit(profile)
            }
            !HostProfile.hex.matches(key) -> pin.invalid("Enter 64 hex digits")
            else -> {
                val secret = psk.value.ifEmpty { saved?.psk.orEmpty() }
                if (!HostProfile.hex.matches(secret)) return psk.invalid("Enter 64 hex digits")
                submit(HostProfile(title, address, number, key, secret))
            }
        }
    }
}

// onVerify receives a locally validated candidate. The activity owns trust prompts, verification and storage.
@Composable
internal fun HostEditorScreen(
    saved: HostProfile?, ssh: Boolean, busy: Boolean, status: String, publicKey: String?,
    onCopyKey: (String) -> Unit, onVerify: (HostProfile) -> Unit, onDelete: () -> Unit, onCancel: () -> Unit
) = key(saved, ssh) {
    require(saved == null || ssh == (saved.sshUser != null))
    val draft = remember { HostDraft(saved, ssh) }
    val focus = LocalFocusManager.current
    val transport = if (ssh) "SSH" else "TCP"
    val title = if (saved == null) "Add $transport host" else "Edit $transport host"
    Form(title, footer = {
        Column(Modifier.background(MaterialTheme.colorScheme.surfaceContainerLow)) {
            N2tHairline()
            Row(Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 8.dp),
                horizontalArrangement = Arrangement.spacedBy(12.dp), verticalAlignment = Alignment.CenterVertically) {
                TextButton(onCancel, Modifier.heightIn(min = 48.dp)) { Text("Cancel") }
                Button({
                    draft.verify {
                        focus.clearFocus()
                        onVerify(it)
                    }
                }, Modifier.weight(1f).heightIn(min = 48.dp), enabled = !busy) { Text("Verify and save") }
            }
        }
    }) {
        Section("Connection") {
            draft.name.Input("Profile name", busy, hint = "Optional. Defaults to the host address.")
            draft.host.Input("Host", busy)
            if (ssh) draft.altHost.Input("Alternate host", busy, hint = "Optional second address, such as a Tailscale name.")
            draft.port.Input("Port", busy, KeyboardType.Number)
            if (ssh) draft.login.Input("SSH user", busy, last = !draft.replace)
            draft.irohId?.let { field ->
                if (!draft.advanced) ReviewRow("P2P", p2pStatus(field.value.ifEmpty { null }, saved?.irohId))
                TextButton({
                    // Keep invalid input visible so validation can always focus the field.
                    if (!draft.advanced || draft.validP2p()) draft.advanced = !draft.advanced
                }, actionSize.semantics {
                    stateDescription = if (draft.advanced) "Expanded" else "Collapsed"
                }, enabled = !busy) { Text(if (draft.advanced) "Hide advanced" else "Advanced") }
                if (draft.advanced) field.Input("Iroh P2P ID", busy, last = !draft.replace,
                    hint = "Optional. Leave blank to disable P2P.")
            }
        }
        Section("Host identity") {
            if (!ssh) draft.psk.Input(if (saved == null) "PSK" else "New PSK",
                busy, KeyboardType.Password, last = !draft.replace,
                hint = if (saved == null) "64 hex digits." else "64 hex digits. Leave blank to keep the saved PSK.")
            if (draft.savedPin != null) {
                Identity("Saved $transport pin\n${draft.savedPin}")
                Check("Replace $transport pin", draft.replace, !busy && !draft.needsPin) {
                    draft.replace = it
                    draft.pin.state.clearText()
                    draft.pin.error = null
                }
            }
            if (draft.replace) {
                Text(if (ssh) "Get the SSH host key fingerprint through a trusted channel."
                    else "Verify the server public key through a trusted channel before entering it here.",
                    color = MaterialTheme.colorScheme.onSurfaceVariant)
                draft.pin.Input(if (ssh) "SSH fingerprint" else "Server pin", busy, last = true,
                    hint = if (ssh) "SHA256: followed by 43 base64 characters." else "64 hex digits.")
            }
        }
        if (ssh) DeviceKey(publicKey, busy, onCopyKey)
        if (status.isNotEmpty()) {
            val message = remember { BringIntoViewRequester() }
            Box(Modifier.bringIntoViewRequester(message)) { Status(status) }
            LaunchedEffect(status) { message.bringIntoView() }
        }
        if (saved != null) {
            N2tHairline()
            TextButton(onDelete, actionSize, enabled = !busy,
                colors = ButtonDefaults.textButtonColors(contentColor = MaterialTheme.colorScheme.error)) {
                ActionLabel(R.drawable.ic_stop, "Delete host")
            }
        }
    }
}

private fun p2pStatus(id: String?, savedId: String?, keepSaved: Boolean = false,
                      available: Boolean = IrohBridge.supported): String {
    if (id == null && !keepSaved) return if (savedId == null) "Not configured" else "Saved route will be removed"
    val availability = if (available) "Available" else "Unavailable on this device"
    return when {
        savedId == null -> availability
        keepSaved -> "$availability · keeping saved route"
        id != savedId -> "$availability · replaces saved route"
        else -> "$availability · matches saved route"
    }
}

internal fun HostProfile.p2pStatus(saved: HostProfile?, fromScan: Boolean, available: Boolean = IrohBridge.supported) =
    p2pStatus(irohId, saved?.irohId,
        fromScan && irohId == null && saved?.irohId != null && canMergeScan(saved), available)

internal fun HostProfile.addresses(saved: HostProfile? = null, fromScan: Boolean = false) = "Host · $host\n" +
    altHost?.let { "Alternate host · $it\n" }.orEmpty() +
    "Port · $port" + if (sshUser != null) "\nP2P · ${p2pStatus(saved, fromScan)}" else ""

@Composable
private fun ReviewRow(label: String, value: String) {
    Row(Modifier.fillMaxWidth().semantics(mergeDescendants = true) {},
        horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        Text(label, Modifier.weight(1f), style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant)
        Text(value, Modifier.weight(2f), style = MaterialTheme.typography.bodyMedium,
            fontFamily = FontFamily.Monospace)
    }
}

@Composable
private fun ReviewAddresses(profile: HostProfile) {
    ReviewRow("Host", profile.host)
    profile.altHost?.let { ReviewRow("Alternate", it) }
    ReviewRow("Port", profile.port.toString())
}

// The enrollment token stays in the activity. onVerify gets the candidate and original saved instance.
@Composable
internal fun PairingReviewScreen(
    incoming: HostProfile, profiles: List<HostProfile>, enrolling: Boolean,
    busy: Boolean, status: String, publicKey: String?, onCopyKey: (String) -> Unit,
    onVerify: (HostProfile, HostProfile?) -> Unit, onCancel: () -> Unit
) {
    val ssh = incoming.sshUser != null
    val matches = profiles.filter(incoming::sameEndpoint)
    val savedRoute = incoming.savedP2pRoute(profiles)
    val saved = savedRoute?.takeIf { incoming.irohId == null }
        ?: matches.firstOrNull { sameHost(it.host, incoming.host) } ?: matches.firstOrNull()
    val conflict = matches.size > 1 &&
        (incoming.altHost == null || matches.any { it.sshHostKey != saved?.sshHostKey } ||
            matches.mapNotNull { it.irohId }.distinct().size > 1)
    require(!enrolling || ssh)
    Form("Review pairing") {
        Section(if (ssh) "SSH host" else "TCP host") {
            ReviewAddresses(incoming)
            incoming.sshUser?.let { ReviewRow("User", it) }
            if (ssh && !conflict) ReviewRow("P2P", incoming.p2pStatus(savedRoute, fromScan = true))
            N2tHairline()
            val label = if (ssh) "Fingerprint" else "Server pin"
            ReviewRow(label, incoming.sshHostKey ?: incoming.pin)
            for (match in matches) {
                Text("Saved identity for ${match.name}", color = MaterialTheme.colorScheme.secondary)
                ReviewRow(label, match.sshHostKey ?: match.pin)
            }
        }
        if (conflict || incoming.sshHostKey?.matches(placeholderFingerprint) == true) {
            Status(if (conflict) "Several saved profiles match this address. Resolve duplicates before importing."
                else "Replace the placeholder with a verified SSH host key fingerprint. Nothing saved.")
            TextButton(onCancel, actionSize) { Text("Hosts") }
            return@Form
        }
        if (matches.size > 1) Text("Saving will merge these profiles into ${saved?.name}.")
        if (saved != null && incoming.keepsSavedRoutes(saved)) {
            Section("Keeping both saved addresses") { ReviewAddresses(saved) }
        }
        Text("Verify the identity through a trusted channel before saving.")
        if (enrolling) Text("Pairing authorizes this device’s SSH key on the host and opens a managed workspace.")
        else if (ssh) DeviceKey(publicKey, busy, onCopyKey)
        Status(status)
        Button({
            onVerify(if (saved == null) incoming else incoming.copy(name = saved.name), saved)
        }, actionSize, enabled = !busy) { Text(if (enrolling) "Pair & Connect" else "Verify and save") }
        TextButton(onCancel, actionSize) { Text("Cancel") }
    }
}

// Supply nativeIdentity and NativeClient.latencySummary only. Both actions receive the exact preview.
@Composable
internal fun ReportPreviewScreen(
    native: String?, kernel: String?, trackpad: Boolean, scale: ScalePreset,
    timingSummary: (() -> String?)?, onCopy: (String) -> Unit, onOpenGitHub: (String) -> Unit, onClose: () -> Unit
) {
    Form("Report a problem") {
        if (native == null) Status("Preparing report offline…")
        else {
            Text("Prepared offline. Review the preview before opening GitHub. Your browser and GitHub will receive the report.")
            var timing by remember(timingSummary != null) { mutableStateOf<String?>(null) }
            if (timingSummary != null) {
                Check("Include timing averages and percentiles", timing != null, true) {
                    timing = if (it) timingSummary().orEmpty() else null
                }
                if (timing?.isBlank() == true) Status("No timing samples available yet")
            }
            val metrics = LocalContext.current.resources.displayMetrics
            val preview = androidReport(native, Build.VERSION.RELEASE, Build.VERSION.SDK_INT, kernel,
                metrics.widthPixels, metrics.heightPixels, metrics.densityDpi, trackpad, scale, timing)
            Section("Preview") { Identity(preview) }
            FilledTonalButton({ onCopy(preview) }, actionSize) { ActionLabel(R.drawable.ic_paste, "Copy report") }
            OutlinedButton({ onOpenGitHub(preview) }, actionSize) {
                ActionLabel(R.drawable.ic_report, "Open prefilled issue on GitHub")
            }
        }
        TextButton(onClose, actionSize) { Text("Close") }
    }
}
