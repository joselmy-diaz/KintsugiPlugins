kintsugi_add_plugin(process src/process.c src/children.c src/launch.c)
target_link_libraries(process PRIVATE Threads::Threads m)
plugin_test(Process 180 sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/run.sh ${Kintsugi_CTL} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
