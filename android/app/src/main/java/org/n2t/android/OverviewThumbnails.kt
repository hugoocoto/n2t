package org.n2t.android

import androidx.compose.runtime.mutableIntStateOf

internal val MobileKey.rowKey get() = "$id:$launch"

// One cache per connection. Only the scene worker produces images, directly into the cache.
internal class OverviewThumbnails<T : Any> {
    private class Request(val key: MobileKey, val stamp: DesktopStamp)
    @Volatile private var pending: Request? = null
    val requested get() = pending != null
    private val images = LinkedHashMap<String, T>(8, .75f, true)
    private val version = mutableIntStateOf(0)

    @Synchronized operator fun get(rowKey: String): T? {
        version.intValue // Observe changes without retaining old bitmaps in Compose snapshots.
        return images[rowKey]
    }

    @Synchronized fun request(state: MobileState?, presented: DesktopStamp?) {
        if (presented == null || state?.matches(presented) != true) return
        val key = state.selected ?: return
        val current = pending
        if (current?.key != key || current.stamp != presented) pending = Request(key, presented)
    }

    fun capture(state: MobileState?, scene: DesktopStamp?, presented: () -> DesktopStamp?, draw: () -> T?) {
        val request = pending ?: return
        val image = if (state?.selected == request.key && state.matches(request.stamp) &&
            scene == request.stamp && presented() == request.stamp) draw() else null
        synchronized(this) {
            if (pending !== request) return
            pending = null
            if (image == null || presented() != request.stamp) return
            put(request.key, image)
        }
    }

    @Synchronized fun put(key: MobileKey, image: T) {
        images[key.rowKey] = image
        if (images.size > 8) images.remove(images.keys.first())
        version.intValue++
    }

    @Synchronized fun clear() {
        pending = null
        if (images.isEmpty()) return
        images.clear()
        version.intValue++
    }
}
