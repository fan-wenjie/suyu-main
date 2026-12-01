// SPDX-FileCopyrightText: Copyright 2026 suyu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <jni.h>
#include <android/hardware_buffer.h>
#include <android/hardware_buffer_jni.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <unistd.h>
#include <cstdlib>
#include <linux/fcntl.h>
#include "android_protocol.h"

namespace jni {

    // Allocates one presentation-ring buffer in the frontend process (the app owns gralloc) and
    // hands the Java HardwareBuffer to Kotlin.
    static jobject JNICALL allocatePresentBuffer(JNIEnv *env, jclass clazz, jint width, jint height,
                                                 jint format, jlong usage) {
        const AHardwareBuffer_Desc desc{
            .width = static_cast<uint32_t>(width),
            .height = static_cast<uint32_t>(height),
            .layers = 1,
            .format = static_cast<uint32_t>(format),
            .usage = static_cast<uint64_t>(usage),
            .stride = 0,
            .rfu0 = 0,
            .rfu1 = 0,
        };
        AHardwareBuffer *hardwareBuffer = nullptr;
        if (AHardwareBuffer_allocate(&desc, &hardwareBuffer) != 0 || hardwareBuffer == nullptr) {
            return nullptr;
        }
        jobject ret = AHardwareBuffer_toHardwareBuffer(env, hardwareBuffer);
        AHardwareBuffer_release(hardwareBuffer);
        return ret;
    }

    // Sends a presentation-ring buffer handle to the backend over the frontend -> backend channel.
    static void JNICALL sendPresentBuffer(JNIEnv *env, jclass clazz, jint fd,
                                          jobject hardwareBuffer) {
        if (hardwareBuffer == nullptr) {
            return;
        }
        AHardwareBuffer *buffer = AHardwareBuffer_fromHardwareBuffer(env, hardwareBuffer);
        if (buffer != nullptr) {
            AHardwareBuffer_sendHandleToUnixSocket(buffer, fd);
        }
    }

    static jint JNICALL recvFileDescriptor(JNIEnv *env, jclass clazz, jint fd) {
        return ::recvFileDescriptor(fd);
    }

    static void JNICALL sendFileDescriptor(JNIEnv *env, jclass clazz, jint fd, jint value) {
        return ::sendFileDescriptor(fd, value);
    }

    static jbyteArray JNICALL recvMessage(JNIEnv *env, jclass clazz, jint fd,
                                          jintArray header) {
        std::string payload;
        const int32_t code = RecvMessage(fd, &payload);
        const jint values[2] = {code, static_cast<jint>(payload.size())};
        env->SetIntArrayRegion(header, 0, 2, values);
        if (payload.empty()) {
            return nullptr;
        }
        jbyteArray array = env->NewByteArray(static_cast<jsize>(payload.size()));
        env->SetByteArrayRegion(array, 0, static_cast<jsize>(payload.size()),
                                reinterpret_cast<const jbyte*>(payload.data()));
        return array;
    }

    static void JNICALL sendMessage(JNIEnv *env, jclass clazz, jint fd, jint num,
                                    jbyteArray payload) {
        std::string data;
        if (payload != nullptr) {
            const jsize length = env->GetArrayLength(payload);
            data.resize(static_cast<size_t>(length));
            env->GetByteArrayRegion(payload, 0, length,
                                    reinterpret_cast<jbyte*>(data.data()));
        }
        SendMessage(fd, num, data);
    }
}

static int createBackend() {
    static const char* key = "SUYU_BACKEND_ID";
    const char* str = getenv(key);
    if (!str || *str < '0' || *str > '9') return 0;
    int fd = 0, socket[2];
    while (*str >= '0' && *str <= '9')
        fd = fd * 10 - '0' + *str++;
    unsetenv(key);
    socketpair(AF_UNIX, SOCK_STREAM, 0, socket);
    if (jint pid = fork()) {
        dup2(socket[0], fd);
        close(socket[0]);
        close(socket[1]);
        return pid;
    }

    /* backend process */
    char *argv = nullptr;
    close(socket[0]);
    if (socket[1] != fileDescriptorFd) {
        dup2(socket[1], fileDescriptorFd);
        close(socket[1]);
    }
    for (int i = fileDescriptorFd + 1; i < socket[1] || i <= fd; ++i) {
        int flag = fcntl(fd, F_GETFL);
        if (!(flag & FD_CLOEXEC))
            fcntl(fd, F_SETFL, flag | FD_CLOEXEC);
    }
    return fexecve(fd, &argv, environ);
}

extern "C" jint JNI_OnLoad(JavaVM *jvm, void *reserved) {
    static const JNINativeMethod methods[] =
            {
                    {"nativeAllocatePresentBuffer", "(IIIJ)Landroid/hardware/HardwareBuffer;", (void *) &jni::allocatePresentBuffer},
                    {"nativeSendPresentBuffer",     "(ILandroid/hardware/HardwareBuffer;)V",     (void *) &jni::sendPresentBuffer},
                    {"nativeRecvFileDescriptor", "(I)I",                                 (void *) &jni::recvFileDescriptor},
                    {"nativeSendFileDescriptor", "(II)V",                                (void *) &jni::sendFileDescriptor},
                    {"nativeRecvMessage",        "(I[I)[B",                              (void *) &jni::recvMessage},
                    {"nativeSendMessage",        "(II[B)V",                              (void *) &jni::sendMessage},
            };
    signal(SIGPIPE, SIG_IGN);
    if (!createBackend()) return JNI_ERR;
    JNIEnv *env;
    if (jvm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK)
        return JNI_ERR;
    jclass clazz = env->FindClass("dev/lemon/lemon_emu/JniLibrary");
    if (env->RegisterNatives(clazz, methods, sizeof(methods) / sizeof(*methods)) < 0)
        return JNI_ERR;
    return JNI_VERSION_1_6;
}
