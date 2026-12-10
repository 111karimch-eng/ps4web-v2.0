cmake_minimum_required(VERSION 3.20)
project(ps4web C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT so the PC needs no VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# NOTE: no /arch:AVX anywhere. MSVC x64 defaults to SSE2, which the i5-650 supports.

include(FetchContent)

# ---- Web server (MIT) ----
set(CIVETWEB_ENABLE_WEBSOCKETS ON  CACHE BOOL "" FORCE)
set(CIVETWEB_ENABLE_SSL        OFF CACHE BOOL "" FORCE)
set(CIVETWEB_ENABLE_CXX        OFF CACHE BOOL "" FORCE)
set(CIVETWEB_ENABLE_SERVER_EXECUTABLE OFF CACHE BOOL "" FORCE)
set(CIVETWEB_BUILD_TESTING     OFF CACHE BOOL "" FORCE)
FetchContent_Declare(civetweb GIT_REPOSITORY https://github.com/civetweb/civetweb.git GIT_TAG v1.16)
FetchContent_MakeAvailable(civetweb)

# ---- Chiaki protocol library (AGPL-3.0) ----
option(PS4WEB_WITH_CHIAKI "Link the real Chiaki library" ON)
add_executable(ps4web src/main.cpp src/bridge.cpp)
target_include_directories(ps4web PRIVATE src ${civetweb_SOURCE_DIR}/include)
# civetweb's library target name differs between versions: use whichever exists.
foreach(t civetweb-c-library civetweb::civetweb-c-library civetweb::civetweb civetweb)
  if(TARGET ${t})
    set(CIVET_TARGET ${t})
    break()
  endif()
endforeach()
if(NOT CIVET_TARGET)
  message(FATAL_ERROR "civetweb library target not found")
endif()
message(STATUS "Linking civetweb target: ${CIVET_TARGET}")
target_link_libraries(ps4web PRIVATE ${CIVET_TARGET})
if(WIN32)
  target_link_libraries(ps4web PRIVATE crypt32 ws2_32)
endif()

if(PS4WEB_WITH_CHIAKI)
  set(CHIAKI_ENABLE_GUI OFF CACHE BOOL "" FORCE)
  set(CHIAKI_ENABLE_CLI OFF CACHE BOOL "" FORCE)
  set(CHIAKI_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
  set(CHIAKI_LIB_ENABLE_OPUS OFF CACHE BOOL "" FORCE)   # the browser decodes audio
  add_subdirectory(third_party/chiaki EXCLUDE_FROM_ALL)
  target_link_libraries(ps4web PRIVATE chiaki-lib)
  target_compile_definitions(ps4web PRIVATE PS4WEB_WITH_CHIAKI=1)
endif()

add_custom_command(TARGET ps4web POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/web $<TARGET_FILE_DIR:ps4web>/web)
