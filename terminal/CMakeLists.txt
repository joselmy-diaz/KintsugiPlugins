kintsugi_add_plugin(terminal terminal.c)
target_link_libraries(terminal PRIVATE Threads::Threads)
plugin_test(Terminal 90 bash ${CMAKE_SOURCE_DIR}/tests/run_expected.sh ${Kintsugi_CTL} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
