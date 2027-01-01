package org.n2t.android

import android.animation.ValueAnimator
import android.os.Build
import android.text.InputType
import android.view.inputmethod.EditorInfo
import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.tween
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.toggleable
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
import androidx.compose.ui.text.font.FontWeight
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
    Text(title, Modifier.semantics { heading() }, style = MaterialTheme.typography.headlineSmall,
        fontWeight = FontWeight.Bold)
}

@Composable
private fun Status(message: String) {
    if (message.isNotEmpty()) Text(message, Modifier.semantics { liveRegion = LiveRegionMode.Polite },
        color = MaterialTheme.colorScheme.secondary)
}

@Composable
private fun Section(title: String, content: @Composable ColumnScope.() -> Unit) {
    Surface(Modifier.fillMaxWidth(), shape = MaterialTheme.shapes.large) {
        Column(Modifier.padding(16.dp), verticalArrangement = Arrangement.spacedBy(12.dp)) {
            Text(title, Modifier.semantics { heading() }, style = MaterialTheme.typography.titleMedium,
                color = MaterialTheme.colorScheme.secondary)
            content()
        }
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
    onScan: () -> Unit, onAdd: () -> Unit, onReport: () -> Unit,
    onOpen: (HostProfile) -> Unit, onMore: (HostProfile, String) -> Unit
) {
    Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
        Column(Modifier.pageEntrance(), horizontalAlignment = Alignment.CenterHorizontally) {
            LazyColumn(Modifier.widthIn(max = 640.dp).fillMaxWidth().weight(1f),
                contentPadding = PaddingValues(16.dp), verticalArrangement = Arrangement.spacedBy(12.dp)) {
                item {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        AndroidView({ N2tTheme(it).wordmark() }, Modifier.weight(1f).height(32.dp))
                        IconButton(onClick = onReport) {
                            Icon(painterResource(R.drawable.ic_report), "Report a problem")
                        }
                    }
                    Heading("Hosts")
                    Status(message)
                }
                if (profiles.isEmpty()) item {
                    Section("Pair your first host") {
                        Text("Scan a pairing QR code from your host. Use Add host to paste a pairing URI or add an SSH or TCP host manually.")
                        Text("SSH opens a managed workspace. TCP lets you pick a standalone session.",
                            color = MaterialTheme.colorScheme.onSurfaceVariant)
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
                    HostCard(profiles[index], profiles, index == lastUsed, onOpen, onMore)
                }
            }
            Surface {
                Row(Modifier.widthIn(max = 640.dp).fillMaxWidth().padding(16.dp),
                    horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                    val button = Modifier.weight(1f).heightIn(min = 52.dp)
                    Button(onScan, button, contentPadding = PaddingValues(8.dp)) {
                        ActionLabel(R.drawable.ic_qr, "Scan QR")
                    }
                    FilledTonalButton(onAdd, button, contentPadding = PaddingValues(8.dp)) {
                        ActionLabel(R.drawable.ic_add, "Add host")
                    }
                }
            }
        }
    }
}

@Composable
private fun HostCard(profile: HostProfile, profiles: List<HostProfile>, recent: Boolean,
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
    val detail = (if (ssh) "SSH" else "TCP") + if (recent) " · Last used" else ""
    Surface(shape = MaterialTheme.shapes.large) {
        Row(Modifier.fillMaxWidth().padding(end = 8.dp), verticalAlignment = Alignment.CenterVertically) {
            Column(Modifier.weight(1f).clickable(onClickLabel = "$action $name") { onOpen(profile) }
                .padding(16.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                Text(profile.name, style = MaterialTheme.typography.titleMedium, maxLines = 2,
                    overflow = TextOverflow.Ellipsis)
                Text(detail, style = MaterialTheme.typography.labelLarge,
                    color = if (ssh) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.secondary)
                if (endpoint != null) Text(endpoint, color = MaterialTheme.colorScheme.onSurfaceVariant)
                if (needsPin) Text("Verify SSH fingerprint", color = MaterialTheme.colorScheme.secondary)
            }
            IconButton(onClick = { onMore(profile, name) }) {
                Icon(painterResource(R.drawable.ic_more), "More actions for $name")
            }
        }
    }
}

// MainActivity already applies system bar and IME insets to the parent.
@Composable
private fun Form(title: String, content: @Composable ColumnScope.() -> Unit) {
    Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
        Box(Modifier.pageEntrance(), contentAlignment = Alignment.TopCenter) {
            Column(Modifier.widthIn(max = 640.dp).fillMaxWidth().verticalScroll(rememberScrollState())
                .padding(16.dp), verticalArrangement = Arrangement.spacedBy(16.dp)) {
                Heading(title)
                content()
            }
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
                        last: Boolean = false) {
    val modifier = Modifier.fillMaxWidth().focusRequester(focus)
    LaunchedEffect(state.text) { error = null }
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
            OutlinedSecureTextField(state, modifier, enabled = !busy, label = { Text(label) },
                isError = error != null, keyboardOptions = keyboard, textObfuscationMode = TextObfuscationMode.Hidden)
        } else {
            OutlinedTextField(state, modifier, enabled = !busy, label = { Text(label) },
                isError = error != null, keyboardOptions = keyboard, lineLimits = TextFieldLineLimits.SingleLine)
        }
    }
    error?.let { message ->
        Text(message, Modifier.semantics { liveRegion = LiveRegionMode.Polite }, color = MaterialTheme.colorScheme.error)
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
    val port = Field((saved?.port ?: if (ssh) 22 else 7420).toString())
    val login = Field(saved?.sshUser.orEmpty())
    val psk = Field()
    val pin = Field()
    val savedPin = saved?.let { it.sshHostKey ?: it.pin }
    val needsPin = savedPin == null || placeholderFingerprint.matches(savedPin)
    var replace by mutableStateOf(needsPin)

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
                val user = login.value
                if (!HostProfile.validHost(user) || user.startsWith('-'))
                    return login.invalid("Enter a valid SSH user")
                if (placeholderFingerprint.matches(key))
                    return pin.invalid("Enter a verified SSH fingerprint instead of the placeholder")
                val profile = try {
                    HostProfile(title, address, number, "", "", user, key, alternate)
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
    Form(if (saved == null) "Add $transport host" else "Edit $transport host") {
        Section("Connection") {
            draft.name.Input("Profile name (optional)", busy)
            draft.host.Input("Host", busy)
            if (ssh) draft.altHost.Input("Alternate host (e.g. Tailscale)", busy)
            draft.port.Input("Port", busy, KeyboardType.Number)
            if (ssh) draft.login.Input("SSH user", busy, last = !draft.replace)
        }
        Section("Host identity") {
            if (!ssh) draft.psk.Input(
                if (saved == null) "PSK (64 hex digits)" else "New PSK (blank keeps saved PSK)",
                busy, KeyboardType.Password, last = !draft.replace)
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
                    else "Verify the server public key through a trusted channel before entering it here.")
                draft.pin.Input(if (ssh) "SSH host key fingerprint (SHA256:…)" else "Verified server pin (64 hex digits)",
                    busy, last = true)
            }
        }
        if (ssh) DeviceKey(publicKey, busy, onCopyKey)
        Status(status)
        Button({
            draft.verify {
                focus.clearFocus()
                onVerify(it)
            }
        }, actionSize, enabled = !busy) { Text("Verify and save") }
        if (saved != null) {
            FilledTonalButton(onDelete, actionSize, enabled = !busy,
                colors = ButtonDefaults.filledTonalButtonColors(
                    containerColor = MaterialTheme.colorScheme.errorContainer,
                    contentColor = MaterialTheme.colorScheme.onErrorContainer)) {
                ActionLabel(R.drawable.ic_stop, "Delete host")
            }
        }
        TextButton(onCancel, actionSize) { Text("Cancel") }
    }
}

internal fun HostProfile.addresses() = "Host · $host\n" +
    altHost?.let { "Alternate host · $it\n" }.orEmpty() + "Port · $port"

// The enrollment token stays in the activity. onVerify gets the candidate and original saved instance.
@Composable
internal fun PairingReviewScreen(
    incoming: HostProfile, profiles: List<HostProfile>, enrolling: Boolean,
    busy: Boolean, status: String, publicKey: String?, onCopyKey: (String) -> Unit,
    onVerify: (HostProfile, HostProfile?) -> Unit, onCancel: () -> Unit
) {
    val matches = profiles.filter(incoming::sameEndpoint)
    val saved = matches.firstOrNull { sameHost(it.host, incoming.host) } ?: matches.firstOrNull()
    val conflict = matches.size > 1 &&
        (incoming.altHost == null || matches.any { it.sshHostKey != saved?.sshHostKey })
    val ssh = incoming.sshUser != null
    require(!enrolling || ssh)
    Form("Review pairing") {
        Section("Host identity") {
            val identity = if (ssh) "SSH user · ${incoming.sshUser}\nHost key fingerprint\n${incoming.sshHostKey}"
                else "TCP server pin\n${incoming.pin}"
            Identity("${incoming.addresses()}\n$identity")
            for (match in matches) Identity("Saved identity for ${match.name}\n${match.sshHostKey ?: match.pin}")
        }
        if (conflict || incoming.sshHostKey?.matches(placeholderFingerprint) == true) {
            Status(if (conflict) "Several saved profiles match this address. Resolve duplicates before importing."
                else "Replace the placeholder with a verified SSH host key fingerprint. Nothing saved.")
            TextButton(onCancel, actionSize) { Text("Hosts") }
            return@Form
        }
        if (matches.size > 1) Text("Saving will merge these profiles into ${saved?.name}.")
        if (saved != null && incoming.keepsSavedRoutes(saved))
            Identity("Keeping both saved addresses\n${saved.addresses()}")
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
