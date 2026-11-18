cmake_minimum_required(VERSION 3.19)
project(filament C ASM)

set(TARGET backend)
set(PUBLIC_HDR_DIR include)
set(GENERATION_ROOT ${CMAKE_CURRENT_BINARY_DIR})

# ==================================================================================================
# Sources and headers
# ==================================================================================================
set(PUBLIC_HDRS
        include/backend/AcquiredImage.h
        include/backend/BufferDescriptor.h
        include/backend/CallbackHandler.h
        include/backend/DescriptorSetOffsetArray.h
        include/backend/DriverApiForward.h
        include/backend/DriverEnums.h
        include/backend/Handle.h
        include/backend/PipelineState.h
        include/backend/PixelBufferDescriptor.h
        include/backend/Platform.h
        include/backend/Program.h
        include/backend/SamplerDescriptor.h
        include/backend/TargetBufferInfo.h
)

set(SRCS
        src/BackendUtils.cpp
        src/BlobCacheKey.cpp
        src/Callable.cpp
        src/CallbackManager.cpp
        src/CircularBuffer.cpp
        src/CommandBufferQueue.cpp
        src/CommandStream.cpp
        src/CompilerThreadPool.cpp
        src/Driver.cpp
        src/Handle.cpp
        src/HandleAllocator.cpp
        src/JobQueue.cpp
        src/ostream.cpp
        src/noop/NoopDriver.cpp
        src/noop/PlatformNoop.cpp
        src/Platform.cpp
        src/PlatformFactory.cpp
        src/Program.cpp
        src/ThreadPriorityOverride.cpp
)

set(PRIVATE_HDRS
        include/private/backend/CircularBuffer.h
        include/private/backend/CommandBufferQueue.h
        include/private/backend/CommandStream.h
        include/private/backend/Dispatcher.h
        include/private/backend/Driver.h
        include/private/backend/DriverApi.h
        include/private/backend/DriverAPI.inc
        include/private/backend/HandleAllocator.h
        include/private/backend/PlatformFactory.h
        src/CallbackManager.h
        src/CommandStreamDispatcher.h
        src/CompilerThreadPool.h
        src/DataReshaper.h
        src/DriverBase.h
        src/JobQueue.h
        src/ThreadPriorityOverride.h
)

# ==================================================================================================
# Metal Sources
# ==================================================================================================

if (FILAMENT_SUPPORTS_METAL)
    set(METAL_OBJC_SRCS
            src/metal/Metal4CommandBatch.mm
            src/metal/Metal4RenderAdapter.mm
            src/metal/MetalBlitter.mm
            src/metal/MetalBuffer.mm
            src/metal/MetalContext.mm
            src/metal/MetalDriver.mm
            src/metal/MetalEnums.mm
            src/metal/MetalExternalImage.mm
            src/metal/MetalHandles.mm
            src/metal/MetalShaderCompiler.mm
            src/metal/MetalState.mm
            src/metal/MetalTimerQuery.mm
            src/metal/MetalUtils.mm
            src/metal/PlatformMetal.mm
    )

    list(APPEND SRCS ${METAL_OBJC_SRCS})

    option(FILAMENT_METAL_PROFILING "Enable profiling for the Metal backend" OFF)
    option(FILAMENT_METAL4_TEST_SEAM "Enable Metal 4 feedback fault injection for test builds" OFF)
    if (FILAMENT_METAL4_TEST_SEAM AND (NOT FILAMENT_BUILD_TESTING OR
            CMAKE_CONFIGURATION_TYPES OR NOT CMAKE_BUILD_TYPE STREQUAL "Debug"))
        message(FATAL_ERROR "FILAMENT_METAL4_TEST_SEAM requires a single-config macOS Debug test build")
    endif()
endif()

# ==================================================================================================
# Includes & target definition
# ==================================================================================================
# specify where our headers are
include_directories(${PUBLIC_HDR_DIR})
include_directories(src)
include_directories(${GENERATION_ROOT})

# we're building a library
add_library(${TARGET} STATIC ${PRIVATE_HDRS} ${PUBLIC_HDRS} ${SRCS})

# specify where the public headers of this library are
target_include_directories(${TARGET} PUBLIC ${PUBLIC_HDR_DIR})

# add this subproject to the Filament folder
set_target_properties(${TARGET} PROPERTIES FOLDER Filament)

# we need to export the headers properly for backend.lib on windows
# ==================================================================================================
# Expose a header-only target to minimize dependencies.
# ==================================================================================================

add_library(${TARGET}_headers INTERFACE)
target_include_directories(${TARGET}_headers INTERFACE ${PUBLIC_HDR_DIR})

# ==================================================================================================
# Dependencies
# ==================================================================================================

if (FILAMENT_USE_SWIFTSHADER)
    target_link_libraries(${TARGET} PUBLIC ${SWIFTSHADER_VK})
endif()

if (APPLE)
    target_link_libraries(${TARGET} PRIVATE "-framework Cocoa")
    target_link_libraries(${TARGET} PRIVATE "-framework QuartzCore")
endif()

target_link_libraries(${TARGET} PUBLIC math)
target_link_libraries(${TARGET} PUBLIC utils)

if (FILAMENT_USE_ABSEIL_LOGGING)
    target_link_libraries(${TARGET} PRIVATE absl::log)
endif()

if (FILAMENT_SUPPORTS_METAL)
    target_link_libraries(${TARGET} PUBLIC "-framework Metal -framework CoreVideo -framework MetalFX")
endif()

# ==================================================================================================
# Compiler flags
# ==================================================================================================
set(OPTIMIZATION_FLAGS
    -ffast-math
    -fno-finite-math-only
    -ffp-contract=fast
    -fvisibility-inlines-hidden
    -fstrict-vtable-pointers
)
set(FILAMENT_WARNINGS
    -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
    -Wextra-semi -Wnewline-eof -Wdeprecated -Wundef
    -Wgnu-conditional-omitted-operand
    -Wweak-vtables -Wnon-virtual-dtor -Wclass-varargs -Wimplicit-fallthrough
    -Wover-aligned -Wreorder-init-list
    -Werror
)
target_compile_options(${TARGET} PRIVATE "-fobjc-arc")

target_compile_options(${TARGET} PRIVATE
        ${FILAMENT_WARNINGS}
        $<$<CONFIG:Release>:${OPTIMIZATION_FLAGS}>
        $<$<AND:$<PLATFORM_ID:Darwin>,$<CONFIG:Release>>:${DARWIN_OPTIMIZATION_FLAGS}>
)

if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(${TARGET} PRIVATE -Wthread-safety)
endif()

if (FILAMENT_SUPPORTS_METAL)
    target_compile_definitions(${TARGET} PRIVATE $<$<BOOL:${FILAMENT_METAL_PROFILING}>:FILAMENT_METAL_PROFILING>)
    target_compile_definitions(${TARGET} PRIVATE $<$<BOOL:${FILAMENT_METAL4_TEST_SEAM}>:FILAMENT_METAL4_TEST_SEAM>)
endif()

# ==================================================================================================
# Linker flags
# ==================================================================================================



# ==================================================================================================
# Installation
# ==================================================================================================
set(INSTALL_TYPE ARCHIVE)
install(TARGETS ${TARGET} ${INSTALL_TYPE} DESTINATION lib/${DIST_DIR})
install(TARGETS ${INSTALL_TYPE} DESTINATION lib/${DIST_DIR})
install(DIRECTORY ${PUBLIC_HDR_DIR}/backend DESTINATION include)

# ==================================================================================================
# Test
# ==================================================================================================
if (FILAMENT_BUILD_TESTING AND FALSE)
    if (APPLE)
        set(BACKEND_TEST_SRC
            test/BackendTest.cpp
            test/TrianglePrimitive.cpp
            test/Arguments.cpp
            test/ImageExpectations.cpp
            test/Lifetimes.cpp
            test/PlatformRunner.cpp
            test/Shader.cpp
            test/SharedShaders.cpp
            test/Skip.cpp
            test/test_Autoresolve.cpp
            test/test_FeedbackLoops.cpp
            test/test_Blit.cpp
            test/test_MissingRequiredAttributes.cpp
            test/test_ReadPixels.cpp
            test/test_TimerQuery.cpp
            test/test_ReadTexture.cpp
            test/test_BufferUpdates.cpp
            test/test_AsyncCompletion.cpp
            test/test_Callbacks.cpp
            test/test_CallbackManager.cpp
            test/test_JobQueue.cpp
            test/test_MemoryMappedBuffer.cpp
            test/test_MsaaSwapChain.cpp
            test/test_FrameRateControl.cpp
            test/test_MRT.cpp
            test/test_PushConstants.cpp
            test/test_SpecializationConstants.cpp
            test/test_LoadImage.cpp
            test/test_StencilBuffer.cpp
            test/test_Scissor.cpp
            test/test_MipLevels.cpp
            test/test_Handles.cpp
            test/test_BackendUtils.cpp
            test/test_BlobCacheKey.cpp
            test/test_CircularBuffer.cpp
            test/test_CommandBufferQueue.cpp
            test/test_DescriptorSet.cpp
            test/test_Template.cpp
            test/test_ThreadPriorityOverride.cpp
            test/test_AsyncUploads.cpp
            test/test_Platform.cpp
        )
        if (APPLE)
            # Metal-specific tests
            list(APPEND BACKEND_TEST_SRC
                test/test_MetalAsyncJobs.mm
                test/test_MetalBlitter.mm
            )
        endif()
        set(BACKEND_TEST_LIBS
            absl::str_format
            backend
            gtest
            filamat
            )
        # imageio drives the golden-image comparison and is only built for host
        # platforms (see the IS_HOST_PLATFORM block in the root CMakeLists).
        # NOTE: this must not be `if (TARGET imageio)` — imageio is added after
        # filament/backend, so the target does not exist yet at this point.
        if (IS_HOST_PLATFORM)
            list(APPEND BACKEND_TEST_LIBS imageio)
        endif()
        # Create input/output directories for test result images.
        file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/images/actual_images)
        file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/images/diff_images)
        file(COPY test/expected_images DESTINATION ${CMAKE_CURRENT_BINARY_DIR}/images)
    endif()

    if (APPLE)
        list(APPEND BACKEND_TEST_SRC
            test/test_RenderExternalImage.cpp)
        add_library(backend_test STATIC ${BACKEND_TEST_SRC})
        target_link_libraries(backend_test PUBLIC ${BACKEND_TEST_LIBS})
        target_compile_options(backend_test PRIVATE "-fobjc-arc")
        target_compile_definitions(backend_test PRIVATE $<$<BOOL:${FILAMENT_METAL4_TEST_SEAM}>:FILAMENT_METAL4_TEST_SEAM>)

        set(BACKEND_TEST_DEPS
                OSDependent
                backend_test
                getopt
                gtest
                )

        target_link_libraries(backend_test PRIVATE image imageio)
        list(APPEND BACKEND_TEST_DEPS image)

        set(BACKEND_TEST_COMBINED_OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/libbackendtest_combined.a")
        combine_static_libs(backend_test "${BACKEND_TEST_COMBINED_OUTPUT}" "${BACKEND_TEST_DEPS}")

        set(BACKEND_TEST_LIB_NAME ${CMAKE_STATIC_LIBRARY_PREFIX}backend_test${CMAKE_STATIC_LIBRARY_SUFFIX})

        if (INSTALL_BACKEND_TEST)
            install(FILES "${BACKEND_TEST_COMBINED_OUTPUT}" DESTINATION lib/${DIST_DIR} RENAME ${BACKEND_TEST_LIB_NAME})
            install(FILES test/PlatformRunner.h DESTINATION include/backend_test)
        endif()

        set_target_properties(backend_test PROPERTIES FOLDER Tests)

        if (APPLE)
            add_executable(backend_test_mac test/mac_runner.mm)
            target_link_libraries(backend_test_mac PRIVATE
                    "-framework Metal -framework MetalFX -framework AppKit -framework QuartzCore")
            # Because each test case is a separate file, the -force_load flag is necessary to prevent the
            # linker from removing "unused" symbols.
            target_link_libraries(backend_test_mac PRIVATE -force_load backend_test)
            set_target_properties(backend_test_mac PROPERTIES FOLDER Tests)

            # This is needed after XCode 15.3
            set_target_properties(backend_test_mac PROPERTIES BUILD_WITH_INSTALL_RPATH TRUE)
            set_target_properties(backend_test_mac PROPERTIES INSTALL_RPATH /usr/local/lib)
        endif()
    endif()


    # ==================================================================================================
    # Compute tests
    #
    #
    #add_executable(compute_test
    #        test/ComputeTest.cpp
    #        test/Arguments.cpp
    #        test/test_ComputeBasic.cpp
    #        )
    #
    #target_link_libraries(compute_test PRIVATE
    #        backend
    #        getopt
    #        gtest
    #        )
    #
    #set_target_properties(compute_test PROPERTIES FOLDER Tests)
    #
    #endif()

endif()

if (FILAMENT_BUILD_TESTING AND FILAMENT_SUPPORTS_METAL AND APPLE)
    add_executable(metal_utils_test test/MetalTest.mm)
    target_compile_options(metal_utils_test PRIVATE "-fobjc-arc")
    target_compile_definitions(metal_utils_test PRIVATE
            $<$<BOOL:${FILAMENT_METAL4_TEST_SEAM}>:FILAMENT_METAL4_TEST_SEAM>)
    target_link_libraries(metal_utils_test PRIVATE backend gtest)
    set_target_properties(metal_utils_test PROPERTIES FOLDER Tests)
endif()
