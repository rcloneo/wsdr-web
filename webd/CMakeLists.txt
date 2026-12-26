# SPDX-License-Identifier: GPL-2.0-only
# Integration fragment for wsdr-studio:
#   1. copy wsdr-webd.cpp and this file to <wsdr-studio>/webd/
#   2. append `add_subdirectory(webd)` to <wsdr-studio>/CMakeLists.txt
#   3. cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --target wsdr-webd
# wsdrcore is defined by add_subdirectory(external/wifi-sdr ...) and exports
# receiver.h / session.h / stream88xx.h / usbmode.h / logger.h + pinned devourer headers.

find_package(Boost 1.74 REQUIRED CONFIG COMPONENTS headers)
find_package(nlohmann_json 3 REQUIRED)
find_package(Threads REQUIRED)

add_executable(wsdr-webd wsdr-webd.cpp)
target_link_libraries(wsdr-webd PRIVATE
  wsdrcore
  Boost::headers
  nlohmann_json::nlohmann_json
  Threads::Threads)
target_compile_options(wsdr-webd PRIVATE -Wall -Wextra)
install(TARGETS wsdr-webd RUNTIME DESTINATION bin)
