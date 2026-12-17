# Plusalator TUI build — kept outside src/ so the stdlib REPL build (the
# root Makefile) stays untouched. The TUI links the SAME engine objects
# (src/calc.cpp) as the REPL: one source of truth for semantics.
#
# FTXUI is pinned to v7.0.3 and fetched on first configure (network needed
# once; cached in build-tui/_deps afterwards). v7 renamed ScreenInteractive
# to App — code from v6-era tutorials will not compile against this pin.
cmake_minimum_required(VERSION 3.12)
project(plusalator-tui CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(FetchContent)
FetchContent_Declare(ftxui
  GIT_REPOSITORY https://github.com/ArthurSonzogni/FTXUI
  GIT_TAG v7.0.3)
FetchContent_MakeAvailable(ftxui)

add_executable(plusalator-tui
  ../src/calc.cpp
  ../src/lineedit.cpp
  ../src/tui/model.cpp
  ../src/tui/ui.cpp
  ../src/tui/main.cpp)
target_include_directories(plusalator-tui PRIVATE ../src)
target_compile_options(plusalator-tui PRIVATE -Wall -Wextra)
target_link_libraries(plusalator-tui PRIVATE ftxui::ftxui)