cmake_minimum_required(VERSION 3.20)
project(speana C)

if(NOT WIN32)
    message(FATAL_ERROR "Speana is a native Windows desktop application.")
endif()

add_executable(speana WIN32 speana.c)
target_compile_features(speana PRIVATE c_std_11)
target_compile_definitions(speana PRIVATE UNICODE _UNICODE COBJMACROS)
target_link_libraries(speana PRIVATE ole32 oleaut32 uuid comdlg32 msimg32)
