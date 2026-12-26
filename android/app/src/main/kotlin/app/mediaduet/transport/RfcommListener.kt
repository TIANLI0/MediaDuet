package app.mediaduet.transport

import app.mediaduet.util.MdLog
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import java.io.Closeable

enum class BluetoothListenState { UNSUPPORTED, NO_PERMISSION, OFF, LISTENING, ERROR }

/** Owns the SDP listener. A Bluetooth service restart can invalidate accept() without a radio broadcast. */
internal class RfcommListener(
    private val scope: CoroutineScope,
    private val unavailable: () -> BluetoothListenState?,
    private val open: (onFailure: (Closeable, Exception) -> Unit) -> Closeable,
    private val publish: (BluetoothListenState) -> Unit,
    private val nowMs: () -> Long,
) {
    private var server: Closeable? = null
    private var openedAt = 0L
    private var retry: Job? = null
    private var delayMs = INITIAL_DELAY_MS

    @Synchronized
    fun refresh() {
        retry?.cancel()
        retry = null
        val state = try {
            unavailable() ?: run {
                if (server == null) {
                    server = open(::onFailure)
                    openedAt = nowMs()
                }
                BluetoothListenState.LISTENING
            }
        } catch (_: SecurityException) {
            BluetoothListenState.NO_PERMISSION
        } catch (e: Exception) {
            MdLog.w("MD/Rfcomm", "Could not register RFCOMM listener", e)
            BluetoothListenState.ERROR
        }
        if (state == BluetoothListenState.ERROR) {
            recover()
        } else {
            if (state != BluetoothListenState.LISTENING) stop()
            publish(state)
        }
    }

    @Synchronized
    private fun onFailure(socket: Closeable, error: Exception) {
        // An old accept thread can unwind after stop() or after a replacement was opened.
        if (server !== socket) return
        if (nowMs() - openedAt >= MAX_DELAY_MS) delayMs = INITIAL_DELAY_MS
        MdLog.w("MD/Rfcomm", "RFCOMM listener interrupted", error)
        recover()
    }

    private fun recover() {
        closeServer()
        val waitMs = delayMs
        delayMs = (delayMs * 2).coerceAtMost(MAX_DELAY_MS)
        retry = scope.launch {
            delay(waitMs)
            synchronized(this@RfcommListener) {
                if (retry !== coroutineContext[Job]) return@launch
                retry = null
                refresh()
            }
        }
        publish(BluetoothListenState.ERROR)
    }

    private fun closeServer() {
        val socket = server
        server = null
        runCatching { socket?.close() }
    }

    @Synchronized
    fun stop() {
        retry?.cancel()
        retry = null
        delayMs = INITIAL_DELAY_MS
        closeServer()
    }

    private companion object {
        const val INITIAL_DELAY_MS = 2_000L
        const val MAX_DELAY_MS = 60_000L
    }
}
