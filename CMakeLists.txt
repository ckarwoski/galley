cmake_minimum_required(VERSION 3.21)
# The day of the release, in UTC, as https://date-ver.com/ has it; a second one
# that day is 20261228.1. CHANGELOG.md and pkgbuild/PKGBUILD say the same.
project(galley VERSION 20261228 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Qt6 REQUIRED COMPONENTS Core Gui Network Qml Quick QuickControls2 DBus Test)
find_package(PkgConfig REQUIRED)
pkg_check_modules(PCRE2 REQUIRED IMPORTED_TARGET libpcre2-8)
pkg_check_modules(ONIG REQUIRED IMPORTED_TARGET oniguruma)

# Everything but main.cpp, shared by the app and the tests, so each source
# compiles once and a new file in src/ needs no line here.
file(GLOB galley_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(REMOVE_ITEM galley_sources ${CMAKE_SOURCE_DIR}/src/main.cpp)
add_library(galley_core STATIC ${galley_sources})
target_include_directories(galley_core PUBLIC src)
target_link_libraries(galley_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::Network Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::DBus PkgConfig::PCRE2 PkgConfig::ONIG)
target_compile_options(galley_core PUBLIC -Wall -Wextra)

add_executable(galley src/main.cpp src/resources.qrc)
target_link_libraries(galley PRIVATE galley_core)
target_compile_definitions(galley PRIVATE GALLEY_VERSION="${PROJECT_VERSION}")

# The tests load the real Main.qml, so they carry the resources too.
enable_testing()
add_executable(galley_tests tests/galley_tests.cpp src/resources.qrc)
target_link_libraries(galley_tests PRIVATE galley_core Qt6::Test)
target_compile_definitions(galley_tests PRIVATE GALLEY_VERSION="${PROJECT_VERSION}")
add_test(NAME galley_tests COMMAND galley_tests)
set_tests_properties(galley_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# `cmake --install build --prefix ~/.local` puts the app in the launcher
# before it is packaged; a package installs the same files under /usr.
include(GNUInstallDirs)
install(TARGETS galley RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES share/galley.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES share/galley.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/galley)
install(FILES src/grammars/LICENSES DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/galley RENAME GRAMMARS)
