cmake_minimum_required(VERSION 3.23)
project(ultraagent_cpp LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)


add_library(model-protocol STATIC model_protocol.cpp)
target_compile_features(model-protocol PUBLIC cxx_std_20)
target_include_directories(model-protocol SYSTEM PUBLIC third_party)
target_compile_options(model-protocol PRIVATE /W4 /EHsc /utf-8)

add_executable(ultraagent-cpp main.cpp terminal.cpp runtime.cpp transport.cpp sample_transport.cpp
              workspace.cpp browser.cpp command.cpp history.cpp)
target_compile_definitions(ultraagent-cpp PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(ultraagent-cpp PRIVATE /W4 /EHsc /utf-8)
target_link_libraries(ultraagent-cpp PRIVATE model-protocol winhttp ole32)

include(CTest)
if(BUILD_TESTING)
    add_test(NAME runtime COMMAND ultraagent-cpp --self-test)
    add_executable(model-protocol-test test_model_protocol.cpp)
    target_compile_options(model-protocol-test PRIVATE /W4 /EHsc /utf-8)
    target_link_libraries(model-protocol-test PRIVATE model-protocol)
    add_executable(tui-layout-test test_tui_layout.cpp)
    target_compile_options(tui-layout-test PRIVATE /W4 /EHsc /utf-8)
    add_test(NAME tui-layout COMMAND tui-layout-test)
    add_test(NAME model-protocol COMMAND model-protocol-test)
    add_executable(tui-command-test test_terminal_command.cpp)
    target_compile_options(tui-command-test PRIVATE /W4 /EHsc /utf-8)
    add_executable(tui-composer-test test_terminal_composer.cpp)
    target_compile_options(tui-composer-test PRIVATE /W4 /EHsc /utf-8)
    add_test(NAME tui-composer COMMAND tui-composer-test)
    add_test(NAME tui-command COMMAND tui-command-test)
    add_executable(collaboration-test test_collaboration.cpp)
    target_compile_options(collaboration-test PRIVATE /W4 /EHsc /utf-8)
    add_test(NAME collaboration COMMAND collaboration-test)
    if(WIN32)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_test(NAME sample-transport
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_sample_transport.py
                         $<TARGET_FILE:ultraagent-cpp>)
        set_tests_properties(sample-transport PROPERTIES TIMEOUT 60 LABELS "transport;integration")
        add_test(NAME tui-conpty
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/test_tui_conpty.py
                         $<TARGET_FILE:ultraagent-cpp>)
        set_tests_properties(tui-conpty PROPERTIES
                             SKIP_RETURN_CODE 77 TIMEOUT 120 LABELS "tui;conpty;integration")
    endif()
endif()
