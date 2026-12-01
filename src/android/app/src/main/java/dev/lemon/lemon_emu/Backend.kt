// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package dev.lemon.lemon_emu

import android.graphics.Bitmap
import android.hardware.HardwareBuffer
import android.os.Handler
import android.os.HandlerThread
import android.os.MessageQueue.OnFileDescriptorEventListener
import android.os.ParcelFileDescriptor
import android.os.RemoteException
import android.system.Os
import android.view.SurfaceHolder
import java.io.FileDescriptor
import java.lang.ref.WeakReference

object Backend : HandlerThread("Backend"), OnFileDescriptorEventListener {

    lateinit var stub: BackendApi private set

    private val threadGroup = ThreadGroup("Backend")

    private val frontend = Frontend()

    private val dispatcher = FrontendDispatcher(frontend)

    private val messageFd = ThreadLocal<ParcelFileDescriptor>()

    private lateinit var fileDescriptorFd: ParcelFileDescriptor

    /// Frontend -> backend channel carrying the presentation-ring AHardwareBuffer handles.
    private lateinit var presentBufferFd: ParcelFileDescriptor

    private lateinit var vibratorFd: ParcelFileDescriptor

    private var surface = WeakReference<SurfaceHolder>(null)

    /// The presentation ring: buffers the app process owns (gralloc lives here) and the backend
    /// imports as Vulkan images. The frontend presents them itself; the backend never touches an
    /// Android window or an AImageReader.
    private var presentBuffers: Array<HardwareBuffer?> = emptyArray()
    private var presentWidth = 0
    private var presentHeight = 0

    /// Handed back only after the next frame is on screen, so the compositor can finish reading
    /// the displayed one while the backend already fills another slot.
    private var pendingRelease = -1

    private const val PRESENT_RING_SIZE = 3
    private const val PRESENT_FORMAT = HardwareBuffer.RGBA_8888

    fun sendFileDescriptor(fd: ParcelFileDescriptor) {
        nativeSendFileDescriptor(fileDescriptorFd.fd, fd.fd)
    }

    fun handleSurfaceChanged(holder: SurfaceHolder?) {
        Handler(looper).post {
            surface = WeakReference(holder)
            if (holder == null) {
                teardownRing()
                return@post
            }
            val size = holder.surfaceFrame
            if (size.width() > 0 && size.height() > 0) {
                configureRing(size.width(), size.height())
            }
        }
    }

    fun handleSurfaceDestroyed() {
        Handler(looper).post {
            teardownRing()
            surface = WeakReference(null)
        }
    }

    private fun configureRing(width: Int, height: Int) {
        if (width == presentWidth && height == presentHeight && presentBuffers.isNotEmpty()) {
            return
        }
        teardownRing()

        // Gralloc allocation stays in the app process; the backend only imports the handles.
        // minSdk is 29, so the composer-overlay usage bit is always available.
        val usage = HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or
            HardwareBuffer.USAGE_GPU_COLOR_OUTPUT or
            HardwareBuffer.USAGE_COMPOSER_OVERLAY

        val buffers = arrayOfNulls<HardwareBuffer>(PRESENT_RING_SIZE)
        for (i in buffers.indices) {
            val buffer = nativeAllocatePresentBuffer(width, height, PRESENT_FORMAT, usage.toLong())
            if (buffer == null) {
                buffers.forEach { it?.close() }
                return
            }
            buffers[i] = buffer
            nativeSendPresentBuffer(presentBufferFd.fd, buffer)
        }
        try {
            if (!stub.Graphics_configureRing(width, height, PRESENT_FORMAT, PRESENT_RING_SIZE)) {
                buffers.forEach { it?.close() }
                return
            }
        } catch (e: RemoteException) {
            Backend.handleException(e)
            buffers.forEach { it?.close() }
            return
        }
        presentBuffers = buffers
        presentWidth = width
        presentHeight = height
        pendingRelease = -1
    }

    private fun teardownRing() {
        if (presentBuffers.isEmpty()) {
            return
        }
        presentBuffers.forEach { it?.close() }
        presentBuffers = emptyArray()
        presentWidth = 0
        presentHeight = 0
        pendingRelease = -1
        try {
            stub.Graphics_teardownRing()
        } catch (e: RemoteException) {
            Backend.handleException(e)
        }
    }

    /// Called from the frontend dispatcher (backend -> frontend IPC) when a frame is ready.
    fun onFrameReady(index: Int) {
        Handler(looper).post { presentFrame(index) }
    }

    private fun presentFrame(index: Int) {
        val buffer = presentBuffers.getOrNull(index) ?: return
        if (buffer.isClosed) {
            return
        }
        surface.get()?.let { holder ->
            if (holder.surface.isValid) {
                Bitmap.wrapHardwareBuffer(buffer, null)?.let { bitmap ->
                    holder.unlockCanvasAndPost(holder.lockHardwareCanvas().apply {
                        drawBitmap(bitmap, 0f, 0f, null)
                    })
                    bitmap.recycle()
                }
            }
        }
        // A newer frame is on screen now: give the previous slot back to the renderer.
        if (pendingRelease >= 0) {
            try {
                stub.Graphics_bufferReleased(pendingRelease)
            } catch (e: RemoteException) {
                Backend.handleException(e)
                return
            }
        }
        pendingRelease = index
    }

    override fun onFileDescriptorEvents(fd: FileDescriptor, events: Int): Int {
        try {
            when (fd) {
                fileDescriptorFd.fileDescriptor -> {
                    val nativeFd = nativeRecvFileDescriptor(fileDescriptorFd.fd)
                    if (nativeFd < 0) {
                        LemonApplication.application.exit()
                        return -1
                    }
                    val newFd = ParcelFileDescriptor.fromFd(nativeFd)
                    Thread(threadGroup) {
                        this.messageFd.set(newFd)
                        try {
                            serveCalls(newFd.fd)
                        } catch (e: RemoteException) {
                            e.printStackTrace()
                        }
                    }.start()
                }

                vibratorFd.fileDescriptor -> {
                    val buffer = ByteArray(8)
                    Os.read(vibratorFd.fileDescriptor, buffer, 0, buffer.size)
                    val minTime = buffer[0].toUInt().or(buffer[1].toUInt().shl(8))
                    val maxTime = buffer[2].toUInt().or(buffer[3].toUInt().shl(8))
                    val minAmplitude = buffer[4].toUInt()
                    val maxAmplitude = buffer[6].toUInt()
                    LemonApplication.application.vibrate(
                        ((minTime + maxTime).shr(1)).toLong(),
                        (minAmplitude + maxAmplitude).shr(1).toInt()
                    )
                }
            }
        } catch (e: Exception) {
            e.printStackTrace()
        } finally {
            looper.queue.addOnFileDescriptorEventListener(fd, events, this)
        }
        return 0
    }

    override fun onLooperPrepared() {
        val events = OnFileDescriptorEventListener.EVENT_INPUT
        val queue = this.looper.queue
        queue.addOnFileDescriptorEventListener(fileDescriptorFd.fileDescriptor, events, this)
        queue.addOnFileDescriptorEventListener(vibratorFd.fileDescriptor, events, this)
    }

    // Accepts calls from the backend on one of its per-thread sockets and
    // answers them with the frontend dispatcher.
    @kotlin.Throws(RemoteException::class)
    private fun serveCalls(fd: Int) {
        while (true) {
            val header = IntArray(2)
            val payload = nativeRecvMessage(fd, header)
            val code = header[0]
            if (code < 0) return
            if (code == 0) throw RemoteException("Backend disconnected")
            nativeSendMessage(fd, -code, dispatcher.dispatch(code, payload ?: ByteArray(0)))
        }
    }

    // Issues one backend call and blocks until its reply arrives. Calls from
    // the backend that arrive while waiting are served inline.
    @kotlin.Throws(RemoteException::class)
    fun transact(method: Int, request: ByteArray): ByteArray {
        val fd = messageFd.get()?.fd ?: let {
            val ret = arrayOf(ByteArray(0))
            NativeLibrary.postToMainLooper {
                ret[0] = transact(method, request)
            }
            return ret[0]
        }
        nativeSendMessage(fd, method, request)
        while (true) {
            val header = IntArray(2)
            val payload = nativeRecvMessage(fd, header)
            val code = header[0]
            if (code < 0) {
                if (code == -method) {
                    return payload ?: ByteArray(0)
                }
                throw RemoteException("Unexpected reply code $code")
            }
            if (code == 0) throw RemoteException("Backend disconnected")
            nativeSendMessage(fd, -code, dispatcher.dispatch(code, payload ?: ByteArray(0)))
        }
    }

    @Synchronized
    fun getThreadById(id: Long): Thread? {
        val count = threadGroup.activeCount()
        if (count < 1) return null
        val threads: Array<Thread?> = Array(count) { null }
        threadGroup.enumerate(threads)
        threads.all {
            it?.apply {
                if (this.id == id) {
                    return@getThreadById this
                }
            }
            true
        }
        return null
    }

    fun initialize(fd: ParcelFileDescriptor): Backend {
        this.fileDescriptorFd = fd
        this.presentBufferFd = ParcelFileDescriptor.fromFd(nativeRecvFileDescriptor(fd.fd))
        this.vibratorFd = ParcelFileDescriptor.fromFd(nativeRecvFileDescriptor(fd.fd))
        this.stub = BackendApi { method, request -> transact(method, request) }
        return this
    }

    fun handleException(e: Exception) {
        e.printStackTrace()
        NativeLibrary.stopMainLooper(-1)
        LemonApplication.application.exit()
    }
}
