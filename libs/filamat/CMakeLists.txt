cmake_minimum_required(VERSION 3.19)

project(filamat)

set(TARGET         filamat)
set(PUBLIC_HDR_DIR include)

# ==================================================================================================
# Sources and headers
# ==================================================================================================
set(HDRS
        include/filamat/Enums.h
        include/filamat/MaterialBuilder.h
        include/filamat/Package.h
)

set(COMMON_PRIVATE_HDRS
        src/eiff/Chunk.h
        src/eiff/ChunkContainer.h
        src/eiff/CompressedStringChunk.h
        src/eiff/DictionaryTextChunk.h
        src/eiff/Flattener.h
        src/eiff/LineDictionary.h
        src/eiff/MaterialTextChunk.h
        src/eiff/MaterialInterfaceBlockChunk.h
        src/eiff/ShaderEntry.h
        src/eiff/SimpleFieldChunk.h
        src/PushConstantDefinitions.h)

set(COMMON_SRCS
        src/eiff/Chunk.cpp
        src/eiff/ChunkContainer.cpp
        src/eiff/CompressedStringChunk.cpp
        src/eiff/DictionaryTextChunk.cpp
        src/eiff/LineDictionary.cpp
        src/eiff/MaterialTextChunk.cpp
        src/eiff/MaterialInterfaceBlockChunk.cpp
        src/eiff/SimpleFieldChunk.cpp
        src/shaders/ShaderGenerator.cpp
        src/shaders/SibGenerator.cpp
        src/shaders/UibGenerator.cpp
        src/Enums.cpp
        src/MaterialBuilder.cpp
        src/MaterialVariants.cpp
)

# Sources and headers for filamat

set(PRIVATE_HDRS
        ${COMMON_PRIVATE_HDRS}
        src/eiff/DictionaryMetalLibraryChunk.h
        src/MetalArgumentBuffer.h
        src/sca/MslMaterialAnalyzer.h)

set(SRCS
        ${COMMON_SRCS}
        src/eiff/DictionaryMetalLibraryChunk.cpp
        src/MetalArgumentBuffer.cpp
        src/sca/MslMaterialAnalyzer.cpp
        )

if (FILAMENT_SUPPORTS_WEBGPU)
    list(APPEND PRIVATE_HDRS src/WgslExternalTextures.h)
    list(APPEND SRCS src/WgslExternalTextures.cpp)
endif ()

# ==================================================================================================
# Include and target definitions
# ==================================================================================================
include_directories(${PUBLIC_HDR_DIR})
include_directories(${CMAKE_BINARY_DIR})

# Filamat
add_library(${TARGET} STATIC ${HDRS} ${PRIVATE_HDRS} ${SRCS})
target_include_directories(${TARGET} PUBLIC ${PUBLIC_HDR_DIR})
set_target_properties(${TARGET} PROPERTIES FOLDER Libs)
target_link_libraries(${TARGET} backend_headers filabridge utils smol-v zstd)

if (FILAMENT_SUPPORTS_WEBGPU)
    target_link_libraries(${TARGET} libtint)
endif ()

# ==================================================================================================
# Compiler flags
# ==================================================================================================
if (MSVC)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /W0 /Zc:__cplusplus")
endif()

if (FILAMENT_ENABLE_MATDBG)
    add_definitions(-DFILAMENT_ENABLE_MATDBG)
endif()

# ==================================================================================================
# Installation
# ==================================================================================================

set(FILAMAT_DEPS
        filamat
        zstd
        )

set(FILAMAT_COMBINED_OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/libfilamat_combined.a")
combine_static_libs(filamat "${FILAMAT_COMBINED_OUTPUT}" "${FILAMAT_DEPS}")

set(FILAMAT_LIB_NAME ${CMAKE_STATIC_LIBRARY_PREFIX}filamat${CMAKE_STATIC_LIBRARY_SUFFIX})
install(FILES "${FILAMAT_COMBINED_OUTPUT}" DESTINATION lib/${DIST_DIR} RENAME ${FILAMAT_LIB_NAME})
install(DIRECTORY ${PUBLIC_HDR_DIR}/filamat DESTINATION include)

# Need to install libtint for filamat on Android.
# See libs/filamat/CMakeLists.txt and android/filamat-android/CMakeLists.txt.
if (ANDROID AND FILAMENT_SUPPORTS_WEBGPU)
   target_link_libraries(${TARGET} libtint_combined)
endif()

# ==================================================================================================
# Tests
# ==================================================================================================
if (FILAMENT_BUILD_TESTING AND IS_HOST_PLATFORM AND FALSE)
    project(test_filamat)
    set(TARGET test_filamat)
    set(SRCS
            tests/test_filamat.cpp
            tests/test_argBufferFixup.cpp
            tests/test_line_dictionary.cpp
            tests/test_variants.cpp)

    add_executable(${TARGET} ${SRCS})
    target_include_directories(${TARGET} PRIVATE src)
    target_link_libraries(${TARGET} filamat filaflat gtest)
    set_target_properties(${TARGET} PROPERTIES FOLDER Tests)
endif()
