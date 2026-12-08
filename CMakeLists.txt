cmake_minimum_required(VERSION 3.16)
project(linux-image-burner VERSION 1.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Where the privileged helper is installed. Both the GUI (to locate it) and
# the polkit policy (to authorize it) must agree on this path.
set(HELPER_INSTALL_DIR "${CMAKE_INSTALL_PREFIX}/libexec/linux-image-burner"
    CACHE STRING "Directory for the privileged helper")
set(HELPER_PATH "${HELPER_INSTALL_DIR}/burner-helper")

# polkit only reads actions from a fixed set of directories. polkit 0.120 and
# newer also scan /usr/local/share, but 0.105 -- still shipping on several
# distributions -- reads only /usr/share, so that is the default even for a
# /usr/local install. Absolute, and therefore independent of the prefix;
# DESTDIR still applies, so packaging is unaffected.
set(POLKIT_ACTIONS_DIR "/usr/share/polkit-1/actions"
    CACHE STRING "Directory polkit reads action definitions from")

find_package(Qt6 6.2 REQUIRED COMPONENTS Core Widgets)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC_SEARCH_PATHS ${CMAKE_CURRENT_SOURCE_DIR}/src/ui)

include_directories(src)

# --------------------------------------------------------------------------
# Warnings and hardening, applied to both targets.
#
# The helper runs as root and both binaries parse data from files the user did
# not write, so this is not optional decoration.
# --------------------------------------------------------------------------
add_library(burner_hardening INTERFACE)
target_compile_options(burner_hardening INTERFACE
    -Wall -Wextra -Wpedantic
    -Wformat=2 -Wformat-security
    -Wcast-qual -Wnull-dereference
    -fstack-protector-strong
    -fno-common
    $<$<CONFIG:Release>:-D_FORTIFY_SOURCE=2>
)
target_link_options(burner_hardening INTERFACE
    -Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack
)

# Extra scrutiny for the privileged helper, which does its own arithmetic on
# sizes and offsets. Too noisy to be useful across Qt's headers.
add_library(burner_strict INTERFACE)
target_compile_options(burner_strict INTERFACE
    -Wconversion -Wsign-conversion -Wshadow -Wdouble-promotion
    -Wold-style-cast -Wuseless-cast
)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(ENABLE_SANITIZERS "Build with ASan/UBSan (development only)" OFF)
if(ENABLE_SANITIZERS)
    target_compile_options(burner_hardening INTERFACE
        -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(burner_hardening INTERFACE -fsanitize=address,undefined)
endif()

# --------------------------------------------------------------------------
# Privileged helper: no Qt, no shell, minimal surface.
# --------------------------------------------------------------------------
add_executable(burner-helper src/helper/burner-helper.cpp)
target_link_libraries(burner-helper PRIVATE burner_hardening burner_strict)

# --------------------------------------------------------------------------
# GUI application.
# --------------------------------------------------------------------------
set(SOURCES
    src/main.cpp
    src/ui/MainWindow.cpp
    src/ui/ProgressDialog.cpp
    src/ui/DeviceInfoDialog.cpp
    src/core/DeviceManager.cpp
    src/core/ImageHandler.cpp
    src/core/Burner.cpp
    src/core/FileSystemManager.cpp
    src/utils/Utils.cpp
    src/utils/Validation.cpp
)

set(HEADERS
    src/ui/MainWindow.h
    src/ui/ProgressDialog.h
    src/ui/DeviceInfoDialog.h
    src/core/DeviceManager.h
    src/core/ImageHandler.h
    src/core/Burner.h
    src/core/FileSystemManager.h
    src/utils/Utils.h
    src/utils/Validation.h
)

set(UI_FILES
    src/ui/MainWindow.ui
    src/ui/ProgressDialog.ui
    src/ui/DeviceInfoDialog.ui
)

add_executable(linux-image-burner ${SOURCES} ${HEADERS} ${UI_FILES})
target_link_libraries(linux-image-burner PRIVATE Qt6::Core Qt6::Widgets burner_hardening)
target_compile_definitions(linux-image-burner PRIVATE
    BURNER_HELPER_PATH="${HELPER_PATH}"
    $<$<CONFIG:Release>:QT_NO_DEBUG_OUTPUT>
)

# --------------------------------------------------------------------------
# Installation. The polkit policy is generated so that the authorized path
# can never drift from where the helper was actually installed.
# --------------------------------------------------------------------------
configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/org.linuxburner.image-burner.policy.in
    ${CMAKE_CURRENT_BINARY_DIR}/org.linuxburner.image-burner.policy
    @ONLY
)

install(TARGETS linux-image-burner RUNTIME DESTINATION bin)
install(TARGETS burner-helper RUNTIME DESTINATION ${HELPER_INSTALL_DIR}
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                    GROUP_READ GROUP_EXECUTE
                    WORLD_READ WORLD_EXECUTE)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/org.linuxburner.image-burner.policy
        DESTINATION ${POLKIT_ACTIONS_DIR})
install(FILES linux-image-burner.desktop DESTINATION share/applications)

set(CPACK_PACKAGE_NAME "linux-image-burner")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "USB/DVD image burning tool for Linux")
set(CPACK_PACKAGE_CONTACT "linux-image-burner maintainers")
set(CPACK_GENERATOR "DEB;RPM")
set(CPACK_DEBIAN_PACKAGE_DEPENDS "libqt6widgets6, policykit-1 | polkitd, util-linux, parted, dosfstools")
set(CPACK_DEBIAN_PACKAGE_SECTION "utils")
set(CPACK_RPM_PACKAGE_REQUIRES "qt6-qtbase-gui, polkit, util-linux, parted, dosfstools")
set(CPACK_RPM_PACKAGE_LICENSE "MIT")
include(CPack)
