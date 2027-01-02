package org.n2t.android

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Intent
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.graphics.drawable.ColorDrawable
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.SystemClock
import android.system.Os
import android.view.View
import android.view.WindowManager
import android.view.WindowManager.LayoutParams
import android.view.contentcapture.ContentCaptureManager
import android.view.inputmethod.InputMethodManager
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.ComponentDialog
import androidx.activity.compose.BackHandler
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.platform.AbstractComposeView
import androidx.compose.ui.platform.ComposeView
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.semantics.*
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.compose.ui.window.DialogWindowProvider
import androidx.core.view.OneShotPreDrawListener
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import com.google.zxing.client.android.Intents
import com.journeyapps.barcodescanner.ScanOptions
import java.util.concurrent.Executors
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.n2t.android.N2tTheme.Role
import org.n2t.android.NativeClient.ViewerPhase
import kotlin.concurrent.thread

internal fun HostProfile.cardEndpoint(profiles: List<HostProfile>): String? {
    if (profiles.none { it !== this && it.name == name }) return null
    val address = if (':' in host && !host.startsWith('[')) "[$host]" else host
    return sshUser?.let { "$it@" }.orEmpty() + "$address:$port"
}

// Retained for the pre-Compose layout tests.
internal class ViewerBars(height: Int, banner: Int, header: Int, bottom: Int) {
    private val room = height - minOf(header, (height + 1) / 2)
    val bannerHeight = minOf(banner, room)
    val showHeader = room - bannerHeight >= header
    val showBottom = room - bannerHeight >= header + bottom
}

@Composable
internal fun FullScreenDialog(
    close: () -> Unit, background: Color = MaterialTheme.colorScheme.surface, body: @Composable () -> Unit
) {
    val host = LocalView.current
    val composition = rememberCompositionContext()
    val currentClose by rememberUpdatedState(close)
    val currentBody by rememberUpdatedState(body)

    // Cover the viewer and Controls even if the compositor blends the two windows.
    Box(Modifier.fillMaxSize().background(background))
    DisposableEffect(host, composition, background) {
        val panel = object : ComponentDialog(host.context, R.style.N2tTheme) {
            override fun cancel() = currentClose()
        }
        val content = object : AbstractComposeView(panel.context), DialogWindowProvider {
            override val window = checkNotNull(panel.window)
            @Composable override fun Content() {
                Box(Modifier.fillMaxSize().semantics { dialog() }) { currentBody() }
            }
        }
        content.setParentCompositionContext(composition)
        panel.setContentView(content)
        // WindowManager chooses the window animation at show time, before dialog content runs.
        with(content.window) {
            WindowCompat.enableEdgeToEdge(this)
            setLayout(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT)
            setBackgroundDrawable(ColorDrawable(background.toArgb()))
            setWindowAnimations(0)
            clearFlags(LayoutParams.FLAG_DIM_BEHIND)
            addFlags((host.rootView.layoutParams as LayoutParams).flags and LayoutParams.FLAG_SECURE)
            @Suppress("DEPRECATION")
            setSoftInputMode(if (Build.VERSION.SDK_INT < 31) LayoutParams.SOFT_INPUT_ADJUST_RESIZE
                else LayoutParams.SOFT_INPUT_ADJUST_NOTHING)
        }
        panel.show()
        onDispose { panel.dismiss() }
    }
}

class MainActivity : ComponentActivity() {
    private companion object {
        val placeholderPin = Regex("""SHA256:(.)\1{42}""")
        val profileIO = Executors.newSingleThreadExecutor()
    }

    private val ui by lazy { N2tTheme(this) }
    private val preferences by lazy { getSharedPreferences("viewer", MODE_PRIVATE) }
    private var lastUsed: Int
        get() = preferences.getInt("lastUsed", -1)
        set(value) { preferences.edit().putInt("lastUsed", value).apply() }
    private val storage by lazy { HostProfiles(noBackupFilesDir) }
    private var profiles = emptyList<HostProfile>()
    private var hostsLoaded = false
    private var pendingScan: (() -> Unit)? = null
    private var cancelDiscovery: (() -> Unit)? = null
    private lateinit var screen: ComposeView
    private var pageGeneration = 0
    private var content by mutableStateOf<@Composable () -> Unit>({})
    private var starting by mutableStateOf(false)
    private var reporting by mutableStateOf(false)
    private var sheet: N2tTheme.Sheet? = null
    private var viewer: Viewer? = null
    private var resumed = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        starting = savedInstanceState == null
        IrohBridge.setContext(applicationContext)
        WindowCompat.setDecorFitsSystemWindows(window, false)
        if (Build.VERSION.SDK_INT >= 29)
            getSystemService(ContentCaptureManager::class.java)?.setContentCaptureEnabled(false)
        screen = ComposeView(this).apply {
            isSaveFromParentEnabled = false
            importantForAutofill = View.IMPORTANT_FOR_AUTOFILL_NO_EXCLUDE_DESCENDANTS
            setBackgroundColor(ui.bg)
            setContent {
                DarkMirrorTheme {
                    Startup(starting, { starting = false }) { content() }
                    if (reporting) Report()
                }
            }
        }
        setContentView(screen)
        loadHosts()
    }

    private fun keyboard() = getSystemService(InputMethodManager::class.java)!!
    private fun hideKeyboard() { screen.windowToken?.let { keyboard().hideSoftInputFromWindow(it, 0) } }

    private fun page(sensitive: Boolean = false, backToHosts: Boolean = true, fullBleed: Boolean = false,
                     body: @Composable () -> Unit) {
        cancelDiscovery?.invoke()
        cancelDiscovery = null
        sheet?.dismiss()
        reporting = false
        hideKeyboard()
        val generation = ++pageGeneration
        val secure = WindowManager.LayoutParams.FLAG_SECURE
        if (sensitive) window.addFlags(secure)
        content = {
            key(generation) {
                BackHandler {
                    when {
                        ViewCompat.getRootWindowInsets(screen)?.isVisible(WindowInsetsCompat.Type.ime()) == true ->
                            hideKeyboard()
                        viewer != null -> viewer?.disconnect()
                        backToHosts -> showHosts()
                        else -> finish()
                    }
                }
                if (fullBleed) body()
                else Box(Modifier.fillMaxSize().usableScreenPadding().imePadding()) { body() }
                // Clear protection only once the replacement composition has drawn a frame.
                DisposableEffect(Unit) {
                    if (!sensitive && window.attributes.flags and secure != 0) {
                        val clear = Runnable {
                            if (generation == pageGeneration && !isDestroyed) window.clearFlags(secure)
                        }
                        OneShotPreDrawListener.add(screen) {
                            if (Build.VERSION.SDK_INT >= 29 && screen.isHardwareAccelerated)
                                screen.viewTreeObserver.registerFrameCommitCallback(clear)
                            else screen.postOnAnimation(clear)
                        }
                    }
                    onDispose {}
                }
            }
        }
    }

    private fun showSheet(title: String, actions: N2tTheme.Sheet.() -> Unit) {
        sheet?.dismiss()
        sheet = ui.Sheet(title).apply {
            actions()
            setOnDismissListener { if (sheet === this) sheet = null }
            show()
        }
    }

    @Composable
    private fun Report() {
        var native by remember { mutableStateOf<String?>(null) }
        var kernel by remember { mutableStateOf<String?>(null) }
        LaunchedEffect(Unit) {
            val info = withContext(Dispatchers.IO) {
                nativeIdentity(applicationInfo.sourceDir, Build.SUPPORTED_ABIS) to runCatching { Os.uname().release }.getOrNull()
            }
            kernel = info.second
            native = info.first
        }
        val close = { reporting = false }
        FullScreenDialog(close, MaterialTheme.colorScheme.background) {
            Box(Modifier.fillMaxSize().usableScreenPadding().imePadding()) {
                ReportPreviewScreen(native, kernel, preferences.getBoolean("trackpad", false), preferredScale(),
                    viewer?.surface?.client?.let { it::latencySummary },
                    { copy("n2t report", it, "Report copied") }, ::openIssue, close)
            }
        }
    }

    private fun copy(label: String, value: String, success: String) {
        try {
            val clipboard = checkNotNull(getSystemService(ClipboardManager::class.java))
            clipboard.setPrimaryClip(ClipData.newPlainText(label, value))
            notice(success)
        } catch (_: RuntimeException) {
            notice("Could not copy $label")
        }
    }

    private fun openIssue(preview: String) {
        val url = Uri.parse("https://github.com/hugoocoto/n2t/issues/new").buildUpon()
            .appendQueryParameter("body", preview).build()
        try {
            startActivity(Intent(Intent.ACTION_VIEW, url))
        } catch (_: RuntimeException) {
            notice("Could not open GitHub. Copy the report instead.")
        }
    }

    private fun notice(value: String) = Toast.makeText(this, value, Toast.LENGTH_SHORT).show()

    private fun openPrivacy() {
        try {
            startActivity(Intent(Intent.ACTION_VIEW, Uri.parse("https://n2t.hugocoto.com/privacy.html")))
        } catch (_: RuntimeException) {
            notice("Could not open the privacy policy")
        }
    }

    private fun preferredScale(): ScalePreset {
        val scale = preferences.getString("scale", null)
        return ScalePreset.entries.find { it.name == scale }
            ?: ScalePreset.defaultFor(resources.displayMetrics.density)
    }

    private fun confirm(title: String, message: String, button: String, destructive: Boolean = false,
                        accept: () -> Unit) {
        showSheet(title) {
            window?.addFlags(WindowManager.LayoutParams.FLAG_SECURE)
            content(ui.label(message))
            action(button, if (destructive) R.drawable.ic_stop else R.drawable.ic_lock,
                if (destructive) Role.DESTRUCTIVE else Role.PRIMARY, click = accept)
            item("Cancel") {}
        }
    }

    private fun loadHosts() = accessProfiles("Loading hosts…", { storage.load() }) {
        hostsLoaded = true
        val scan = pendingScan
        pendingScan = null
        if (scan == null) showHosts() else scan()
    }

    private fun accessProfiles(
        message: String, operation: () -> List<HostProfile>, done: () -> Unit
    ) {
        page(backToHosts = false) {
            Text(message, Modifier.padding(16.dp).semantics { liveRegion = LiveRegionMode.Polite })
        }
        profileIO.execute {
            val result = runCatching(operation)
            runOnUiThread {
                if (isDestroyed || isFinishing) return@runOnUiThread
                result.onSuccess {
                    profiles = it
                    done()
                }.onFailure {
                    starting = false
                    storageError()
                }
            }
        }
    }

    private fun storageError(): Unit = page(backToHosts = false) {
        LazyColumn(contentPadding = PaddingValues(16.dp)) {
            item {
                Text("Could not access saved hosts", Modifier.semantics { heading() },
                    style = MaterialTheme.typography.titleLarge)
                Text("Try reloading first. If the device key or data is invalid, erase saved hosts and enroll again.")
                MenuAction("Reload", R.drawable.ic_refresh) { loadHosts() }
                MenuAction("Try offline demo", R.drawable.ic_terminal) { showDemo { storageError() } }
                MenuAction("Privacy policy", R.drawable.ic_lock, onClick = ::openPrivacy)
                MenuAction("Report a problem", R.drawable.ic_report) { reporting = true }
                MenuAction("Erase and re-enroll", R.drawable.ic_stop, destructive = true) {
                    confirm("Erase all hosts?", "This removes all saved hosts, pins and PSKs from this device.",
                        "Erase", destructive = true) {
                        accessProfiles("Erasing hosts…", { storage.reset(); emptyList() }) {
                            pendingScan = null
                            hostsLoaded = true
                            lastUsed = -1
                            editHost()
                        }
                    }
                }
            }
        }
    }

    private fun saveHosts(updated: List<HostProfile>, done: () -> Unit) {
        val previous = profiles
        accessProfiles("Saving hosts…", {
            storage.save(previous, updated)
            updated
        }, done)
    }

    private fun showHosts(message: String = "") {
        page(backToHosts = false) {
            HostsScreen(profiles, lastUsed, message, ::scanQr, ::addHost, { reporting = true },
                { showDemo { showHosts() } }, ::openPrivacy, { profile ->
                when {
                    profile.canOpenWorkspace() -> openWorkspace(profile) { showHosts(it) }
                    profile.sshUser != null -> editHost(profile)
                    else -> discover(profile)
                }
            }, { profile, name ->
                showSheet(name) {
                    action("Standalone sessions", R.drawable.ic_tabs) { discover(profile) }
                    action("Edit host", R.drawable.ic_edit) { editHost(profile) }
                    action("Delete host", R.drawable.ic_stop, Role.DESTRUCTIVE) { deleteHost(profile) }
                }
            })
        }
    }

    private fun HostProfile.canOpenWorkspace() = sshHostKey != null && !placeholderPin.matches(sshHostKey)

    private fun addHost() = showSheet("Add host") {
        action("Paste URI", R.drawable.ic_paste) { pasteQr() }
        action("Add SSH host", R.drawable.ic_terminal) { editHost(ssh = true) }
        action("Add TCP host", R.drawable.ic_add) { editHost() }
        action("Copy device SSH key", R.drawable.ic_lock) { loadPublicKey(::copyPublicKey) }
    }

    private val scanResult = registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        val data = result.data
        val scan: () -> Unit = when {
            result.resultCode == PairCaptureActivity.RESULT_PASTE_URI -> ({ pasteQr() })
            data?.getBooleanExtra(Intents.Scan.MISSING_CAMERA_PERMISSION, false) == true ->
                ({ pasteQr("Camera permission denied. You can paste the pairing URI instead.") })
            result.resultCode == RESULT_OK && data?.getStringExtra(Intents.Scan.RESULT_FORMAT) == ScanOptions.QR_CODE ->
                ({ reviewQr(data.getStringExtra(Intents.Scan.RESULT).orEmpty()) })
            else -> return@registerForActivityResult
        }
        // A recreated activity can receive the result before the encrypted profiles load.
        starting = false
        if (hostsLoaded) scan() else pendingScan = scan
    }

    private fun scanQr() {
        if (!packageManager.hasSystemFeature(PackageManager.FEATURE_CAMERA_ANY)) {
            pasteQr("No camera available. You can paste the pairing URI instead.")
            return
        }
        val scan = ScanOptions().setCaptureActivity(PairCaptureActivity::class.java)
            .setDesiredBarcodeFormats(ScanOptions.QR_CODE).setBeepEnabled(false)
            .addExtra(Intents.Scan.SHOW_MISSING_CAMERA_PERMISSION_DIALOG, false)
        scanResult.launch(scan.createScanIntent(this))
    }

    private fun pasteQr(message: String = "") {
        page(sensitive = true) { PasteUriScreen(message, ::reviewQr) { showHosts() } }
    }

    private fun loadPublicKey(ready: (String) -> Unit) {
        val generation = pageGeneration
        profileIO.execute {
            val result = runCatching { SshTransport.publicKey(noBackupFilesDir) }
            runOnUiThread {
                if (generation != pageGeneration || isDestroyed || isFinishing) return@runOnUiThread
                result.onSuccess(ready).onFailure {
                    notice("Could not load the SSH public key. Unlock the device and try again.")
                }
            }
        }
    }

    private fun copyPublicKey(value: String) = copy("SSH public key", value, "Public key copied")

    private class Editor {
        var busy by mutableStateOf(false)
        var status by mutableStateOf("")
        var publicKey by mutableStateOf<String?>(null)
    }

    private fun editHost(saved: HostProfile? = null, ssh: Boolean = saved?.sshUser != null) {
        val editor = Editor()
        page(sensitive = true) {
            HostEditorScreen(saved, ssh, editor.busy, editor.status, editor.publicKey, ::copyPublicKey,
                { profile ->
                    if (ssh && profiles.any { it !== saved && profile.sameEndpoint(it) })
                        editor.status = "This SSH account already has a profile. Edit the existing profile instead."
                    else if (ssh) editor.reviewSsh(profile, saved)
                    else editor.verifyAndSave(profile, saved)
                }, { saved?.let(::deleteHost) }, { showHosts() })
        }
        if (ssh) loadPublicKey { editor.publicKey = it }
    }

    private fun reviewQr(input: String) {
        val pair: PairUri
        val incoming = try {
            pair = PairUri.parse(input)
            when (pair) {
                is PairUri.Tcp -> HostProfile(pair.host, pair.host, pair.port, pair.pin, pair.psk)
                is PairUri.Ssh -> HostProfile(pair.host, pair.host, pair.port, "", "", pair.user, pair.hostKey,
                    pair.altHost, pair.irohId)
            }
        } catch (_: IllegalArgumentException) {
            pasteQr("Invalid or unsupported pairing QR. Nothing saved.")
            return
        }
        val ssh = pair as? PairUri.Ssh
        val editor = Editor()
        page(sensitive = true) {
            PairingReviewScreen(incoming, profiles, ssh?.enrollment != null, editor.busy, editor.status,
                editor.publicKey, ::copyPublicKey, { profile, saved ->
                    when {
                        ssh != null -> editor.reviewSsh(profile, saved, ssh)
                        saved == null -> editor.verifyAndSave(profile, null)
                        else -> confirm("Replace credentials for ${saved.name}?",
                            "This replaces the saved TCP pin and PSK on this device.", "Replace") {
                            editor.verifyAndSave(profile, saved)
                        }
                    }
                }, { showHosts() })
        }
        if (ssh != null && ssh.enrollment == null) loadPublicKey { editor.publicKey = it }
    }

    private fun deleteHost(saved: HostProfile) {
        val endpoint = saved.cardEndpoint(profiles)
        val detail = endpoint?.let { "$it\n\n" }.orEmpty()
        confirm("Delete ${saved.name}?", detail + "This removes the host and its credentials from this device.",
            "Delete", destructive = true) {
            val recent = profiles.getOrNull(lastUsed)
            saveHosts(profiles.filterNot { it === saved }) {
                lastUsed = profiles.indexOfFirst { it === recent }
                showHosts()
            }
        }
    }

    private fun saveProfile(profile: HostProfile, saved: HostProfile?, done: () -> Unit) {
        val recent = profiles.getOrNull(lastUsed)
        saveHosts(profiles.replacing(saved, profile)) {
            if (recent != null) lastUsed = profiles.indexOfFirst { it === recent }.takeIf { it >= 0 }
                ?: profiles.indexOfFirst { it === profile }
            done()
        }
    }

    private fun Editor.reviewSsh(profile: HostProfile, saved: HostProfile?, pair: PairUri.Ssh? = null) {
        val fingerprint = requireNotNull(profile.sshHostKey)
        if (placeholderPin.matches(fingerprint)) {
            status = "Replace the placeholder with a verified SSH host key fingerprint. Nothing saved."
            return
        }
        val previous = saved?.sshHostKey?.takeIf { it != fingerprint }
        if (pair?.enrollment != null && previous == null) {
            verifyAndSave(profile, saved, pair)
            return
        }
        val savedLabel = previous?.let { "Saved fingerprint\n$it\n\n" }.orEmpty()
        val savedRoute = if (pair != null) profile.savedP2pRoute(profiles) else saved
        val addresses = profile.addresses(savedRoute, fromScan = pair != null)
        confirm("Trust this SSH host key?", "$addresses\nSSH user · ${profile.sshUser}\n\n" +
            savedLabel + "Fingerprint\n$fingerprint\n\nVerify it through a trusted channel first.",
            if (previous != null) "Replace pin" else "Trust and verify") {
            verifyAndSave(profile, saved, pair)
        }
    }

    private fun connectionHint(profile: HostProfile) = if (profile.sshUser == null)
        "Check the host, pin and PSK."
    else "Check the SSH host, user, host key fingerprint, authorized_keys and n2t bridge."

    private fun Editor.verifyAndSave(profile: HostProfile, saved: HostProfile?, pair: PairUri.Ssh? = null) {
        if (busy) return
        val enrollment = pair?.enrollment
        hideKeyboard()
        busy = true
        status = if (enrollment == null) "Checking secure connection…" else "Pairing and verifying SSH login…"
        if (profile.sshUser != null) {
            val setup = SshTransport.Setup()
            val client = enrollment?.let { EnrollClient(profile.host, it, profile.altHost, profile.irohId) }
            val cancel = {
                setup.close()
                runCatching { client?.close() }
                Unit
            }
            cancelDiscovery?.invoke()
            cancelDiscovery = cancel
            thread(name = "n2t-ssh-verify") {
                val result = runCatching {
                    setup.use { SshTransport.verifyLogin(profile, noBackupFilesDir, it, client) }
                }
                runOnUiThread {
                    if (cancelDiscovery !== cancel || isDestroyed || isFinishing)
                        return@runOnUiThread
                    cancelDiscovery = null
                    result.onSuccess {
                        val verified = if (pair != null && saved != null) profile.mergeScan(saved) else profile
                        saveProfile(verified, saved) {
                            if (enrollment != null) openWorkspace(verified) { showHosts(it) } else showHosts()
                        }
                    }.onFailure {
                        busy = false
                        val reason = when (it) {
                            is SshTransport.HostKeyMismatchException -> "SSH host key does not match the fingerprint. Verify it through a trusted channel."
                            is SshTransport.LoginException -> it.message
                            else -> "Could not verify SSH login. Unlock the device and try again."
                        }
                        status = "$reason Nothing saved."
                    }
                }
            }
            return
        }
        listSessions(profile) { result ->
            result.onSuccess { rows ->
                saveProfile(profile, saved) { showSessions(profile, rows) }
            }.onFailure {
                busy = false
                status = "Could not verify the connection. ${connectionHint(profile)} Nothing saved."
            }
        }
    }

    private fun listSessions(profile: HostProfile, done: (Result<List<NativeClient.SessionRow>>) -> Unit) {
        cancelDiscovery = NativeClient.listSessions(profile, noBackupFilesDir) { result ->
            cancelDiscovery = null
            if (!isDestroyed && !isFinishing) done(result)
        }
    }

    private fun discover(profile: HostProfile) {
        if (profile.sshUser != null && !profile.canOpenWorkspace()) return editHost(profile)
        page {
            Column(Modifier.padding(16.dp)) {
                PanelTitle("Standalone sessions", dismiss = { showHosts() })
                Text("Loading standalone sessions…", Modifier.semantics { liveRegion = LiveRegionMode.Polite })
                TextButton({ showHosts() }) { Text("Cancel") }
            }
        }
        listSessions(profile) { showSessions(profile, it.getOrNull()) }
    }

    private fun showSessions(profile: HostProfile, rows: List<NativeClient.SessionRow>?, message: String = "") {
        page {
            LazyColumn(contentPadding = PaddingValues(16.dp)) {
                item {
                    PanelTitle("Standalone sessions", dismiss = { showHosts() })
                    Text(profile.name, style = MaterialTheme.typography.titleMedium)
                    if (message.isNotBlank()) Text(message, Modifier.semantics { liveRegion = LiveRegionMode.Polite })
                    MenuAction(if (rows == null) "Retry" else "Refresh", R.drawable.ic_refresh) { discover(profile) }
                    if (profile.canOpenWorkspace()) {
                        MenuAction("Open workspace", R.drawable.ic_workspaces) {
                            openWorkspace(profile, fromStandalone = true) { showSessions(profile, rows, it) }
                        }
                    }
                    if (rows == null) {
                        Text("Could not list sessions. ${connectionHint(profile)}")
                        MenuAction("Edit host", R.drawable.ic_edit) { editHost(profile) }
                    } else if (rows.isEmpty()) Text("No standalone sessions running. Start a session on the host, then refresh.")
                }
                items(rows.orEmpty(), key = { it.id }) { session ->
                    val name = session.name.ifBlank { "Unnamed session" }
                    val clients = if (session.clients == 1L) "1 client" else "${session.clients} clients"
                    MenuAction("$name · #${session.id} · $clients", R.drawable.ic_terminal) {
                        // Return to the same list without reconnecting after cancellation or an authentication failure.
                        showViewer(profile, session, fromStandalone = true) { showSessions(profile, rows, it) }
                    }
                }
            }
        }
    }

    private fun openWorkspace(profile: HostProfile, fromStandalone: Boolean = false, onFinished: (String) -> Unit) {
        showViewer(profile, null, fromStandalone) { result ->
            val message = when (result) {
                "" -> return@showViewer onFinished(result)
                "Connection lost" -> "Workspace connection lost."
                "SSH host key does not match the saved fingerprint." -> result
                else -> "Workspace connection failed. Check the SSH host, fingerprint, authorized key and n2t desktop-stdio --headless."
            }
            onFinished("${profile.name} · $message")
        }
    }

    private fun showDemo(close: () -> Unit) = showViewer(null, null, false) { close() }

    private fun showViewer(
        profile: HostProfile?, session: NativeClient.SessionRow?, fromStandalone: Boolean, onFinished: (String) -> Unit
    ) {
        require(if (profile == null) session == null else session != null || profile.canOpenWorkspace())
        if (viewer != null) return
        val next = Viewer(profile, session, fromStandalone, onFinished)
        viewer = next
        next.connect()
        page(fullBleed = true) { next.Content() }
    }

    private inner class Viewer(
        val profile: HostProfile?, val session: NativeClient.SessionRow?, val fromStandalone: Boolean,
        val onFinished: (String) -> Unit
    ) {
        private val retry = ViewerRetry()
        private val retryTask = Runnable { runRetry() }
        private var connected = false
        private var attempts = 0
        private var terminalError: String? = null
        val surface = ViewerSurface(this@MainActivity) { text, finished ->
            if (viewer !== this || isDestroyed || isFinishing) return@ViewerSurface
            if (finished) lost(text) else progress(text)
        }
        private val client get() = surface.client
        private var chrome by mutableStateOf(ViewerChromeState(null, workspace = session == null, ready = false))
        private val workspace = mutableStateListOf<WorkspacePage>()
        private var rows by mutableStateOf(emptyList<WorkspaceRow>())

        @Composable
        fun Content() {
            val connection = client
            val state = chrome
            val send: (ViewerAction) -> Unit = {
                if (viewer === this && connection === client && resumed && !isFinishing && !isDestroyed)
                    dispatch(it, state.stamp)
            }
            ViewerChrome(state, send, Modifier.background(MaterialTheme.colorScheme.background)) { controlsOpen ->
                AndroidView(factory = { surface },
                    modifier = Modifier.fillMaxSize().windowInsetsPadding(usableSystemAndCornerInsets())) {
                    it.importantForAccessibility = if (controlsOpen) View.IMPORTANT_FOR_ACCESSIBILITY_NO_HIDE_DESCENDANTS
                        else View.IMPORTANT_FOR_ACCESSIBILITY_YES
                }
                if (!state.ready) Surface(Modifier.fillMaxSize()) {}
                LaunchedEffect(controlsOpen, connection) {
                    if (controlsOpen) surface.clearFocus() else surface.requestFocus()
                }
            }
            workspace.lastOrNull()?.let { page ->
                FullScreenDialog(::dismissWorkspace) {
                    WorkspaceScreen(page, rows, send, groups = state.groups,
                        canCreate = state.ready && !state.readOnly, folders = state.folders,
                        thumbnails = connection.thumbnails, hostName = profile?.name ?: "Offline demo",
                        backDescription = if (fromStandalone) "Back to Standalone sessions" else "Back to Hosts")
                }
            }
        }

        fun connect() {
            if (profile != null) {
                surface.scalePreset = preferredScale()
                surface.trackpadMode = preferences.getBoolean("trackpad", false)
            }
            surface.updateFocus(resumed, hasWindowFocus())
            chrome = ViewerChromeState(null, workspace = session == null, ready = false, canSwitch = false,
                canGoPrevious = false, trackpad = surface.trackpadMode, scale = surface.scalePreset,
                demo = profile == null, status = "Connecting…")
            if (session == null) {
                surface.onSwitchTab = ::switchTab
                surface.onOpenOverview = { stamp ->
                    if (canNavigate(stamp)) showWorkspace(WorkspacePage.Overview)
                }
                surface.onDesktopStampChanged = {
                    surface.ctrl = false
                    refreshWorkspace()
                }
                client.onMobileStateChanged = { refreshWorkspace() }
                if (profile == null) client.connectDemo() else client.connectDesktop(profile, noBackupFilesDir)
            } else client.connect(checkNotNull(profile), noBackupFilesDir, session)
        }

        private fun refreshWorkspace() {
            val state = client.mobileState ?: return
            val groups = client.mobileGroups
            val tabs = groups.tabs.associateBy { it.key }
            val stamp = surface.presentedDesktop?.takeIf(state::matches)
            fun row(item: MobileSession) = item.workspaceRow(tabs[item.key], groups.group(item.key),
                item.key == state.selected, client.isReadOnly)
            val active = state.sessions.find { it.key == state.selected }?.let(::row)
            val index = groups.tabs.indexOfFirst { it.key == state.selected }
            rows = when (workspace.lastOrNull()) {
                null -> emptyList()
                WorkspacePage.Hub -> listOfNotNull(active)
                WorkspacePage.Tabs -> {
                    val sessions = state.sessions.associateBy { it.key }
                    groups.tabs.mapNotNull { sessions[it.key]?.let(::row) }
                }
                else -> state.sessions.map(::row)
            }
            chrome = chrome.copy(stamp = stamp, active = active.takeIf { stamp != null },
                tabPosition = tabAnnouncement(index, tabs.size),
                canSwitch = stamp != null && index >= 0, canGoPrevious = stamp != null && index > 0,
                groups = groups.names, folders = state.folders.associate { it.id to it.label })
        }

        private fun showWorkspace(page: WorkspacePage): Boolean {
            if (client.mobileState == null || !connected) return false
            if (workspace.isNotEmpty() && (workspace.last() != WorkspacePage.Hub || page == WorkspacePage.Hub)) return false
            if (page == WorkspacePage.Overview) client.requestThumbnail()
            workspace.add(page)
            refreshWorkspace()
            if (page != WorkspacePage.Hub) command(MobileAction.REFRESH)
            return true
        }

        private fun dismissWorkspace() {
            workspace.removeLastOrNull()
            refreshWorkspace()
        }

        private fun dispatch(action: ViewerAction, stamp: DesktopStamp?) {
            when (action) {
                ViewerCommand.Keyboard -> {
                    if (surface.hasWindowFocus() && client.canEdit && stamp == surface.presentedDesktop) {
                        surface.requestFocus()
                        keyboard().showSoftInput(surface, InputMethodManager.SHOW_IMPLICIT)
                    }
                }
                ViewerCommand.HideKeyboard -> hideKeyboard()
                ViewerCommand.Paste -> surface.pasteClipboard(stamp)
                is ViewerAction.Key -> surface.toolbarKey(action.hid, stamp)
                is ViewerAction.Symbol -> surface.toolbarSymbol(action.text, stamp)
                is ViewerAction.Ctrl -> surface.ctrl = action.pressed && stamp == surface.presentedDesktop &&
                    surface.hasWindowFocus() && client.canEdit
                ViewerCommand.Trackpad -> {
                    surface.trackpadMode = !surface.trackpadMode
                    if (profile != null) preferences.edit().putBoolean("trackpad", surface.trackpadMode).apply()
                    chrome = chrome.copy(trackpad = surface.trackpadMode)
                }
                is ViewerAction.Scale -> {
                    surface.scalePreset = action.preset
                    if (profile != null) preferences.edit().putString("scale", action.preset.name).apply()
                    chrome = chrome.copy(scale = action.preset)
                }
                ViewerCommand.ResetZoom -> surface.resetZoom()
                ViewerCommand.Report -> reporting = true
                ViewerCommand.Retry -> runRetry()
                ViewerCommand.Disconnect -> disconnect()
                ViewerCommand.Hub -> showWorkspace(WorkspacePage.Hub)
                ViewerCommand.Overview -> showWorkspace(WorkspacePage.Overview)
                ViewerCommand.Tree -> showWorkspace(WorkspacePage.Tree)
                ViewerCommand.Tabs -> showWorkspace(WorkspacePage.Tabs)
                ViewerCommand.Next, ViewerCommand.Previous ->
                    if (stamp != null) switchTab(if (action == ViewerCommand.Next) 1 else -1, stamp)
                ViewerCommand.NewTerminal -> if (!client.isReadOnly) command(MobileAction.NEW)
                WorkspaceAction.Dismiss -> dismissWorkspace()
                is WorkspaceAction.NewInFolder -> if (!client.isReadOnly)
                    command(MobileAction.NEW, argument = action.folderId)
                is WorkspaceAction.LocalGroup -> {
                    val state = client.mobileState ?: return
                    val key = if (action.row != null) state.find(action.row)?.key ?: return else state.selected
                    if (action.row == null && key != null && (!state.matches(stamp) || stamp != surface.presentedDesktop))
                        return notice("Active session changed")
                    client.mobileGroups.move(key, action.name)
                    refreshWorkspace()
                    notice(if (action.name.isEmpty()) "Removed from group" else "Saved to ${action.name}")
                }
                is WorkspaceAction.Session -> sessionAction(action, stamp)
            }
        }

        private fun sessionAction(request: WorkspaceAction.Session, stamp: DesktopStamp?) {
            val state = client.mobileState ?: return
            val item = state.find(request.row) ?: return notice("Session is no longer available")
            val key = item.key
            if (workspace.isEmpty() && (key != state.selected || !state.matches(stamp) || stamp != surface.presentedDesktop))
                return notice("Active session changed")
            val tab = client.mobileGroups.tabs.find { it.key == key }
            val row = item.workspaceRow(tab, client.mobileGroups.group(key), state.selected == key, client.isReadOnly)
            if (request.action !in row.actions) return notice("Action no longer available")
            when (request.action) {
                RowAction.Open -> command(MobileAction.OPEN, key)
                RowAction.Spectate -> command(MobileAction.OPEN, key, mode = 1)
                RowAction.Rename -> command(MobileAction.RENAME, key, request.name)
                RowAction.Persist -> command(MobileAction.PERSIST, key, mode = if (item.persistent) 0 else 1)
                RowAction.Detach -> command(MobileAction.DETACH, key)
                RowAction.Close -> command(MobileAction.CLOSE, key)
                RowAction.Stop -> command(MobileAction.STOP, key)
            }
        }

        private fun canNavigate(stamp: DesktopStamp) = workspace.isEmpty() && surface.viewport.focused &&
            stamp == surface.presentedDesktop && client.mobileState?.matches(stamp) == true

        private fun switchTab(offset: Int, stamp: DesktopStamp): Boolean {
            if (!canNavigate(stamp)) return false
            val tabs = client.mobileGroups.tabs
            val index = tabs.indexOfFirst { it.key == client.mobileState?.selected }
            val next = workspaceStep(index, tabs.size, offset) ?: return false
            if (next == tabs.size) return showWorkspace(WorkspacePage.Hub)
            val tab = tabs[next]
            return command(MobileAction.OPEN, tab.key, mode = if (tab.spectator) 1 else 0)
        }

        private fun command(action: MobileAction, key: MobileKey? = null, argument: String = "", mode: Int = 0): Boolean {
            val connection = client
            val accepted = client.mobileCommand(action, key, argument, mode) { result ->
                if (viewer !== this || client !== connection || result == null) return@mobileCommand
                when (result.code) {
                    0 -> if (action == MobileAction.OPEN || action == MobileAction.NEW) workspace.clear()
                    2 -> notice("Permission denied")
                    3, 4, 16 -> notice("Session is no longer available")
                    12 -> if (action == MobileAction.CLOSE && key != null) {
                        client.mobileGroups.closed(key)
                        refreshWorkspace()
                    } else notice("Open the session before detaching")
                    17 -> notice("Session is busy. Try again.")
                    else -> notice("Host rejected the action (${result.code})")
                }
            }
            if (!accepted) notice("Workspace action unavailable")
            return accepted
        }

        private fun progress(text: String) {
            val phase = client.viewerPhase
            if (!connected && (phase == ViewerPhase.CONNECTED || phase == ViewerPhase.EMPTY)) {
                connected = true
                attempts = 0
                window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                if (profile != null) lastUsed = profiles.indexOfFirst { it === profile }
            }
            if (client.isReadOnly && !chrome.readOnly) hideKeyboard()
            if (session == null) refreshWorkspace()
            val status = when (phase) {
                ViewerPhase.CONNECTED -> ""
                ViewerPhase.EMPTY -> "No active tab · ${profile?.name ?: "Offline demo"}"
                else -> text
            }
            chrome = chrome.copy(status = status, readOnly = client.isReadOnly,
                ready = phase == ViewerPhase.CONNECTED || phase == ViewerPhase.EMPTY)
        }

        private fun lost(failure: String) {
            if (failure == "Disconnected") return disconnect()
            stop()
            workspace.clear()
            hideKeyboard()
            val reason = if (failure == "Cannot reach the SSH host. Check the address, port and network.")
                "Connection lost" else failure
            val delay = reconnectDelayMillis(attempts, reason, connected || attempts > 0)
            connected = false
            if (delay == null) terminalError = failure
            else {
                attempts++
                retry.schedule(SystemClock.elapsedRealtime() + delay)
                scheduleRetry()
            }
            chrome = chrome.copy(stamp = null, active = null, ready = false, canSwitch = false,
                canGoPrevious = false, disconnected = true, retry = delay != null,
                status = if (delay == null) failure else "Reconnecting… Attempt $attempts of 3")
        }

        private fun runRetry() {
            if (viewer !== this || !resumed || isDestroyed || isFinishing || !retry.take()) return
            screen.removeCallbacks(retryTask)
            surface.resetConnection()
            connect()
            if (surface.hasFocus()) keyboard().restartInput(surface)
        }

        fun scheduleRetry() {
            screen.removeCallbacks(retryTask)
            val deadline = retry.deadline ?: return
            if (resumed) screen.postDelayed(retryTask, deadline - SystemClock.elapsedRealtime())
        }

        fun stop() {
            retry.cancel()
            screen.removeCallbacks(retryTask)
            window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            surface.onDesktopStampChanged = null
            surface.onSwitchTab = null
            surface.onOpenOverview = null
            client.onMobileStateChanged = null
            surface.updateFocus(false, false)
            client.stop()
        }

        fun disconnect() {
            if (viewer !== this) return
            viewer = null
            stop()
            onFinished(terminalError.orEmpty())
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        ViewCompat.requestApplyInsets(screen)
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        viewer?.surface?.updateFocus(resumed, hasFocus)
    }

    override fun onResume() {
        super.onResume()
        resumed = true
        viewer?.surface?.updateFocus(true, hasWindowFocus())
        viewer?.scheduleRetry()
    }

    override fun onPause() {
        starting = false
        resumed = false
        viewer?.surface?.updateFocus(false, false)
        viewer?.scheduleRetry()
        super.onPause()
    }

    override fun onDestroy() {
        cancelDiscovery?.invoke()
        pendingScan = null
        sheet?.dismiss()
        viewer?.stop()
        viewer = null
        super.onDestroy()
    }
}
