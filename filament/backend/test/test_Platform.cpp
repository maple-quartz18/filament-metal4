/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "BackendTest.h"

#include <private/backend/Driver.h>
#include <private/backend/PlatformFactory.h>

#include <backend/Platform.h>
#include <utils/Panic.h>

#include <gtest/gtest.h>

#include <array>

namespace test {

using namespace filament;
using namespace filament::backend;

class PlatformTest : public BackendTest {
public:
    PlatformTest() = default;
};


TEST_F(PlatformTest, GetDeviceInfo) {
    Platform* platform = getPlatform();
    Driver* driver = &getDriver();
    auto backend = BackendTest::sBackend;

    ASSERT_NE(platform, nullptr);

    // Test valid queries for the current platform.
    if (backend == Backend::OPENGL) {
        platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_RENDERER, driver);
        platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_VENDOR, driver);
        platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_VERSION, driver);

        // Test that calling with nullptr driver on supported types returns empty CString
        EXPECT_TRUE(platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_RENDERER, nullptr)
                        .empty());
        EXPECT_TRUE(
                platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_VENDOR, nullptr).empty());
        EXPECT_TRUE(
                platform->getDeviceInfo(Platform::DeviceInfoType::OPENGL_VERSION, nullptr).empty());


    }
}

} // namespace test
