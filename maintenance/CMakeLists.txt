# fenriz-maintenance standalone. Shares fenriz-desktop's config, theme and log by compiling its sources, as bar does.
cmake_minimum_required(VERSION 3.19)
project(fenriz-maintenance VERSION 0.2.1 LANGUAGES CXX C)

include(${CMAKE_CURRENT_SOURCE_DIR}/../cmake/FenrizVersion.cmake)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(DESKTOP_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../desktop/src)

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(GTK4      REQUIRED IMPORTED_TARGET gtk4)
pkg_check_modules(GIO_UNIX  REQUIRED IMPORTED_TARGET gio-unix-2.0)
pkg_check_modules(JSON_GLIB REQUIRED IMPORTED_TARGET json-glib-1.0)
pkg_check_modules(SOUP      REQUIRED IMPORTED_TARGET libsoup-3.0)
pkg_check_modules(ALPM      REQUIRED IMPORTED_TARGET libalpm)
pkg_check_modules(FLATPAK   REQUIRED IMPORTED_TARGET flatpak)
pkg_check_modules(FWUPD     REQUIRED IMPORTED_TARGET fwupd)

# Everything but main(), so each test links the real thing.
add_library(maintenance STATIC
    src/status.cpp
    src/http.cpp
    src/pacman.cpp
    src/arch.cpp
    src/aur.cpp
    src/flatpak.cpp
    src/firmware.cpp
    src/news.cpp
    src/system.cpp
    src/check.cpp
    src/lock.cpp
    src/desktop.cpp
    src/apply.cpp
    src/upgrade.cpp
    src/process.cpp
    src/srcinfo.cpp
    src/aur_build.cpp
    src/root.cpp
    src/background.cpp
)
target_include_directories(maintenance PUBLIC src)
target_link_libraries(maintenance PUBLIC PkgConfig::GIO_UNIX PkgConfig::JSON_GLIB PkgConfig::SOUP PkgConfig::ALPM
                      PkgConfig::FLATPAK PkgConfig::FWUPD Threads::Threads)

include(${CMAKE_CURRENT_SOURCE_DIR}/../desktop/icons/icons.cmake)

set(WINDOW_SRC
    ${FENRIZ_ICONS_SRC}
    src/window.cpp
    ${DESKTOP_SRC}/config.cpp
    ${DESKTOP_SRC}/theme.cpp
    ${DESKTOP_SRC}/log.cpp
    ${DESKTOP_SRC}/spawn.cpp
)

add_executable(fenriz-maintenance src/main.cpp ${WINDOW_SRC})
target_include_directories(fenriz-maintenance PRIVATE ${DESKTOP_SRC} ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(fenriz-maintenance PRIVATE maintenance PkgConfig::GTK4)

# dev tool: the window with made-up data
add_executable(maintenance_preview tools/preview.cpp ${WINDOW_SRC})
target_include_directories(maintenance_preview PRIVATE ${DESKTOP_SRC})
target_link_libraries(maintenance_preview PRIVATE maintenance PkgConfig::GTK4)

include(GNUInstallDirs)
install(TARGETS fenriz-maintenance RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
# polkit matches on the absolute path of the program
configure_file(data/dev.fenriz.maintenance.policy.in dev.fenriz.maintenance.policy @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/dev.fenriz.maintenance.policy
        DESTINATION ${CMAKE_INSTALL_DATADIR}/polkit-1/actions)

configure_file(data/fenriz-maintenance.service.in fenriz-maintenance.service @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/fenriz-maintenance.service data/fenriz-maintenance.timer
              data/fenriz-maintenance.path
        DESTINATION lib/systemd/user)
# lets a notification open the window
configure_file(data/dev.fenriz.Maintenance.service.in dev.fenriz.Maintenance.service @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/dev.fenriz.Maintenance.service
        DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/services)
configure_file(data/dev.fenriz.Maintenance.desktop.in dev.fenriz.Maintenance.desktop @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/dev.fenriz.Maintenance.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES data/dev.fenriz.Maintenance.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)

set(CPACK_SET_DESTDIR ON)
set(CPACK_PACKAGE_NAME "fenriz-maintenance")
set(CPACK_PACKAGE_VENDOR "zackb")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "System updates and maintenance for Arch Linux")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
# drop the -Linux suffix so the name matches the release tag
set(CPACK_PACKAGE_FILE_NAME "${CPACK_PACKAGE_NAME}-${CPACK_PACKAGE_VERSION}")
set(CPACK_GENERATOR "TGZ") # libalpm makes it Arch only
include(CPack)

enable_testing()
foreach(name status parsers apply)
    add_executable(maintenance_${name}_test src/test_${name}.cpp)
    target_link_libraries(maintenance_${name}_test PRIVATE maintenance)
    target_compile_options(maintenance_${name}_test PRIVATE -UNDEBUG)
    add_test(NAME ${name} COMMAND maintenance_${name}_test)
endforeach()

# Real transactions, in a throwaway root inside a user namespace.
add_executable(maintenance_upgrade_driver tools/upgrade_driver.cpp)
target_link_libraries(maintenance_upgrade_driver PRIVATE maintenance)
foreach(name upgrade aur)
    add_test(NAME ${name}
             COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/src/test_${name}.py $<TARGET_FILE:maintenance_upgrade_driver>)
    set_tests_properties(${name} PROPERTIES SKIP_RETURN_CODE 77)
endforeach()
