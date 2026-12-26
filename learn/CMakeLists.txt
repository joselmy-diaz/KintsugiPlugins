# El programa de la gráfica (layer.comp) va compilado en src/layer_spv.h, en el
# repositorio: así no hace falta glslc. Al cambiarlo: cmake --build ... --target learn-shader
kintsugi_add_plugin(learn src/learn.c src/cpu.c src/gpu.c)
target_include_directories(learn PRIVATE src ${Vulkan_INCLUDE_DIRS})
target_link_libraries(learn PRIVATE Threads::Threads ${CMAKE_DL_LIBS} m)
find_program(GLSLC glslc)
if(GLSLC)
    add_custom_target(learn-shader COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/src/shader.sh ${GLSLC} VERBATIM)
endif()
plugin_test(Learn 90 sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/run.sh ${Kintsugi_CTL} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
