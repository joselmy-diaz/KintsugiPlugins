kintsugi_add_plugin(watch src/watch.c)
plugin_test(Watch 60 sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/run.sh ${Kintsugi_CTL} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
