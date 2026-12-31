kintsugi_add_plugin(sqlite sqlite.c)
target_link_libraries(sqlite PRIVATE PkgConfig::SQLITE)
plugin_test(Sqlite 60 sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/run.sh ${Kintsugi_CTL} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
