package app.mediaduet.transport

import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.TestScope
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.Closeable
import java.io.IOException

@OptIn(ExperimentalCoroutinesApi::class)
class RfcommListenerTest {
    private class Socket(val failed: (Closeable, Exception) -> Unit) : Closeable {
        var closed = false
        override fun close() { closed = true }
        fun interrupt() = failed(this, IOException("Bluetooth service interrupted"))
    }

    private class Fixture(scope: TestScope) {
        val sockets = mutableListOf<Socket>()
        val states = mutableListOf<BluetoothListenState>()
        var blocked: BluetoothListenState? = null
        var openError: Exception? = null
        var attempts = 0
        val listener = RfcommListener(
            scope = scope,
            unavailable = { blocked },
            open = { failed ->
                attempts++
                openError?.let { throw it }
                Socket(failed).also { sockets.add(it) }
            },
            publish = { states.add(it) },
            nowMs = { scope.testScheduler.currentTime },
        )
    }

    @Test
    fun acceptFailureRecoversWithoutRadioBroadcastAndIgnoresOldSockets() = runTest {
        val f = Fixture(this)
        f.listener.refresh()
        f.listener.refresh()
        val old = f.sockets.single()
        old.interrupt()
        assertTrue(old.closed)
        assertEquals(BluetoothListenState.ERROR, f.states.last())
        advanceTimeBy(2_000)
        assertEquals(1, f.attempts)
        runCurrent()
        assertEquals(2, f.attempts)
        old.interrupt()
        advanceTimeBy(120_000)
        assertEquals(BluetoothListenState.LISTENING, f.states.last())
        assertEquals(2, f.attempts)
        assertFalse(f.sockets.last().closed)
        f.listener.stop()
    }

    @Test
    fun registrationFailuresBackOffAndStableListenerResetsDelay() = runTest {
        val f = Fixture(this)
        f.openError = IOException("Bluetooth service unavailable")
        f.listener.refresh()
        for (wait in listOf(2, 4, 8, 16, 32, 60, 60)) {
            val before = f.attempts
            advanceTimeBy(wait * 1_000L)
            assertEquals(before, f.attempts)
            runCurrent()
            assertEquals(before + 1, f.attempts)
        }
        f.openError = null
        advanceTimeBy(120_001)
        f.sockets.single().interrupt()
        advanceTimeBy(2_001)
        assertEquals(2, f.sockets.size)
        f.listener.stop()
    }

    @Test
    fun radioAndPermissionAreCheckedAgainBeforeRetry() = runTest {
        for (state in listOf(BluetoothListenState.OFF, BluetoothListenState.NO_PERMISSION, BluetoothListenState.UNSUPPORTED)) {
            val f = Fixture(this)
            f.listener.refresh()
            f.sockets.single().interrupt()
            f.blocked = state
            advanceTimeBy(120_000)
            assertEquals(state, f.states.last())
            assertEquals(1, f.attempts)
            f.blocked = null
            f.listener.refresh()
            assertEquals(BluetoothListenState.LISTENING, f.states.last())
            f.listener.stop()
        }
    }

    @Test
    fun stopCancelsPendingRecoveryAndLateCallbacksCannotRestartIt() = runTest {
        val f = Fixture(this)
        f.listener.refresh()
        f.sockets.single().interrupt()
        f.listener.stop()
        advanceTimeBy(60_000)
        assertEquals(1, f.attempts)
        f.listener.refresh()
        f.listener.stop()
        f.sockets.last().interrupt()
        advanceTimeBy(60_000)
        assertTrue(f.sockets.all { it.closed })
        assertEquals(2, f.attempts)
    }

    @Test
    fun permissionRevocationWhileOpeningDoesNotSpin() = runTest {
        val f = Fixture(this)
        f.openError = SecurityException()
        f.listener.refresh()
        advanceTimeBy(120_000)
        assertEquals(1, f.attempts)
        assertEquals(BluetoothListenState.NO_PERMISSION, f.states.last())
    }
}
