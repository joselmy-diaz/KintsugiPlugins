kintsugi_add_plugin(dbus src/dbus.c src/bus.c src/values.c)
target_link_libraries(dbus PRIVATE PkgConfig::DBUS Threads::Threads m)

# Un bus propio, con un servicio de prueba: no toca los del usuario ni el sistema.
find_program(DBUS_DAEMON dbus-daemon)
if(DBUS_DAEMON)
    add_executable(dbus_test_service tests/service.c)
    target_link_libraries(dbus_test_service PRIVATE PkgConfig::DBUS)
    plugin_test(Dbus 90 sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/run.sh ${Kintsugi_CTL} ${CMAKE_CURRENT_SOURCE_DIR}/tests
        ${DBUS_DAEMON} $<TARGET_FILE:dbus_test_service>)
endif()
