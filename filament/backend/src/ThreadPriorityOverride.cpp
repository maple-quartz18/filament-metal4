/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 */

#include "ThreadPriorityOverride.h"

#include <pthread.h>
#include <sys/qos.h>

namespace filament::backend {

ThreadPriorityOverride::ThreadPriorityOverride(bool const enabled) noexcept
        : mEnabled(enabled) {}

ThreadPriorityOverride::~ThreadPriorityOverride() noexcept {
    pthread_override_t override = mOverride.exchange(nullptr, std::memory_order_relaxed);
    if (override) {
        pthread_override_qos_class_end_np(override);
    }
}

void ThreadPriorityOverride::registerCurrentThread() noexcept {
    if (!mEnabled) return;
    pthread_t const self = pthread_self();
    mThread.store(self, std::memory_order_seq_cst);
    if (mOverrideRequested.load(std::memory_order_seq_cst)) {
        applyOverride(self);
    }
}

void ThreadPriorityOverride::startOverride() noexcept {
    if (!mEnabled) return;
    mOverrideRequested.store(true, std::memory_order_seq_cst);
    pthread_t const thread = mThread.load(std::memory_order_seq_cst);
    if (thread) applyOverride(thread);
}

void ThreadPriorityOverride::endOverride() noexcept {
    if (!mEnabled) return;
    pthread_override_t const override = mOverride.exchange(nullptr, std::memory_order_seq_cst);
    if (override) pthread_override_qos_class_end_np(override);
}

void ThreadPriorityOverride::restorePriority() noexcept {}

bool ThreadPriorityOverride::isOverrideRequested() const noexcept {
    return mOverrideRequested.load(std::memory_order_acquire);
}

bool ThreadPriorityOverride::isOverridden() const noexcept {
    return mOverride.load(std::memory_order_acquire) != nullptr;
}

void ThreadPriorityOverride::applyOverride(pthread_t const thread) noexcept {
    pthread_override_t expected = nullptr;
    pthread_override_t const overrideQos =
            pthread_override_qos_class_start_np(thread, QOS_CLASS_USER_INTERACTIVE, 0);
    if (overrideQos &&
            !mOverride.compare_exchange_strong(expected, overrideQos, std::memory_order_seq_cst)) {
        pthread_override_qos_class_end_np(overrideQos);
    }
}

} // namespace filament::backend
