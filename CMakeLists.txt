# Plugins de Kintsugi que no son parte del lenguaje: terminal, pick, process, watch, dbus, http, picture, sqlite y learn.
# Cada carpeta es un plugin suelto; se compilan con el SDK de Kintsugi
# (docs/vm/SDK.md): -DKintsugi_DIR=carpeta de compilación de Kintsugi, o el instalado.
cmake_minimum_required(VERSION 3.14)
project(KintsugiPlugins C)
set(CMAKE_C_STANDARD 11)
enable_testing()
include(cmake/Flags.cmake)

find_package(Kintsugi CONFIG REQUIRED)
if(NOT "${Kintsugi_SANITIZER}" STREQUAL "${KINTSUGI_SANITIZER}")
    message(FATAL_ERROR "El Kintsugi de ${Kintsugi_DIR} lleva el sanitizer '${Kintsugi_SANITIZER}' y esto '${KINTSUGI_SANITIZER}'")
endif()
find_package(PkgConfig QUIET)

add_compile_options(-Wall -Wextra)
include_directories(common)

# plugin_test(NOMBRE segundos orden...): una prueba con los plugins recién
# compilados, sin instalarlos.
function(plugin_test name timeout)
    add_test(NAME ${name} COMMAND ${ARGN})
    set_tests_properties(${name} PROPERTIES TIMEOUT ${timeout}
        ENVIRONMENT "KINTSUGI_PLUGIN_PATH=${CMAKE_BINARY_DIR}/plugins;ASAN_OPTIONS=detect_leaks=0"
        FAIL_REGULAR_EXPRESSION "(Address|Leak|Thread|Memory|UndefinedBehavior)Sanitizer")
endfunction()

add_subdirectory(terminal)
add_subdirectory(pick)
add_subdirectory(process)
add_subdirectory(watch)
if(PkgConfig_FOUND)
    pkg_check_modules(DBUS QUIET IMPORTED_TARGET dbus-1)
    pkg_check_modules(CURL QUIET IMPORTED_TARGET libcurl>=7.85)
    pkg_check_modules(SQLITE QUIET IMPORTED_TARGET sqlite3>=3.37)
    pkg_check_modules(PICTURE QUIET IMPORTED_TARGET libjpeg libpng libwebp)
endif()
if(DBUS_FOUND)
    add_subdirectory(dbus)
else()
    message(STATUS "Sin libdbus: el plugin dbus no se compila")
endif()
if(CURL_FOUND)
    add_subdirectory(http)
else()
    message(STATUS "Sin libcurl (7.85 o posterior): el plugin http no se compila")
endif()
if(PICTURE_FOUND)
    find_package(Threads REQUIRED)
    add_subdirectory(picture)
else()
    message(STATUS "Sin libjpeg, libpng y libwebp: el plugin picture no se compila")
endif()
if(SQLITE_FOUND)
    add_subdirectory(sqlite)
else()
    message(STATUS "Sin SQLite (3.37 o posterior): el plugin sqlite no se compila")
endif()
find_package(Vulkan QUIET)   # solo las cabeceras: libvulkan se abre al usarla
if(Vulkan_INCLUDE_DIRS)
    add_subdirectory(learn)
else()
    message(STATUS "Sin las cabeceras de Vulkan: el plugin learn no se compila")
endif()
