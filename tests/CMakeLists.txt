set(SONOFORGE_CPP_TESTS test_json test_validation test_render test_realtime
    test_contact test_sources test_variation)
if(SONOFORGE_WITH_FAUST)
    list(APPEND SONOFORGE_CPP_TESTS test_faust)
endif()

foreach(name IN LISTS SONOFORGE_CPP_TESTS)
    add_executable(${name} cpp/${name}.cpp)
    target_link_libraries(${name} PRIVATE SonoForge::engine sonoforge_warnings)
    target_compile_definitions(${name} PRIVATE SONOFORGE_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    add_test(NAME ${name} COMMAND ${name})
endforeach()

# Python checks: JSON Schema conformance of presets + CLI smoke test.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND AND SONOFORGE_BUILD_CLI)
    add_test(NAME python_presets_schema
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_presets_schema.py
                     ${PROJECT_SOURCE_DIR})
    add_test(NAME python_cli_smoke
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_cli_smoke.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/cli_smoke)
    add_test(NAME python_text_to_sound
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_text_to_sound.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
    add_test(NAME python_fit_reference
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_fit_reference.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
    add_test(NAME python_analyze_modes
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_analyze_modes.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
    add_test(NAME python_realism
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_realism.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
    add_test(NAME python_tune
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_tune.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
    add_test(NAME python_design
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_design.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
    add_test(NAME python_describe
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_describe.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
    add_test(NAME python_studio_server
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_studio_server.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
    add_test(NAME python_i18n
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_i18n.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
    add_test(NAME python_mcp
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_mcp.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
    add_test(NAME python_macros
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_macros.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
    add_test(NAME python_studio_describe
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/python/test_studio_describe.py
                     $<TARGET_FILE:sonoforge> ${PROJECT_SOURCE_DIR})
endif()
