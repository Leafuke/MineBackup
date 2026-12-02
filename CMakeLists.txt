cmake_minimum_required(VERSION 3.22)

option(MINEBACKUP_BUILD_GUI "Build the MineBackup desktop application" ON)
option(MINEBACKUP_BUILD_CLI "Build the headless minebackup-cli executable" ON)

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/MineBackupVersion.cmake)
if(CMAKE_HOST_APPLE OR CMAKE_SYSTEM_NAME MATCHES "^(Darwin|iOS|tvOS|watchOS)$")
    # These values must exist before project() enables the Apple toolchain.
    set(CMAKE_OSX_ARCHITECTURES arm64 CACHE STRING "MineBackup macOS architecture" FORCE)
    set(CMAKE_OSX_DEPLOYMENT_TARGET 15.0 CACHE STRING "MineBackup macOS deployment target" FORCE)
endif()
project(MineBackup VERSION ${MINEBACKUP_VERSION} LANGUAGES C CXX)

if(APPLE AND MINEBACKUP_BUILD_GUI)
    enable_language(OBJC)
    enable_language(OBJCXX)

    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
    set(CMAKE_OBJCXX_EXTENSIONS OFF)
endif()

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT MINEBACKUP_BUILD_GUI AND NOT MINEBACKUP_BUILD_CLI)
    message(FATAL_ERROR "At least one of MINEBACKUP_BUILD_GUI or MINEBACKUP_BUILD_CLI must be enabled.")
endif()
if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>" CACHE STRING "" FORCE)
endif()

set(MINEBACKUP_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/MineBackup)
set(MINEBACKUP_SRC_DIR ${MINEBACKUP_SOURCE_DIR}/src)
set(MINEBACKUP_THIRD_PARTY_DIR ${MINEBACKUP_SOURCE_DIR}/third_party)
set(MINEBACKUP_IMGUI_DIR ${MINEBACKUP_THIRD_PARTY_DIR}/imgui)
set(MINEBACKUP_KNOTLINK_DIR ${MINEBACKUP_THIRD_PARTY_DIR}/knotlink-sdk-cpp-2.0)
set(MINEBACKUP_SPDLOG_DIR ${MINEBACKUP_THIRD_PARTY_DIR}/spdlog)
set(MINEBACKUP_JSON_DIR ${MINEBACKUP_THIRD_PARTY_DIR}/json)
set(MINEBACKUP_STB_DIR ${MINEBACKUP_THIRD_PARTY_DIR}/stb)

if(WIN32)
    set(MINEBACKUP_WINDOWS_7ZIP "${MINEBACKUP_SOURCE_DIR}/Assets/7za.exe")
    set(MINEBACKUP_WINDOWS_7ZIP_SHA256
        "d9f8d3eaaa5324ed7dddeecf1222fd64b172263db61564569ed0909832808f6c")
    if(NOT EXISTS "${MINEBACKUP_WINDOWS_7ZIP}")
        message(FATAL_ERROR "The tracked MineBackup/Assets/7za.exe resource is missing.")
    endif()
    file(SHA256 "${MINEBACKUP_WINDOWS_7ZIP}" MINEBACKUP_WINDOWS_7ZIP_ACTUAL_SHA256)
    if(NOT MINEBACKUP_WINDOWS_7ZIP_ACTUAL_SHA256 STREQUAL MINEBACKUP_WINDOWS_7ZIP_SHA256)
        message(FATAL_ERROR
            "MineBackup/Assets/7za.exe does not match the pinned supply-chain hash.")
    endif()
endif()

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/MineBackupSources.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/MineBackupGenerateArtifacts.cmake)

set(MINEBACKUP_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
minebackup_generate_artifacts(${MINEBACKUP_GENERATED_DIR} ${MINEBACKUP_SOURCE_DIR})

find_package(Threads REQUIRED)
if(NOT WIN32)
    find_package(Iconv REQUIRED)
endif()

if(MINEBACKUP_BUILD_GUI)
    find_package(OpenGL REQUIRED)
    include(FetchContent)
    set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
    if(UNIX AND NOT APPLE)
        set(GLFW_BUILD_X11 ON CACHE BOOL "" FORCE)
        set(GLFW_BUILD_WAYLAND ON CACHE BOOL "" FORCE)
    endif()
    FetchContent_Declare(glfw
        URL https://github.com/glfw/glfw/releases/download/3.5.1/glfw-3.5.1.zip
        URL_HASH SHA256=ea79bc5feffc254c87291980c2d0bce9acebb68c4983b79f961dcd2cb8a611a0
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(glfw)
    set(MINEBACKUP_GLFW_TARGET glfw)
endif()

if(MINEBACKUP_BUILD_GUI)
    add_library(minebackup_third_party_imgui STATIC ${MINEBACKUP_IMGUI_SOURCES})
    target_include_directories(minebackup_third_party_imgui PUBLIC ${MINEBACKUP_IMGUI_DIR})
    target_link_libraries(minebackup_third_party_imgui PUBLIC ${MINEBACKUP_GLFW_TARGET})
    target_compile_definitions(minebackup_third_party_imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
endif()

add_library(minebackup_third_party_spdlog STATIC ${MINEBACKUP_SPDLOG_SOURCES})
target_include_directories(minebackup_third_party_spdlog PUBLIC ${MINEBACKUP_SPDLOG_DIR}/include)
target_link_libraries(minebackup_third_party_spdlog PUBLIC Threads::Threads)
target_compile_definitions(minebackup_third_party_spdlog PUBLIC
    SPDLOG_COMPILED_LIB
    $<$<PLATFORM_ID:Windows>:SPDLOG_WCHAR_FILENAMES>
)

if(MINEBACKUP_BUILD_GUI)
    set(MINEBACKUP_DESKTOP_SOURCES ${MINEBACKUP_APPLICATION_SOURCES} ${MINEBACKUP_UI_SOURCES})
    if(WIN32)
        list(APPEND MINEBACKUP_DESKTOP_SOURCES ${MINEBACKUP_WINDOWS_SOURCES})
    elseif(APPLE)
        list(APPEND MINEBACKUP_DESKTOP_SOURCES ${MINEBACKUP_MACOS_SOURCES})
    else()
        list(APPEND MINEBACKUP_DESKTOP_SOURCES ${MINEBACKUP_LINUX_SOURCES})
    endif()
endif()

add_library(minebackup_data_core STATIC ${MINEBACKUP_DATA_CORE_SOURCES} ${MINEBACKUP_DATA_CORE_HEADERS})
add_library(minebackup_runtime STATIC ${MINEBACKUP_RUNTIME_SOURCES} ${MINEBACKUP_RUNTIME_HEADERS})
if(MINEBACKUP_BUILD_GUI)
    add_library(minebackup_desktop STATIC ${MINEBACKUP_DESKTOP_SOURCES} ${MINEBACKUP_DESKTOP_HEADERS})
    add_executable(MineBackup ${MINEBACKUP_MAIN_SOURCES})
endif()
if(MINEBACKUP_BUILD_CLI)
    add_executable(minebackup-cli ${MINEBACKUP_CLI_SOURCES})
endif()

set(MINEBACKUP_TEST_INCLUDE_DIRS
    ${MINEBACKUP_DATA_CORE_INCLUDE_DIRS} ${MINEBACKUP_RUNTIME_INCLUDE_DIRS}
    ${MINEBACKUP_DESKTOP_INCLUDE_DIRS} ${MINEBACKUP_SRC_DIR}/cli
    ${MINEBACKUP_IMGUI_DIR} ${MINEBACKUP_STB_DIR}
)

target_include_directories(minebackup_data_core PUBLIC
    ${MINEBACKUP_DATA_CORE_INCLUDE_DIRS} ${MINEBACKUP_JSON_DIR} ${MINEBACKUP_KNOTLINK_DIR}
    ${MINEBACKUP_GENERATED_DIR})
target_include_directories(minebackup_runtime PUBLIC ${MINEBACKUP_RUNTIME_INCLUDE_DIRS})
target_link_libraries(minebackup_data_core PUBLIC Threads::Threads minebackup_third_party_spdlog)
target_link_libraries(minebackup_runtime PUBLIC minebackup_data_core)
if(APPLE)
    target_link_libraries(minebackup_data_core PUBLIC "-framework CoreServices")
endif()
if(NOT WIN32)
    target_link_libraries(minebackup_data_core PUBLIC Iconv::Iconv)
endif()
if(MINEBACKUP_BUILD_GUI)
    target_include_directories(minebackup_desktop PUBLIC ${MINEBACKUP_DESKTOP_INCLUDE_DIRS}
        PRIVATE ${MINEBACKUP_SOURCE_DIR} ${MINEBACKUP_STB_DIR})
    target_link_libraries(minebackup_desktop PUBLIC
        minebackup_runtime OpenGL::GL minebackup_third_party_imgui)
    target_link_libraries(MineBackup PRIVATE minebackup_desktop)
endif()
if(MINEBACKUP_BUILD_CLI)
    target_include_directories(minebackup-cli PRIVATE ${MINEBACKUP_SRC_DIR}/cli)
    target_link_libraries(minebackup-cli PRIVATE minebackup_runtime)
endif()

if(MSVC)
    target_compile_options(minebackup_data_core PRIVATE /utf-8 /FS)
    target_compile_options(minebackup_runtime PRIVATE /utf-8 /FS)
    target_compile_options(minebackup_third_party_spdlog PRIVATE /utf-8 /FS)
    if(MINEBACKUP_BUILD_GUI)
        target_compile_options(minebackup_desktop PRIVATE /utf-8 /FS /Zc:preprocessor)
        target_compile_options(minebackup_third_party_imgui PRIVATE /utf-8 /FS)
        target_compile_options(MineBackup PRIVATE /utf-8 /FS /Zc:preprocessor)
    endif()
    if(MINEBACKUP_BUILD_CLI)
        target_compile_options(minebackup-cli PRIVATE /utf-8 /FS)
    endif()
else()
    target_compile_options(minebackup_data_core PRIVATE -fno-strict-aliasing)
    target_compile_options(minebackup_runtime PRIVATE -fno-strict-aliasing)
    target_compile_options(minebackup_third_party_spdlog PRIVATE -fno-strict-aliasing)
    if(MINEBACKUP_BUILD_GUI)
        target_compile_options(minebackup_desktop PRIVATE -fno-strict-aliasing)
        target_compile_options(minebackup_third_party_imgui PRIVATE -fno-strict-aliasing)
    endif()
    if(MINEBACKUP_BUILD_CLI)
        target_compile_options(minebackup-cli PRIVATE -fno-strict-aliasing)
    endif()
endif()

if(APPLE
        AND CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang"
        AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 18.0)
    # Xcode 16's libc++ still gates std::jthread/std::stop_token and their
    # runtime support behind this option. PUBLIC compile and link usage
    # requirements also cover every final consumer of the static data core.
    target_compile_options(minebackup_data_core PUBLIC -fexperimental-library)
    target_link_options(minebackup_data_core PUBLIC -fexperimental-library)
endif()

if(MSVC)
    foreach(app_target MineBackup minebackup-cli)
        if(TARGET ${app_target})
            target_link_options(${app_target} PRIVATE "/MANIFESTINPUT:${MINEBACKUP_SOURCE_DIR}/Assets/MineBackup.manifest")
        endif()
    endforeach()
endif()

if(WIN32)
    target_link_libraries(minebackup_data_core PUBLIC ole32 advapi32 shell32 ws2_32)
    target_link_libraries(minebackup_runtime PUBLIC ws2_32)
    if(MINEBACKUP_BUILD_GUI)
        set_target_properties(MineBackup PROPERTIES WIN32_EXECUTABLE TRUE)
        target_sources(MineBackup PRIVATE ${MINEBACKUP_GENERATED_DIR}/MineBackup.rc)
        target_include_directories(MineBackup PRIVATE ${MINEBACKUP_GENERATED_DIR})
        target_link_libraries(minebackup_desktop PUBLIC ws2_32 winhttp dwmapi version bcrypt)
    endif()
    if(MINEBACKUP_BUILD_CLI)
        target_sources(minebackup-cli PRIVATE ${MINEBACKUP_GENERATED_DIR}/MineBackupCli.rc)
        target_include_directories(minebackup-cli PRIVATE ${MINEBACKUP_GENERATED_DIR})
    endif()
endif()

if(UNIX AND NOT APPLE)
    target_compile_definitions(minebackup_data_core PRIVATE _GNU_SOURCE)
    if(MINEBACKUP_BUILD_GUI)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(GIO2 REQUIRED gio-2.0 gio-unix-2.0)
        target_include_directories(minebackup_desktop PRIVATE ${GIO2_INCLUDE_DIRS})
        target_link_libraries(minebackup_desktop PUBLIC ${GIO2_LIBRARIES})
        target_compile_options(minebackup_desktop PRIVATE ${GIO2_CFLAGS_OTHER})
        pkg_check_modules(APPINDICATOR3 QUIET ayatana-appindicator3-0.1)
        if(APPINDICATOR3_FOUND)
            set(MINEBACKUP_USE_AYATANA_APPINDICATOR ON)
        else()
            pkg_check_modules(APPINDICATOR3 QUIET appindicator3-0.1)
        endif()
        pkg_check_modules(GTK3 QUIET gtk+-3.0)
        if(GTK3_FOUND)
            target_compile_definitions(minebackup_desktop PRIVATE MB_HAVE_GTK)
            target_include_directories(minebackup_desktop PRIVATE ${GTK3_INCLUDE_DIRS})
            target_link_libraries(minebackup_desktop PUBLIC ${GTK3_LIBRARIES})
            target_compile_options(minebackup_desktop PRIVATE ${GTK3_CFLAGS_OTHER})
        endif()
        if(APPINDICATOR3_FOUND AND GTK3_FOUND)
            target_compile_definitions(minebackup_desktop PRIVATE MB_HAVE_APPINDICATOR)
            if(MINEBACKUP_USE_AYATANA_APPINDICATOR)
                target_compile_definitions(minebackup_desktop PRIVATE MB_USE_AYATANA_APPINDICATOR)
            endif()
            target_include_directories(minebackup_desktop PRIVATE ${APPINDICATOR3_INCLUDE_DIRS})
            target_link_libraries(minebackup_desktop PUBLIC ${APPINDICATOR3_LIBRARIES})
            target_compile_options(minebackup_desktop PRIVATE ${APPINDICATOR3_CFLAGS_OTHER})
        endif()
        find_package(X11 REQUIRED)
        find_package(CURL REQUIRED)
        target_link_libraries(minebackup_desktop PUBLIC X11 CURL::libcurl)
    endif()
endif()

if(APPLE AND MINEBACKUP_BUILD_GUI)
    set(MINEBACKUP_MACOS_ICON_SOURCE
        ${MINEBACKUP_SOURCE_DIR}/Assets/icons/minebackup.png)
    set(MINEBACKUP_MACOS_ICON
        ${MINEBACKUP_GENERATED_DIR}/MineBackup.icns)
    add_custom_command(
        OUTPUT ${MINEBACKUP_MACOS_ICON}
        COMMAND /bin/bash
            ${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/generate-icon.sh
            ${MINEBACKUP_MACOS_ICON_SOURCE}
            ${MINEBACKUP_MACOS_ICON}
        DEPENDS
            ${MINEBACKUP_MACOS_ICON_SOURCE}
            ${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/generate-icon.sh
        COMMENT "Generating MineBackup.icns"
        VERBATIM)

    set_source_files_properties(
        ${MINEBACKUP_SRC_DIR}/desktop/platform/Platform_macos_tray.mm
        ${MINEBACKUP_SRC_DIR}/desktop/platform/MacDesktopBridge.mm
        ${MINEBACKUP_SRC_DIR}/infra/platform/NetworkBackend_macos.mm
        PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    set_target_properties(MineBackup PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_INFO_PLIST ${MINEBACKUP_GENERATED_DIR}/Info.plist)
    set(MINEBACKUP_MACOS_ASSET_RESOURCES
        ${MINEBACKUP_SOURCE_DIR}/Assets/fontawesome-sp.otf)
    set_source_files_properties(${MINEBACKUP_MACOS_ASSET_RESOURCES}
        PROPERTIES MACOSX_PACKAGE_LOCATION "Resources/Assets")
    set(MINEBACKUP_MACOS_EN_LOCALIZATION
        ${MINEBACKUP_SOURCE_DIR}/Assets/macos/en.lproj/InfoPlist.strings)
    set(MINEBACKUP_MACOS_ZH_LOCALIZATION
        ${MINEBACKUP_SOURCE_DIR}/Assets/macos/zh-Hans.lproj/InfoPlist.strings)
    set_source_files_properties(${MINEBACKUP_MACOS_EN_LOCALIZATION}
        PROPERTIES MACOSX_PACKAGE_LOCATION "Resources/en.lproj")
    set_source_files_properties(${MINEBACKUP_MACOS_ZH_LOCALIZATION}
        PROPERTIES MACOSX_PACKAGE_LOCATION "Resources/zh-Hans.lproj")
    set_source_files_properties(${MINEBACKUP_MACOS_ICON}
        PROPERTIES GENERATED TRUE MACOSX_PACKAGE_LOCATION "Resources")
    set(MINEBACKUP_MACOS_RESOURCES
        ${MINEBACKUP_MACOS_ASSET_RESOURCES}
        ${MINEBACKUP_MACOS_EN_LOCALIZATION}
        ${MINEBACKUP_MACOS_ZH_LOCALIZATION}
        ${MINEBACKUP_MACOS_ICON})
    target_sources(MineBackup PRIVATE ${MINEBACKUP_MACOS_RESOURCES})
    target_link_libraries(minebackup_desktop PUBLIC
        "-framework Cocoa" "-framework Carbon" "-framework IOKit" "-framework CoreVideo"
        "-framework CoreText" "-framework CoreFoundation"
        "-framework Foundation" "-framework ServiceManagement"
        "-framework UserNotifications" "-framework UniformTypeIdentifiers"
    )
endif()

if(MINEBACKUP_BUILD_GUI)
    set_target_properties(MineBackup PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/bin)
endif()
if(MINEBACKUP_BUILD_CLI)
    set_target_properties(minebackup-cli PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/bin)

    include(GNUInstallDirs)
    install(TARGETS minebackup-cli
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT cli)
    install(FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE.txt
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/minebackup-cli
        COMPONENT cli)
    install(FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/LICENSES/7zip-zstd.txt
        ${CMAKE_CURRENT_SOURCE_DIR}/LICENSES/spdlog.txt
        ${CMAKE_CURRENT_SOURCE_DIR}/LICENSES/fmt.txt
        ${CMAKE_CURRENT_SOURCE_DIR}/LICENSES/knotlink-sdk-cpp.txt
        ${CMAKE_CURRENT_SOURCE_DIR}/LICENSES/nlohmann-json.txt
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/minebackup-cli/LICENSES
        COMPONENT cli)
    install(FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/packaging/cli/server-manifest.example.json
        DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/minebackup-cli/examples
        RENAME server-manifest.json
        COMPONENT cli)
    install(FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/packaging/cli/windows/MineBackup-Job.xml
        ${CMAKE_CURRENT_SOURCE_DIR}/packaging/cli/windows/MineBackup-Serve.xml
        DESTINATION ${CMAKE_INSTALL_DATADIR}/minebackup-cli/scheduling/windows
        COMPONENT cli)
    if(UNIX AND NOT APPLE)
        install(FILES
            ${CMAKE_CURRENT_SOURCE_DIR}/packaging/cli/systemd/minebackup-backup@.service
            ${CMAKE_CURRENT_SOURCE_DIR}/packaging/cli/systemd/minebackup-backup@.timer
            ${CMAKE_CURRENT_SOURCE_DIR}/packaging/cli/systemd/minebackup-serve@.service
            DESTINATION lib/systemd/system
            COMPONENT cli)
        install(FILES
            ${CMAKE_CURRENT_SOURCE_DIR}/packaging/cli/systemd/example.env
            DESTINATION ${CMAKE_INSTALL_DATADIR}/doc/minebackup-cli/examples
            RENAME systemd.env
            COMPONENT cli)
    endif()
endif()

include(CTest)
if(BUILD_TESTING)
    if(WIN32)
        find_program(MINEBACKUP_TEST_PWSH NAMES pwsh)
        if(MINEBACKUP_TEST_PWSH)
            add_test(NAME minebackup.windows.failure_propagation
                COMMAND ${MINEBACKUP_TEST_PWSH} -NoProfile -File
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/WindowsFailurePropagation.ps1)
            set_tests_properties(minebackup.windows.failure_propagation PROPERTIES TIMEOUT 30)
        endif()
    endif()
    add_executable(minebackup_i18n_tests tests/I18nTest.cpp ${MINEBACKUP_SRC_DIR}/desktop/adapters/i18n.cpp)
    target_link_libraries(minebackup_i18n_tests PRIVATE minebackup_runtime)
    if(MSVC)
        target_compile_options(minebackup_i18n_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.i18n COMMAND minebackup_i18n_tests)

    if(MINEBACKUP_BUILD_GUI)
    add_executable(minebackup_knotlink_server_manager_tests
        tests/KnotLinkServerManagerTest.cpp)
    target_link_libraries(minebackup_knotlink_server_manager_tests PRIVATE
        minebackup_desktop)
    if(MSVC)
        target_compile_options(minebackup_knotlink_server_manager_tests PRIVATE
            /utf-8 /FS)
    endif()
    add_test(NAME minebackup.knotlink_server_manager
        COMMAND minebackup_knotlink_server_manager_tests)

    add_executable(minebackup_knotlink_command_tests tests/KnotLinkCommandTest.cpp)
    target_link_libraries(minebackup_knotlink_command_tests PRIVATE minebackup_desktop)
    if(MSVC)
        target_compile_options(minebackup_knotlink_command_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.knotlink_commands COMMAND minebackup_knotlink_command_tests)
    endif()

    add_executable(minebackup_interop_v3_tests tests/MinecraftInteropV3Test.cpp)
    target_link_libraries(minebackup_interop_v3_tests PRIVATE minebackup_runtime)
    if(MSVC)
        target_compile_options(minebackup_interop_v3_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.minecraft_interop_v3 COMMAND minebackup_interop_v3_tests)

    add_executable(minebackup_knotlink_protocol_tests tests/KnotLinkProtocolTest.cpp)
    target_link_libraries(minebackup_knotlink_protocol_tests PRIVATE minebackup_runtime)
    if(MSVC)
        target_compile_options(minebackup_knotlink_protocol_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.knotlink_protocol COMMAND minebackup_knotlink_protocol_tests
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/minecraft-interop-v3/wire.json")

    add_executable(minebackup_knotlink_sdk_tests tests/KnotLinkSdkTest.cpp)
    target_include_directories(minebackup_knotlink_sdk_tests PRIVATE
        ${MINEBACKUP_THIRD_PARTY_DIR}/knotlink-sdk-cpp-2.0)
    target_link_libraries(minebackup_knotlink_sdk_tests PRIVATE Threads::Threads)
    if(WIN32)
        target_link_libraries(minebackup_knotlink_sdk_tests PRIVATE ws2_32)
    endif()
    if(MSVC)
        target_compile_options(minebackup_knotlink_sdk_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.knotlink_sdk COMMAND minebackup_knotlink_sdk_tests)

    add_executable(minebackup_player_preservation_tests tests/PlayerDataPreservationTests.cpp)
    target_include_directories(minebackup_player_preservation_tests PRIVATE ${MINEBACKUP_TEST_INCLUDE_DIRS})
    target_link_libraries(minebackup_player_preservation_tests PRIVATE minebackup_data_core)
    target_compile_options(minebackup_player_preservation_tests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    add_test(NAME minebackup.player_preservation COMMAND minebackup_player_preservation_tests)
    if(WIN32)
        # Exercise the same hash-verified tool as the shipped application. A
        # WindowsApps execution alias on PATH is not an archive executable.
        set(MINEBACKUP_TEST_7ZZ "${MINEBACKUP_WINDOWS_7ZIP}")
    else()
        find_program(MINEBACKUP_TEST_7ZZ NAMES 7zz 7z)
    endif()
    if(MINEBACKUP_TEST_7ZZ)
        add_test(NAME minebackup.player_preservation_real_gzip
            COMMAND minebackup_player_preservation_tests ${MINEBACKUP_TEST_7ZZ})
    endif()

    add_executable(minebackup_restore_fixture_driver tests/CrossPlatformRestoreDriver.cpp)
    target_link_libraries(minebackup_restore_fixture_driver PRIVATE minebackup_runtime)
    target_include_directories(minebackup_restore_fixture_driver PRIVATE ${MINEBACKUP_TEST_INCLUDE_DIRS})
    target_compile_options(minebackup_restore_fixture_driver PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    if(MINEBACKUP_BUILD_CLI AND MINEBACKUP_TEST_7ZZ)
        add_test(NAME minebackup.product_restore COMMAND ${CMAKE_COMMAND}
            -DDRIVER=$<TARGET_FILE:minebackup_restore_fixture_driver> -DCLI=$<TARGET_FILE:minebackup-cli>
            -DTOOL=${MINEBACKUP_TEST_7ZZ} -DROOT=${CMAKE_CURRENT_BINARY_DIR}/test-work
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/RunProductRestore.cmake)
        set_tests_properties(minebackup.product_restore PROPERTIES TIMEOUT 240)
    endif()
    add_executable(minebackup_phase_three_core_tests tests/PhaseThreeCoreTests.cpp)
    target_link_libraries(minebackup_phase_three_core_tests PRIVATE minebackup_runtime)
    target_compile_options(minebackup_phase_three_core_tests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    add_test(NAME minebackup.phase_three.core COMMAND minebackup_phase_three_core_tests)
    if(MINEBACKUP_BUILD_GUI)
        add_executable(minebackup_desktop_features_tests tests/DesktopFeaturesTests.cpp)
        target_link_libraries(minebackup_desktop_features_tests PRIVATE minebackup_desktop)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_include_directories(minebackup_desktop_features_tests PRIVATE ${GIO2_INCLUDE_DIRS})
        endif()
        target_compile_options(minebackup_desktop_features_tests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
        add_test(NAME minebackup.phase_three.desktop COMMAND minebackup_desktop_features_tests)
    endif()

    add_executable(minebackup_runtime_archive_tests tests/RuntimeArchiveIntegrationTest.cpp)
    target_include_directories(minebackup_runtime_archive_tests PRIVATE ${MINEBACKUP_TEST_INCLUDE_DIRS})
    target_link_libraries(minebackup_runtime_archive_tests PRIVATE minebackup_runtime)
    target_compile_options(minebackup_runtime_archive_tests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
    if(MINEBACKUP_TEST_7ZZ)
        add_test(NAME minebackup.runtime.archive_integration
            COMMAND minebackup_runtime_archive_tests ${MINEBACKUP_TEST_7ZZ} ${CMAKE_CURRENT_BINARY_DIR}/test-work)
        add_test(NAME minebackup.interop_v3_archive
            COMMAND minebackup_runtime_archive_tests ${MINEBACKUP_TEST_7ZZ} ${CMAKE_CURRENT_BINARY_DIR}/test-work --interop-only)
        set_tests_properties(minebackup.runtime.archive_integration PROPERTIES TIMEOUT 180)
        if(MINEBACKUP_BUILD_CLI)
            find_package(Python3 COMPONENTS Interpreter QUIET)
            if(Python3_Interpreter_FOUND)
                add_executable(minebackup_retention_crash_driver tests/RetentionCrashDriver.cpp)
                target_link_libraries(minebackup_retention_crash_driver PRIVATE minebackup_runtime)
                target_compile_options(minebackup_retention_crash_driver PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
                add_test(NAME minebackup.retention.workflows COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/tests/retention_workflows.py $<TARGET_FILE:minebackup-cli>
                    ${MINEBACKUP_TEST_7ZZ} $<TARGET_FILE:minebackup_retention_crash_driver>)
                set_tests_properties(minebackup.retention.workflows PROPERTIES TIMEOUT 300)
                find_program(MINEBACKUP_TEST_RCLONE NAMES rclone)
                if(MINEBACKUP_TEST_RCLONE)
                    add_test(NAME minebackup.retention.rclone COMMAND ${Python3_EXECUTABLE}
                        ${CMAKE_CURRENT_SOURCE_DIR}/tests/retention_workflows.py $<TARGET_FILE:minebackup-cli>
                        ${MINEBACKUP_TEST_7ZZ} $<TARGET_FILE:minebackup_retention_crash_driver> ${MINEBACKUP_TEST_RCLONE})
                    set_tests_properties(minebackup.retention.rclone PROPERTIES TIMEOUT 180)
                endif()
            endif()
        endif()
    endif()

    add_executable(minebackup_data_tests
        tests/TestMain.cpp
		${MINEBACKUP_SRC_DIR}/desktop/app/LaunchOptions.cpp
		${MINEBACKUP_SRC_DIR}/desktop/adapters/DesktopServices.cpp
		${MINEBACKUP_SRC_DIR}/cli/CliJobResult.cpp
		${MINEBACKUP_SRC_DIR}/cli/CliRenderer.cpp
		${MINEBACKUP_SRC_DIR}/cli/CliSignalHandler.cpp
        tests/BackupPipelineTest.cpp
        tests/BackupServiceTests.cpp
        tests/CloudSyncTests.cpp
        tests/HistoryRepositoryTests.cpp
		tests/JobTests.cpp
        tests/LegacyIniConfigCodecTests.cpp
		tests/OperationResultTests.cpp
        tests/PathIdentityTests.cpp
        tests/StorageTests.cpp
        tests/ProcessToolTests.cpp
        tests/ProcessLifecycleTests.cpp
        tests/ProfileConfigCatalogTests.cpp
		tests/ProfileManifestTests.cpp
		tests/RestoreServiceTests.cpp
        tests/RuntimeInfrastructureTests.cpp)
    target_link_libraries(minebackup_data_tests PRIVATE minebackup_runtime)
	target_include_directories(minebackup_data_tests PRIVATE
		${MINEBACKUP_SRC_DIR}/cli)
    if(MSVC)
        target_compile_options(minebackup_data_tests PRIVATE /utf-8 /FS)
    endif()
    if(WIN32)
        target_link_libraries(minebackup_data_tests PRIVATE shell32)
    endif()
    add_test(NAME minebackup.data_core COMMAND minebackup_data_tests)
    if(NOT WIN32)
        target_compile_definitions(minebackup_data_core PRIVATE MINEBACKUP_PROCESS_TEST_HOOKS)
        target_compile_definitions(minebackup_data_tests PRIVATE MINEBACKUP_PROCESS_TEST_HOOKS)
        add_test(NAME minebackup.process_lifecycle COMMAND minebackup_data_tests --process-lifecycle-tests)
        set_tests_properties(minebackup.process_lifecycle PROPERTIES TIMEOUT 90)
    endif()

    add_executable(minebackup_known_user_folders_tests
        tests/KnownUserFoldersTests.cpp)
    target_link_libraries(minebackup_known_user_folders_tests PRIVATE
        minebackup_data_core)
    if(MSVC)
        target_compile_options(minebackup_known_user_folders_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.known_user_folders
        COMMAND minebackup_known_user_folders_tests)

    add_executable(minebackup_minecraft_inspector_tests
        tests/MinecraftInstanceInspectorTests.cpp)
    target_link_libraries(minebackup_minecraft_inspector_tests PRIVATE
        minebackup_runtime)
    if(MSVC)
        target_compile_options(minebackup_minecraft_inspector_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.minecraft_inspector
        COMMAND minebackup_minecraft_inspector_tests)

    add_executable(minebackup_known_minecraft_location_tests
        tests/KnownMinecraftLocationProviderTests.cpp)
    target_link_libraries(minebackup_known_minecraft_location_tests PRIVATE
        minebackup_runtime)
    if(MSVC)
        target_compile_options(minebackup_known_minecraft_location_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.known_minecraft_locations
        COMMAND minebackup_known_minecraft_location_tests)

    add_executable(minebackup_process_inspection_tests
        tests/ProcessInspectionServiceTests.cpp)
    target_link_libraries(minebackup_process_inspection_tests PRIVATE
        minebackup_data_core)
    if(MSVC)
        target_compile_options(minebackup_process_inspection_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.process_inspection
        COMMAND minebackup_process_inspection_tests)

    add_executable(minebackup_pcl2_discovery_tests
        tests/Pcl2ProcessDiscoveryProviderTests.cpp)
    target_link_libraries(minebackup_pcl2_discovery_tests PRIVATE
        minebackup_runtime)
    if(MSVC)
        target_compile_options(minebackup_pcl2_discovery_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.pcl2_discovery
        COMMAND minebackup_pcl2_discovery_tests)

    add_executable(minebackup_launcher_discovery_tests
        tests/LauncherDiscoveryProviderTests.cpp)
    target_link_libraries(minebackup_launcher_discovery_tests PRIVATE
        minebackup_runtime)
    if(MSVC)
        target_compile_options(minebackup_launcher_discovery_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.launcher_discovery
        COMMAND minebackup_launcher_discovery_tests)

    add_executable(minebackup_minecraft_discovery_service_tests
        tests/MinecraftInstanceDiscoveryServiceTests.cpp)
    target_link_libraries(minebackup_minecraft_discovery_service_tests PRIVATE
        minebackup_runtime)
    if(MSVC)
        target_compile_options(minebackup_minecraft_discovery_service_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.minecraft_discovery_service
        COMMAND minebackup_minecraft_discovery_service_tests)

    add_executable(minebackup_batch_readiness_tests
        tests/BatchReadinessServiceTests.cpp)
    target_link_libraries(minebackup_batch_readiness_tests PRIVATE
        minebackup_runtime)
    if(MSVC)
        target_compile_options(minebackup_batch_readiness_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.batch_readiness
        COMMAND minebackup_batch_readiness_tests)

    add_executable(minebackup_wizard_session_tests
        tests/WizardSessionTests.cpp)
    target_link_libraries(minebackup_wizard_session_tests PRIVATE
        minebackup_runtime)
    if(MSVC)
        target_compile_options(minebackup_wizard_session_tests PRIVATE /utf-8 /FS)
    endif()
    add_test(NAME minebackup.wizard_session
        COMMAND minebackup_wizard_session_tests)

    if(MINEBACKUP_BUILD_GUI)
        add_executable(minebackup_config_batch_tests
            tests/ConfigBatchCreationServiceTests.cpp)
        target_link_libraries(minebackup_config_batch_tests PRIVATE
            minebackup_desktop)
        if(MSVC)
            target_compile_options(minebackup_config_batch_tests PRIVATE /utf-8 /FS)
        endif()
        add_test(NAME minebackup.config_batch
            COMMAND minebackup_config_batch_tests)

        add_executable(minebackup_onboarding_flow_tests
            tests/OnboardingFlowTests.cpp)
        target_link_libraries(minebackup_onboarding_flow_tests PRIVATE
            minebackup_desktop)
        if(MSVC)
            target_compile_options(minebackup_onboarding_flow_tests PRIVATE /utf-8 /FS)
        endif()
        add_test(NAME minebackup.onboarding_flow
            COMMAND minebackup_onboarding_flow_tests)
    endif()

    if(MINEBACKUP_BUILD_GUI)
        add_executable(minebackup_ui_model_tests tests/UiModelTests.cpp)
        add_executable(minebackup_desktop_lifecycle_tests tests/DesktopLifecycleTests.cpp)
        target_link_libraries(minebackup_desktop_lifecycle_tests PRIVATE minebackup_desktop)
        target_compile_options(minebackup_desktop_lifecycle_tests PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
        add_test(NAME minebackup.desktop_lifecycle COMMAND minebackup_desktop_lifecycle_tests)
        set_tests_properties(minebackup.desktop_lifecycle PROPERTIES TIMEOUT 45)
        if(APPLE)
            add_executable(minebackup_mac_desktop_tests tests/MacDesktopBridgeTests.cpp)
            target_link_libraries(minebackup_mac_desktop_tests PRIVATE minebackup_desktop)
            add_test(NAME minebackup.mac_desktop_bridge COMMAND minebackup_mac_desktop_tests)
            set_tests_properties(minebackup.mac_desktop_bridge PROPERTIES TIMEOUT 30)
        endif()
        if(UNIX AND NOT APPLE)
            add_executable(minebackup_desktop_portal_tests tests/LinuxDesktopPortalTests.cpp
                ${MINEBACKUP_SRC_DIR}/desktop/platform/LinuxDesktopPortal.cpp
                ${MINEBACKUP_SRC_DIR}/desktop/adapters/DesktopServices.cpp)
            target_include_directories(minebackup_desktop_portal_tests PRIVATE
                ${MINEBACKUP_DESKTOP_INCLUDE_DIRS} ${GIO2_INCLUDE_DIRS})
            target_link_libraries(minebackup_desktop_portal_tests PRIVATE minebackup_data_core ${GIO2_LIBRARIES})
            add_test(NAME minebackup.desktop_portal COMMAND minebackup_desktop_portal_tests)
            set_tests_properties(minebackup.desktop_portal PROPERTIES TIMEOUT 45 ENVIRONMENT "DISPLAY=;WAYLAND_DISPLAY=")
        endif()
        target_link_libraries(minebackup_ui_model_tests PRIVATE minebackup_desktop)
        if(MSVC)
            target_compile_options(minebackup_ui_model_tests PRIVATE /utf-8 /FS)
        endif()
        add_test(NAME minebackup.ui_models COMMAND minebackup_ui_model_tests)
        find_program(MINEBACKUP_TEST_RCLONE NAMES rclone)
        if(MINEBACKUP_TEST_RCLONE)
            add_test(NAME minebackup.cloud_data_formats
                COMMAND minebackup_ui_model_tests "${MINEBACKUP_TEST_RCLONE}")
            set_tests_properties(minebackup.cloud_data_formats PROPERTIES TIMEOUT 60)
        endif()

        add_executable(minebackup_font_mapping_tests tests/FontMappingTest.cpp)
        target_link_libraries(minebackup_font_mapping_tests PRIVATE
            minebackup_data_core minebackup_third_party_imgui)
        target_compile_definitions(minebackup_font_mapping_tests PRIVATE
            MINEBACKUP_TEST_FONT_PATH="${MINEBACKUP_SOURCE_DIR}/Assets/fontawesome-sp.otf")
        if(MSVC)
            target_compile_options(minebackup_font_mapping_tests PRIVATE /utf-8 /FS)
        endif()
        add_test(NAME minebackup.font_mapping COMMAND minebackup_font_mapping_tests)

		add_test(NAME minebackup.desktop.special_cli_only
			COMMAND ${CMAKE_COMMAND}
				-DGUI=$<TARGET_FILE:MineBackup>
				-P ${CMAKE_CURRENT_SOURCE_DIR}/tests/RunDeprecatedDesktopLaunchTest.cmake)
    endif()

    if(MINEBACKUP_BUILD_GUI)
        add_executable(minebackup_appearance_config_tests
            tests/AppearanceConfigTest.cpp)
        target_link_libraries(minebackup_appearance_config_tests PRIVATE
            minebackup_desktop)
        if(MSVC)
            target_compile_options(minebackup_appearance_config_tests PRIVATE /utf-8 /FS)
        endif()
        add_test(NAME minebackup.appearance_config
            COMMAND minebackup_appearance_config_tests)
        set_tests_properties(minebackup.appearance_config PROPERTIES TIMEOUT 30)
    endif()

    if(MINEBACKUP_BUILD_CLI)
        add_test(NAME minebackup.cli.help COMMAND minebackup-cli --help)
        add_test(NAME minebackup.cli.version COMMAND minebackup-cli --version)
        add_test(NAME minebackup.cli.read_only
            COMMAND ${CMAKE_COMMAND}
                -DCLI=$<TARGET_FILE:minebackup-cli>
                -DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/test-work
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/RunCliReadOnlyTest.cmake)
        add_test(NAME minebackup.cli.profile
            COMMAND ${CMAKE_COMMAND}
                -DCLI=$<TARGET_FILE:minebackup-cli>
                -DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/test-work
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/RunCliProfileTest.cmake)
        set(MINEBACKUP_CLI_ARCHIVE_TEST_AVAILABLE ${WIN32})
        if(NOT WIN32)
            find_program(MINEBACKUP_CLI_TEST_7ZIP NAMES 7zz 7z)
            if(MINEBACKUP_CLI_TEST_7ZIP)
                set(MINEBACKUP_CLI_ARCHIVE_TEST_AVAILABLE TRUE)
            endif()
        endif()
        if(MINEBACKUP_CLI_ARCHIVE_TEST_AVAILABLE)
            add_test(NAME minebackup.cli.execution
                COMMAND ${CMAKE_COMMAND}
                    -DCLI=$<TARGET_FILE:minebackup-cli>
                    -DTEST_ROOT=${CMAKE_CURRENT_BINARY_DIR}/test-work
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/RunCliExecutionTest.cmake)
            find_package(Python3 COMPONENTS Interpreter QUIET)
            if(Python3_Interpreter_FOUND)
                add_test(NAME minebackup.cli.process_contract
                    COMMAND ${Python3_EXECUTABLE}
                        ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_process_contract.py
                        --cli $<TARGET_FILE:minebackup-cli>
                        --signal-host $<TARGET_FILE:minebackup_data_tests>
                        --work-root ${CMAKE_CURRENT_BINARY_DIR}/test-work/cli-process-contract)
                set_tests_properties(minebackup.cli.process_contract PROPERTIES TIMEOUT 90)
                add_test(NAME minebackup.cli.serve_contract
                    COMMAND ${Python3_EXECUTABLE}
                        ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_serve_contract.py
                        --cli $<TARGET_FILE:minebackup-cli>
                        --work-root ${CMAKE_CURRENT_BINARY_DIR}/test-work/cli-serve-contract)
                set_tests_properties(minebackup.cli.serve_contract PROPERTIES TIMEOUT 45)
                add_test(NAME minebackup.cli.restore_safety
                    COMMAND ${Python3_EXECUTABLE}
                        ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_restore_safety.py
                        --cli $<TARGET_FILE:minebackup-cli>
                        --work-root ${CMAKE_CURRENT_BINARY_DIR}/test-work)
                set_tests_properties(minebackup.cli.restore_safety PROPERTIES TIMEOUT 120)
            else()
                message(STATUS "Python 3 not found; skipping CLI process contract test")
            endif()
        else()
            message(STATUS "7zz/7z not found; skipping real CLI archive and process tests")
        endif()
    endif()

    if(NOT WIN32)
        add_executable(minebackup_console_input_tests tests/ConsoleInputTest.cpp)
        target_include_directories(minebackup_console_input_tests PRIVATE
            ${MINEBACKUP_TEST_INCLUDE_DIRS})
        if(NOT APPLE)
            target_link_libraries(minebackup_console_input_tests PRIVATE Iconv::Iconv)
        endif()
        add_test(NAME minebackup.console_input COMMAND minebackup_console_input_tests)
    endif()
endif()

add_custom_target(check_msbuild_source_parity
    COMMAND ${CMAKE_COMMAND} -DMINEBACKUP_REPOSITORY_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckSourceParity.cmake
    VERBATIM
)

add_custom_target(check_runtime_boundaries
    COMMAND ${CMAKE_COMMAND} -DMINEBACKUP_REPOSITORY_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/CheckRuntimeBoundaries.cmake
    VERBATIM
)

# Test-only desktop adapters do not widen production include visibility.
if(BUILD_TESTING)
    get_property(minebackup_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(test_target IN LISTS minebackup_targets)
        if(test_target MATCHES "^minebackup_.*_tests$")
            target_include_directories(${test_target} PRIVATE ${MINEBACKUP_TEST_INCLUDE_DIRS})
        endif()
    endforeach()
endif()

# Force every lower-layer object into a standalone executable: runtime cannot
# accidentally supply unresolved symbols through the normal application link.
file(WRITE "${MINEBACKUP_GENERATED_DIR}/data_core_link_check.cpp" "int main() { return 0; }\n")
add_executable(minebackup_data_core_link_check "${MINEBACKUP_GENERATED_DIR}/data_core_link_check.cpp")
target_link_libraries(minebackup_data_core_link_check PRIVATE minebackup_data_core)
if(MSVC)
    target_link_options(minebackup_data_core_link_check PRIVATE "/WHOLEARCHIVE:$<TARGET_FILE:minebackup_data_core>")
elseif(APPLE)
    target_link_options(minebackup_data_core_link_check PRIVATE "LINKER:-force_load,$<TARGET_FILE:minebackup_data_core>")
else()
    target_link_libraries(minebackup_data_core_link_check PRIVATE
        "-Wl,--whole-archive" minebackup_data_core "-Wl,--no-whole-archive")
endif()
