cmake_minimum_required(VERSION 3.16)
project(HomeTranslator CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Compiler flags are scoped to HomeTranslator target below so FetchContent dependencies stay warning-free

# --- Detect Target OS and Architecture for libinfer ---
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _proc_lower)
if(DEFINED CMAKE_GENERATOR_PLATFORM AND NOT CMAKE_GENERATOR_PLATFORM STREQUAL "")
    string(TOLOWER "${CMAKE_GENERATOR_PLATFORM}" _gen_plat_lower)
else()
    set(_gen_plat_lower "")
endif()

if(_gen_plat_lower STREQUAL "arm64" OR _proc_lower MATCHES "^(arm64|aarch64|armv8)")
    set(LIBINFER_ARCH "arm64")
elseif(_gen_plat_lower STREQUAL "x64" OR _proc_lower MATCHES "^(x86_64|amd64|x64)$")
    set(LIBINFER_ARCH "x64")
else()
    message(FATAL_ERROR "Unsupported target architecture: CMAKE_SYSTEM_PROCESSOR='${CMAKE_SYSTEM_PROCESSOR}', CMAKE_GENERATOR_PLATFORM='${CMAKE_GENERATOR_PLATFORM}'")
endif()

if(WIN32)
    set(LIBINFER_OS "windows")
elseif(APPLE)
    set(LIBINFER_OS "macos")
elseif(UNIX)
    set(LIBINFER_OS "linux")
else()
    message(FATAL_ERROR "Unsupported operating system: ${CMAKE_SYSTEM_NAME}")
endif()

set(LIBINFER_ARCHIVE_NAME "libinfer-${LIBINFER_OS}-${LIBINFER_ARCH}.zip")
set(LIBINFER_ZIP_URL "https://github.com/codeboxqc/libinfer/releases/download/latest/${LIBINFER_ARCHIVE_NAME}")

# --- Download and Extract libinfer Release (cached) ---
set(LIBINFER_DIR "${CMAKE_CURRENT_BINARY_DIR}/libinfer-${LIBINFER_OS}-${LIBINFER_ARCH}" CACHE PATH "Path to extracted libinfer directory")
set(LIBINFER_ZIP_FILE "${CMAKE_CURRENT_BINARY_DIR}/${LIBINFER_ARCHIVE_NAME}")
set(LIBINFER_STAMP_FILE "${LIBINFER_DIR}/.extracted.stamp")

if(NOT EXISTS "${LIBINFER_STAMP_FILE}")
    file(MAKE_DIRECTORY "${LIBINFER_DIR}")
    if(NOT EXISTS "${LIBINFER_ZIP_FILE}")
        message(STATUS "Downloading ${LIBINFER_ZIP_URL} ...")
        file(DOWNLOAD "${LIBINFER_ZIP_URL}" "${LIBINFER_ZIP_FILE}"
            SHOW_PROGRESS
            STATUS _dl_status
        )
        list(GET _dl_status 0 _dl_code)
        if(NOT _dl_code EQUAL 0)
            file(REMOVE "${LIBINFER_ZIP_FILE}")
            list(GET _dl_status 1 _dl_msg)
            message(FATAL_ERROR "Failed to download ${LIBINFER_ZIP_URL}: ${_dl_msg}")
        endif()
    endif()
    message(STATUS "Extracting ${LIBINFER_ARCHIVE_NAME} -> ${LIBINFER_DIR} ...")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E tar xf "${LIBINFER_ZIP_FILE}"
        WORKING_DIRECTORY "${LIBINFER_DIR}"
        RESULT_VARIABLE _tar_res
    )
    if(NOT _tar_res EQUAL 0)
        message(FATAL_ERROR "Failed to extract ${LIBINFER_ZIP_FILE}")
    endif()
    file(WRITE "${LIBINFER_STAMP_FILE}" "ok\n")
endif()

# --- Dependencies ---
find_package(Threads REQUIRED)
find_package(CURL REQUIRED)

find_package(SDL3 QUIET)
if(NOT TARGET SDL3::SDL3)
    include(FetchContent)
    message(STATUS "SDL3 CMake package not found; fetching SDL3 release-3.4.18...")
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        SDL3
        GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
        GIT_TAG        release-3.4.18
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(SDL3)
endif()

# libzip: on Unix prefer pkg-config to avoid Ubuntu/Debian libzip-targets.cmake missing-zipcmp bug;
# on Windows (or if pkg-config is unavailable), use libzip CMake config (vcpkg).
if(UNIX)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LIBZIP QUIET IMPORTED_TARGET libzip)
    endif()
endif()
if(TARGET PkgConfig::LIBZIP)
    set(HOME_TRANSLATOR_ZIP_TARGET PkgConfig::LIBZIP)
else()
    find_package(libzip CONFIG REQUIRED)
    set(HOME_TRANSLATOR_ZIP_TARGET libzip::zip)
endif()

# Dear ImGui: use vcpkg / system package if available, otherwise FetchContent
find_package(imgui CONFIG QUIET)
if(TARGET imgui::imgui)
    set(HOME_TRANSLATOR_IMGUI_TARGET imgui::imgui)
else()
    include(FetchContent)
    message(STATUS "imgui CMake package not found; fetching Dear ImGui v1.93.0...")
    FetchContent_Declare(
        imgui
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG        v1.93.0
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(imgui)
    add_library(imgui_bundled STATIC
        "${imgui_SOURCE_DIR}/imgui.cpp"
        "${imgui_SOURCE_DIR}/imgui_draw.cpp"
        "${imgui_SOURCE_DIR}/imgui_tables.cpp"
        "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
        "${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp"
        "${imgui_SOURCE_DIR}/backends/imgui_impl_sdlrenderer3.cpp"
    )
    target_include_directories(imgui_bundled PUBLIC
        "${imgui_SOURCE_DIR}"
        "${imgui_SOURCE_DIR}/backends"
    )
    target_link_libraries(imgui_bundled PUBLIC SDL3::SDL3)
    set(HOME_TRANSLATOR_IMGUI_TARGET imgui_bundled)
endif()

# --- Project Sources ---
set(APP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/Home Translator")
set(APP_SOURCES
    "${APP_DIR}/Home Translator.cpp"
    "${APP_DIR}/ai_engine.cpp"
    "${APP_DIR}/app_ui.cpp"
    "${APP_DIR}/doc_parser.cpp"
    "${APP_DIR}/epub.cpp"
    "${APP_DIR}/model_downloader.cpp"
)

if(WIN32)
    list(APPEND APP_SOURCES "${APP_DIR}/Home Translator.rc")
    add_executable(HomeTranslator WIN32 ${APP_SOURCES})
else()
    add_executable(HomeTranslator ${APP_SOURCES})
endif()

set_target_properties(HomeTranslator PROPERTIES
    OUTPUT_NAME "Home Translator"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/dist"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_BINARY_DIR}/dist"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_CURRENT_BINARY_DIR}/dist-debug"
)

if(MSVC)
    target_compile_options(HomeTranslator PRIVATE /O2 /W3 /MP /utf-8)
else()
    target_compile_options(HomeTranslator PRIVATE -O3 -Wall -Wextra -pthread)
endif()

# Put LIBINFER_DIR first so the downloaded infer.h matches the downloaded libinfer binary
target_include_directories(HomeTranslator PRIVATE
    "${LIBINFER_DIR}"
    "${APP_DIR}"
)

target_link_directories(HomeTranslator PRIVATE
    "${LIBINFER_DIR}"
)

target_link_libraries(HomeTranslator PRIVATE
    Threads::Threads
    CURL::libcurl
    SDL3::SDL3
    ${HOME_TRANSLATOR_ZIP_TARGET}
    ${HOME_TRANSLATOR_IMGUI_TARGET}
)

# --- Link & Copy libinfer Runtime Libraries ---
if(WIN32)
    target_link_libraries(HomeTranslator PRIVATE "${LIBINFER_DIR}/infer.lib" ws2_32 comdlg32)

    file(GLOB LIBINFER_DLLS "${LIBINFER_DIR}/*.dll")
    foreach(_dll ${LIBINFER_DLLS})
        add_custom_command(TARGET HomeTranslator POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_dll}" "$<TARGET_FILE_DIR:HomeTranslator>"
        )
    endforeach()

    foreach(_backend_dir cuda vulkan)
        if(EXISTS "${LIBINFER_DIR}/${_backend_dir}")
            add_custom_command(TARGET HomeTranslator POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_directory "${LIBINFER_DIR}/${_backend_dir}" "$<TARGET_FILE_DIR:HomeTranslator>/${_backend_dir}"
            )
        endif()
    endforeach()
elseif(APPLE)
    target_link_libraries(HomeTranslator PRIVATE "${LIBINFER_DIR}/libinfer.dylib")
    set_target_properties(HomeTranslator PROPERTIES
        BUILD_RPATH "@executable_path"
        INSTALL_RPATH "@executable_path"
    )
    file(GLOB LIBINFER_MACOS_LIBS "${LIBINFER_DIR}/*.dylib" "${LIBINFER_DIR}/*.so*")
    if(LIBINFER_MACOS_LIBS)
        add_custom_command(TARGET HomeTranslator POST_BUILD
            COMMAND cp -a ${LIBINFER_MACOS_LIBS} "$<TARGET_FILE_DIR:HomeTranslator>/"
        )
    endif()
else()
    target_link_libraries(HomeTranslator PRIVATE "${LIBINFER_DIR}/libinfer.so" ${CMAKE_DL_LIBS})
    # Prevent static archives linked into the executable from exporting symbols
    # that collide with system shared libraries (e.g., libssl.so.3 / libcurl.so.4).
    target_link_options(HomeTranslator PRIVATE -Wl,--exclude-libs,ALL)
    set_target_properties(HomeTranslator PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
    )
    file(GLOB LIBINFER_LINUX_LIBS "${LIBINFER_DIR}/*.so*")
    if(LIBINFER_LINUX_LIBS)
        add_custom_command(TARGET HomeTranslator POST_BUILD
            COMMAND cp -a ${LIBINFER_LINUX_LIBS} "$<TARGET_FILE_DIR:HomeTranslator>/"
        )
    endif()
    foreach(_backend_dir cuda vulkan)
        if(EXISTS "${LIBINFER_DIR}/${_backend_dir}")
            add_custom_command(TARGET HomeTranslator POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_directory "${LIBINFER_DIR}/${_backend_dir}" "$<TARGET_FILE_DIR:HomeTranslator>/${_backend_dir}"
            )
        endif()
    endforeach()
endif()

# Ensure models directory exists next to the built binary
add_custom_command(TARGET HomeTranslator POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:HomeTranslator>/models"
)
