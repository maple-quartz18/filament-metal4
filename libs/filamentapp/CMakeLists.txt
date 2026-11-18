cmake_minimum_required(VERSION 3.19)
project(filamentapp C ASM)

if (FILAMENT_SKIP_SAMPLES)
    return()
endif()

set(TARGET filamentapp)
set(PUBLIC_HDR_DIR include)

set(FILAMENTAPP_HAS_ASSIMP TRUE)

# ImGui is used by the desktop application and sample tooling.
set(FILAMENTAPP_HAS_IMGUI TRUE)

set(ROOT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(GENERATION_ROOT ${CMAKE_CURRENT_BINARY_DIR})
set(RESOURCE_DIR  "${GENERATION_ROOT}/generated/resources")
set(MATERIAL_DIR  "${GENERATION_ROOT}/generated/material")

# ==================================================================================================
# Headers, sources, libraries, and resources.
# ==================================================================================================

set(PUBLIC_HDRS
        include/filamentapp/AssetLoader.h
        include/filamentapp/AssetWriter.h
        include/filamentapp/DesktopAssetLoader.h
        include/filamentapp/DesktopAssetWriter.h
        include/filamentapp/Config.h
        include/filamentapp/Cube.h
        include/filamentapp/Grid.h
        include/filamentapp/FilamentApp.h
        include/filamentapp/FilamentApp2.h
        include/filamentapp/HeadlessDisplayManager.h
        include/filamentapp/IBL.h
        include/filamentapp/IcoSphere.h
        include/filamentapp/Sphere.h
)

if (APPLE)
    list(APPEND PUBLIC_HDRS include/filamentapp/MacDisplayManager.h)
endif()

set(SRCS
        src/Cube.cpp
        src/DesktopAssetLoader.cpp
        src/DesktopAssetWriter.cpp
        src/Grid.cpp
        src/FilamentApp.cpp
        src/FilamentApp2.cpp
        src/display_managers/HeadlessDisplayManager.cpp
        src/IBL.cpp
        src/IcoSphere.cpp
        src/Sphere.cpp
        src/PlatformHelper.cpp
        src/PlatformHelper.h
        include/filamentapp/DisplayManager.h
        include/filamentapp/AppEvent.h
        src/FilamentAppGui.h
        src/FilamentAppGui.cpp
)

if (FILAMENTAPP_HAS_ASSIMP)
    list(APPEND PUBLIC_HDRS
            include/filamentapp/MeshAssimp.h
    )
    list(APPEND SRCS
            src/MeshAssimp.cpp
    )
endif()

if (APPLE)
    list(APPEND SRCS src/display_managers/MacDisplayManager.mm)
endif()

set(LIBS
        camutils
        filament
        filament-iblprefilter
        geometry
        image
        imageio-lite
        ktxreader
        math
        stb
        utils
)

if (FILAMENTAPP_HAS_ASSIMP)
    # filamat is only needed by MeshAssimp, which builds materials at runtime.
    list(APPEND LIBS
        assimp
        filamat
    )
endif()

if (FILAMENTAPP_HAS_IMGUI)
    list(APPEND LIBS
        filagui
        imgui
    )
endif()

if (IS_HOST_PLATFORM)
    list(APPEND LIBS
        civetweb
        imageio
    )
endif()

set(MATERIAL_SRCS
        materials/aiDefaultMat.mat
        materials/aiDefaultTrans.mat
        materials/depthVisualizer.mat
        materials/transparentColor.mat
)

if (APPLE)
    list(APPEND LIBS "-framework Cocoa -framework QuartzCore")
endif()

# ==================================================================================================
# Compile resources
# ==================================================================================================

if (CMAKE_CROSSCOMPILING OR FILAMENT_IMPORT_PREBUILT_EXECUTABLES)
    include(${IMPORT_EXECUTABLES})
endif()

file(MAKE_DIRECTORY ${MATERIAL_DIR})
file(MAKE_DIRECTORY ${RESOURCE_DIR})

set(RESOURCE_BINS)

set (MATC_FLAGS ${MATC_BASE_FLAGS})
if (FILAMENT_SAMPLES_STEREO_TYPE STREQUAL "instanced")
    set (MATC_FLAGS ${MATC_FLAGS} -PstereoscopicType=instanced)
    add_definitions(-DFILAMENT_SAMPLES_STEREO_TYPE_INSTANCED)
elseif (FILAMENT_SAMPLES_STEREO_TYPE STREQUAL "multiview")
    set (MATC_FLAGS ${MATC_FLAGS} -PstereoscopicType=multiview)
    add_definitions(-DFILAMENT_SAMPLES_STEREO_TYPE_MULTIVIEW)
endif ()

foreach (mat_src ${MATERIAL_SRCS})
    get_filename_component(localname "${mat_src}" NAME_WE)
    get_filename_component(fullname "${mat_src}" ABSOLUTE)
    set(output_path "${MATERIAL_DIR}/${localname}.filamat")
    add_custom_command(
            OUTPUT ${output_path}
            COMMAND matc ${MATC_FLAGS} -o ${output_path} ${fullname}
            MAIN_DEPENDENCY ${mat_src}
            DEPENDS matc
            COMMENT "Compiling material ${mat_src} to ${output_path}"
    )
    list(APPEND RESOURCE_BINS ${output_path})
endforeach()

get_resgen_vars(${RESOURCE_DIR} filamentapp)

add_custom_command(
        OUTPUT ${RESGEN_OUTPUTS}
        COMMAND resgen ${RESGEN_FLAGS} ${RESOURCE_BINS}
        DEPENDS resgen ${RESOURCE_BINS}
        COMMENT "Aggregating resources"
)

if (DEFINED RESGEN_SOURCE_FLAGS)
    set_source_files_properties(${RESGEN_SOURCE} PROPERTIES COMPILE_FLAGS ${RESGEN_SOURCE_FLAGS})
endif()

# CMake fails to invoke ar on Windows unless there is at least one C/C++ file in the library.
set(DUMMY_SRC "${RESOURCE_DIR}/dummy.c")
add_custom_command(OUTPUT ${DUMMY_SRC} COMMAND echo "//" > ${DUMMY_SRC})

add_library(filamentapp-resources ${DUMMY_SRC} ${RESGEN_SOURCE})
set_target_properties(filamentapp-resources PROPERTIES FOLDER Samples/Resources)

# ==================================================================================================
# Include and target definitions
# ==================================================================================================

include_directories(${PUBLIC_HDR_DIR})

add_library(${TARGET} STATIC ${PUBLIC_HDRS} ${SRCS})

target_link_libraries(${TARGET} PUBLIC ${LIBS} filamentapp-resources)

target_include_directories(${TARGET} PUBLIC ${PUBLIC_HDR_DIR})
set_target_properties(${TARGET} PROPERTIES FOLDER Libs)
target_include_directories(${TARGET} PRIVATE
        ${GENERATION_ROOT}
        ${ROOT_DIR}/imageio/include
)

if (FILAMENTAPP_HAS_ASSIMP)
    target_include_directories(${TARGET} PRIVATE
            ${ROOT_DIR}/../third_party/libassimp/include
    )
endif()

# ==================================================================================================
# Compiler flags
# ==================================================================================================

target_compile_options(${TARGET} PRIVATE -Wno-deprecated-register)

if (FILAMENTAPP_HAS_ASSIMP)
    target_compile_definitions(${TARGET} PRIVATE FILAMENTAPP_HAS_ASSIMP)
endif()
if (FILAMENTAPP_HAS_IMGUI)
    target_compile_definitions(${TARGET} PRIVATE FILAMENTAPP_HAS_IMGUI)
endif()


# ==================================================================================================
# Installation
# ==================================================================================================
install(TARGETS filamentapp filamentapp-resources ARCHIVE DESTINATION lib/${DIST_DIR} LIBRARY DESTINATION lib/${DIST_DIR})
