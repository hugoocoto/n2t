package org.n2t.android

import kotlin.math.roundToInt

// Main-thread sample sessions. Only committed Scene snapshots cross to the renderer.
internal class OfflineDemo {
    val groups = MobileGroups()
    private var nextId = 0L
    private val terminals = mutableMapOf<MobileKey, DemoTerminal>()
    private fun session(name: String, graphics: Boolean = false): MobileSession {
        nextId++
        val key = MobileKey(nextId, nextId.toString(16).padStart(32, '0'))
        if (!graphics) terminals[key] = DemoTerminal()
        groups.opened(key, false)
        return MobileSession(key, name, "Offline demo", false, 1, 1, 0)
    }

    private val terminal = session("Terminal")
    private val graphics = session("Graphics", graphics = true)
    var state = MobileState(1, terminal.key, 1, listOf(terminal, graphics), emptyList())
        private set
    val isGraphics get() = state.selected == graphics.key
    val readOnly get() = groups.selected?.spectator == true
    private var epoch = 1L
    private var color = 0
    private var x = .5f
    private var y = .5f
    private val palette = intArrayOf(0xdf91acff.toInt(), 0xf3c779ff.toInt(), 0x68dbbeff, 0x89b4ffff.toInt())

    init { groups.reconcile(state) }

    fun command(action: MobileAction, key: MobileKey?, argument: String, mode: Int): Boolean {
        if (!state.accepts(action, key, argument, mode)) return false
        var selected = state.selected
        var sessions = state.sessions
        when (action) {
            MobileAction.REFRESH -> return true
            MobileAction.OPEN -> {
                groups.opened(checkNotNull(key), mode == 1)
                selected = key
                epoch++
            }
            MobileAction.NEW -> {
                if (sessions.size >= 8) return false
                val tab = session("Terminal ${nextId + 1}")
                sessions = sessions + tab
                selected = tab.key
                epoch++
            }
            MobileAction.DETACH, MobileAction.CLOSE, MobileAction.STOP -> {
                groups.closed(checkNotNull(key))
                val persistent = sessions.first { it.key == key }.persistent
                if (action == MobileAction.STOP || action == MobileAction.CLOSE && !persistent) {
                    terminals.remove(key)
                    sessions = sessions.filterNot { it.key == key }
                }
                if (action == MobileAction.DETACH)
                    sessions = sessions.map { if (it.key == key) it.copy(persistent = true) else it }
                if (selected == key) {
                    selected = groups.tabs.firstOrNull()?.key
                    epoch++
                }
            }
            MobileAction.RENAME -> sessions = sessions.map { if (it.key == key) it.copy(name = argument) else it }
            MobileAction.PERSIST -> sessions = sessions.map { if (it.key == key) it.copy(persistent = mode == 1) else it }
        }
        state = state.copy(sequence = state.sequence + 1, selected = selected,
            inputEpoch = if (selected == null) 0 else epoch, sessions = sessions)
        groups.reconcile(state)
        return true
    }

    fun edit(before: Int, text: String) = terminals[state.selected]?.edit(before, text) ?: false

    fun key(hid: Int, mods: Int) {
        terminals[state.selected]?.key(hid, mods)
    }

    fun scroll(dy: Float) {
        terminals[state.selected]?.scroll(dy)
    }

    fun pointer(output: Output, px: Float, py: Float, button: Int, action: Int) {
        if (!isGraphics || button != 1 || action == 2) return
        val frame = DemoFrame(output)
        if (py < frame.top) {
            if (action == 1 && py >= frame.top - frame.step * 2)
                color = (px / frame.width * palette.size).toInt().coerceIn(palette.indices)
        } else {
            x = (px / frame.width).coerceIn(0f, 1f)
            y = ((py - frame.top) / frame.area).coerceIn(0f, 1f)
        }
    }

    fun draw(scene: Scene, output: Output, key: MobileKey) {
        val frame = DemoFrame(output)
        with(frame) {
            if (key == graphics.key) {
                text(0, "Offline demo / Graphics", palette[color])
                text(1, "Pick a color. Drag the shape.")
                val slot = width / palette.size
                for (i in palette.indices) {
                    val inset = if (i == color) 3 else step / 3
                    box(i * slot + inset, top - step * 2 + inset, slot - inset * 2, step * 2 - inset * 2, palette[i])
                }
                box(4, top, width - 8, area, 0x181d28ff)
                val size = minOf(width / 4, area / 2, step * 5)
                val left = (width * x).roundToInt().coerceIn(size / 2, width - size / 2) - size / 2
                val upper = (area * y).roundToInt().coerceIn(size / 2, area - size / 2) - size / 2 + top
                box(left, upper, size, size, palette[color])
                box(left + size / 4, upper + size / 4, size / 2, size / 2, 0x181d28ff)
            } else {
                text(0, "Offline demo / Terminal", palette[2])
                terminals.getValue(key).lines(rows).forEachIndexed { index, line -> text(index + 1, line) }
            }
            commit(scene, epoch)
        }
    }
}

private class DemoTerminal {
    private val history = mutableListOf("Type help and press Enter.", "Swipe Controls up for Overview.", "")
    private var line = ""
    private var previous = ""
    private var offset = 0f
    private var visibleRows = 2
    private val maxOffset get() = (history.size + 1 - visibleRows).coerceAtLeast(0).toFloat()

    fun lines(rows: Int): List<String> {
        visibleRows = rows
        offset = offset.coerceAtMost(maxOffset)
        val all = history + "$ ${line}_"
        val end = all.size - offset.toInt()
        return all.subList((end - rows).coerceAtLeast(0), end)
    }

    fun scroll(dy: Float) { offset = (offset + dy).coerceIn(0f, maxOffset) }

    fun edit(before: Int, value: String): Boolean {
        val count = minOf(before, line.codePointCount(0, line.length))
        val prefix = line.substring(0, line.offsetByCodePoints(line.length, -count))
        val lines = value.replace("\r\n", "\n").replace('\r', '\n').split('\n')
            .map { it.filterNot(Char::isISOControl) }
        if (prefix.length + lines.first().length > 256 || lines.any { it.length > 256 }) return false
        offset = 0f
        line = prefix
        for ((index, text) in lines.withIndex()) {
            if (index != 0) enter()
            line += text
        }
        return true
    }

    fun key(hid: Int, mods: Int) {
        offset = 0f
        when (hid) {
            40 -> enter()
            42 -> edit(1, "")
            82 -> line = previous
            81, 41 -> line = ""
            6 -> if (mods and 2 != 0) line = ""
            15 -> if (mods and 2 != 0) history.clear()
        }
    }

    private fun enter() {
        val command = line.trim()
        history.add("$ $line")
        previous = line
        line = ""
        when (command.substringBefore(' ')) {
            "" -> Unit
            "help" -> history.addAll(listOf("ls  pwd  whoami  clear", "echo hello   Print a message", "Up arrow     Recall a command"))
            "ls" -> history.add("Documents  Pictures  notes.txt")
            "pwd" -> history.add("/home/demo")
            "whoami" -> history.add("demo")
            "clear" -> history.clear()
            "echo" -> history.add(command.substringAfter(' ', ""))
            else -> history.add("Unknown command. Try help.")
        }
        if (history.size > 64) history.subList(0, history.size - 64).clear()
    }
}

// Encode a single desktop layer and the same rounded-rectangle and text commands as a host.
private class DemoFrame(output: Output) {
    val width = output.width.coerceIn(160, 4096)
    private val height = output.height.coerceIn(120, 4096)
    val step = minOf(32, width / 16, height / 9).coerceAtLeast(10)
    val top = step * 5
    val area = (height - top - step * 4).coerceAtLeast(step * 2)
    val rows = (height / step - 5).coerceIn(2, 32)
    private val commands by lazy { ByteArray(32768).wire().apply { putInt(0) } }

    fun text(row: Int, value: String, rgba: Int = 0xcbd5e1ff.toInt()) {
        val bytes = value.takeLast((width - step) * 2 / step).toByteArray()
        commands.putShort(5).putInt(24 + bytes.size).putFloat(step / 2f).putFloat((row + .5f) * step)
            .putInt(0).putFloat(step * .75f).putInt(rgba).putInt(bytes.size).put(bytes)
    }

    fun box(x: Int, y: Int, w: Int, h: Int, rgba: Int) {
        commands.putShort(2).putInt(24).putInt(x).putInt(y).putInt(w).putInt(h)
            .putFloat(minOf(w, h) / 4f).putInt(rgba)
    }

    fun commit(scene: Scene, epoch: Long) {
        val layout = ByteArray(36 + 40 + 44).wire()
        fun rect() { layout.putInt(0).putInt(0).putInt(width).putInt(height) }
        layout.putLong(epoch).putLong(epoch).putInt(width).putInt(height).putFloat(1f)
        layout.putInt(40).putInt(1).putInt(1)
        rect()
        rect()
        layout.putInt(44).putInt(1).putLong(epoch).putInt(0)
        rect()
        layout.putInt(width).putInt(height).putFloat(1f)
        scene.applyDesktop(layout.array())
        commands.putInt(0, commands.position() - 4)
        scene.stage(1, commands.array().copyOf(commands.position()))
        scene.commit(1)
    }
}
