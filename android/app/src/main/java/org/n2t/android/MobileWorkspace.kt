package org.n2t.android

import android.content.SharedPreferences
import org.json.JSONArray
import org.json.JSONObject
import java.security.MessageDigest

internal data class MobileKey(val id: Long, val launch: String) {
    init {
        require(id in 1..0xffffffffL && launch.length == 32 && launch.all { it in '0'..'9' || it in 'a'..'f' })
    }
}

internal data class MobileSession(val key: MobileKey, val name: String, val program: String,
                                  val persistent: Boolean, val viewers: Long, val writers: Long, val activity: Long)
internal data class MobileFolder(val id: String, val label: String)
internal enum class MobileAction(val wire: Int) {
    REFRESH(1), OPEN(2), NEW(3), CLOSE(4), DETACH(5), RENAME(6), PERSIST(7), STOP(8)
}
internal data class MobileResult(val requestId: Int, val code: Int, val key: MobileKey?)

internal data class MobileState(val sequence: Long, val selected: MobileKey?, val inputEpoch: Long,
                                val sessions: List<MobileSession>, val folders: List<MobileFolder>) {
    fun matches(stamp: DesktopStamp?) = selected != null && inputEpoch != 0L && stamp?.epoch == inputEpoch

    fun accepts(action: MobileAction, key: MobileKey?, argument: String, mode: Int): Boolean {
        if (mode !in 0..1 || mode != 0 && action != MobileAction.OPEN && action != MobileAction.PERSIST) return false
        if (argument.isNotEmpty() && action != MobileAction.NEW && action != MobileAction.RENAME) return false
        return when (action) {
            MobileAction.REFRESH -> key == null
            MobileAction.NEW -> key == null && (argument.isEmpty() || folders.any { it.id == argument })
            else -> key != null && sessions.any { it.key == key } &&
                (action != MobileAction.RENAME || HostProfile.validName(argument))
        }
    }

    companion object {
        private fun JSONObject.text(field: String) = (get(field) as String).also { require('\u0000' !in it) }
        private fun JSONObject.number(field: String): Long {
            val value = get(field)
            require(value is Int || value is Long)
            return (value as Number).toLong().also { require(it >= 0) }
        }

        fun decode(sequence: Long, selected: MobileKey?, epoch: Long, bytes: ByteArray): MobileState {
            require(sequence != 0L && (selected != null || epoch == 0L) && bytes.size <= 256 * 1024)
            // n2t_client_poll_frame already validates the fixed JSON schema, nesting and UTF-8.
            val body = JSONObject(bytes.decodeToString(throwOnInvalidSequence = true))
            val rows = body.getJSONArray("sessions")
            val ids = mutableSetOf<Long>()
            val sessions = List(rows.length()) { i ->
                val row = rows.getJSONObject(i)
                val key = MobileKey(row.number("id"), row.text("launch"))
                require(ids.add(key.id))
                MobileSession(key, row.text("name"), row.text("program"), row.get("persistent") as Boolean,
                    row.number("viewers"), row.number("writers"), row.number("activity"))
            }
            require(selected == null || sessions.any { it.key == selected })
            val dirs = body.getJSONArray("folders")
            val seen = mutableSetOf<String>()
            val folders = List(dirs.length()) { i ->
                val row = dirs.getJSONObject(i)
                val id = row.text("id")
                require(id.isNotEmpty() && seen.add(id))
                MobileFolder(id, row.text("label"))
            }
            return MobileState(sequence, selected, epoch, sessions, folders)
        }
    }
}

internal data class MobileTab(val key: MobileKey, val spectator: Boolean = false, val group: String = "")

// Local tab metadata only. Never persist session names, commands, paths or snapshot bodies.
internal class MobileGroups() {
    private var persist: ((String) -> Unit)? = null
    private val members = linkedMapOf<MobileKey, String>()
    private val groups = linkedSetOf<String>()
    val names get() = groups.toList()
    fun group(key: MobileKey) = members[key].orEmpty()

    var tabs: List<MobileTab> = emptyList()
        private set
    var selected: MobileTab? = null
        private set

    constructor(prefs: SharedPreferences, profile: HostProfile) : this() {
        val host = if ('%' in profile.host) profile.host else profile.host.lowercase()
        val endpoint = listOf(host, profile.port, profile.sshUser, profile.sshHostKey).joinToString("\u0000")
        val storageKey = MessageDigest.getInstance("SHA-256").digest(endpoint.toByteArray())
            .joinToString("") { "%02x".format(it) }
        persist = { prefs.edit().putString(storageKey, it).apply() }
        val saved = prefs.getString(storageKey, null)
        if (saved != null) try {
            val root = JSONObject(saved)
            val names = root.getJSONArray("groups")
            repeat(names.length()) { groups.add(names.getString(it)) }
            val rows = root.getJSONArray("rows")
            tabs = buildList {
                repeat(rows.length()) { i ->
                    val row = rows.getJSONObject(i)
                    val key = MobileKey(row.getLong("id"), row.getString("launch"))
                    val group = row.getString("group")
                    if (group.isNotEmpty()) members[key] = group
                    if (row.has("spectator")) {
                        val tab = MobileTab(key, row.getBoolean("spectator"), group)
                        add(tab)
                        if (row.getBoolean("selected")) selected = tab
                    }
                }
            }
        } catch (_: Exception) {
            groups.clear()
            members.clear()
            selected = null
        }
    }

    // A group can contain a live session even when it has no open tab on this phone.
    fun move(key: MobileKey?, group: String) {
        require(group.isEmpty() || HostProfile.validName(group))
        if (group.isNotEmpty()) groups.add(group)
        if (key != null) {
            if (group.isEmpty()) members.remove(key) else members[key] = group
            tabs = tabs.map { if (it.key == key) it.copy(group = group) else it }
            selected = tabs.find { it.key == selected?.key }
        }
        save()
    }

    fun reconcile(state: MobileState) {
        val live = state.sessions.mapTo(mutableSetOf()) { it.key }
        val changed = members.keys.retainAll(live)
        val next = tabs.filter { it.key in live }
        // The host clears selection while waiting for the first frame of an accepted launch.
        val active = state.selected ?: selected?.key
        val current = next.find { it.key == active }
        if (!changed && next.size == tabs.size && current == selected) return
        tabs = next
        selected = current
        save()
    }

    fun opened(key: MobileKey, spectator: Boolean) {
        val tab = MobileTab(key, spectator, group(key))
        tabs = if (tabs.any { it.key == key }) tabs.map { if (it.key == key) tab else it } else tabs + tab
        selected = tab
        save()
    }

    fun closed(key: MobileKey) {
        tabs = tabs.filterNot { it.key == key }
        if (selected?.key == key) selected = null
        save()
    }

    private fun save() {
        val write = persist ?: return
        val rows = JSONArray()
        val open = tabs.associateBy { it.key }
        for (key in open.keys + members.keys) {
            val row = JSONObject().put("id", key.id).put("launch", key.launch).put("group", group(key))
            open[key]?.let { row.put("spectator", it.spectator).put("selected", it == selected) }
            rows.put(row)
        }
        val data = JSONObject().put("groups", JSONArray(groups.toList())).put("rows", rows)
        write(data.toString())
    }
}
