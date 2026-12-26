kintsugi_add_plugin(pick src/pick.c src/dialog.c)
plugin_test(Pick 60 sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/run.sh ${Kintsugi_CTL} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
