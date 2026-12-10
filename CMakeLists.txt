cmake_minimum_required(VERSION 3.16)
project(splog VERSION 0.6.0 LANGUAGES C CXX)

# splog: lossless time-series log with an anomaly index.
#   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
#   cmake --build build --config Release
#   ctest --test-dir build -C Release --output-on-failure
# Options:
#   SPLOG_SANITIZE=ON   build with AddressSanitizer + UndefinedBehaviorSanitizer (GCC/Clang)
#   SPLOG_TESTS=OFF     do not build the C++ tests
#   SPLOG_LEGACY=OFF    do not build the separate splog-cli / splog_enc executables

option(SPLOG_SANITIZE "Build with ASan/UBSan" OFF)
option(SPLOG_TESTS "Build tests" ON)
option(SPLOG_LEGACY "Also build splog-cli and splog_enc" ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Directory layout: the repository uses src/, tests/, third_party/; the development tree keeps everything flat.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/splog.hpp")
  set(SPLOG_SRC "${CMAKE_CURRENT_SOURCE_DIR}/src")
  set(SPLOG_TESTDIR "${CMAKE_CURRENT_SOURCE_DIR}/tests")
else()
  set(SPLOG_SRC "${CMAKE_CURRENT_SOURCE_DIR}")
  set(SPLOG_TESTDIR "${CMAKE_CURRENT_SOURCE_DIR}")
endif()
set(ZSTD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd")
# MCP server (Python): mcp/ in both layouts (the development tree keeps it next to the C++ folder)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/mcp/splog_mcp.py")
  set(SPLOG_MCPDIR "${CMAKE_CURRENT_SOURCE_DIR}/mcp")
  set(SPLOG_MCPTEST "${SPLOG_TESTDIR}/test_mcp.py")
else()
  set(SPLOG_MCPDIR "${CMAKE_CURRENT_SOURCE_DIR}/../mcp")
  set(SPLOG_MCPTEST "${SPLOG_MCPDIR}/test_mcp.py")
endif()

if(MSVC)
  add_compile_options(/utf-8 /W3)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-Wall -Wextra)
endif()
if(WIN32)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()
if(SPLOG_SANITIZE AND NOT MSVC)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()

# zstd 1.5.7 (single-file amalgamation, BSD license; see THIRD_PARTY_NOTICES.md)
add_library(splog_zstd STATIC "${ZSTD_DIR}/zstd.c")
target_include_directories(splog_zstd PUBLIC "${ZSTD_DIR}")
set_target_properties(splog_zstd PROPERTIES C_STANDARD 99)
if(NOT MSVC)
  target_compile_options(splog_zstd PRIVATE -w)
endif()

# Monocypher 4.0.2 (Ed25519 for format v6 signatures; CC0-1.0 / BSD-2-Clause; see THIRD_PARTY_NOTICES.md)
set(MONO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/monocypher")
add_library(splog_mono STATIC "${MONO_DIR}/monocypher.c" "${MONO_DIR}/monocypher-ed25519.c")
target_include_directories(splog_mono PUBLIC "${MONO_DIR}")
set_target_properties(splog_mono PROPERTIES C_STANDARD 99)
if(NOT MSVC)
  target_compile_options(splog_mono PRIVATE -w)
endif()

find_package(Threads)
set(SPLOG_LIBS splog_zstd splog_mono)
if(Threads_FOUND)
  list(APPEND SPLOG_LIBS Threads::Threads)
endif()
if(WIN32)
  list(APPEND SPLOG_LIBS shell32 bcrypt)
endif()

# The web workbench (splog gui): the page in gui/ is embedded into the executable as byte arrays
set(SPLOG_GUIDIR "${CMAKE_CURRENT_SOURCE_DIR}/gui")
set(SPLOG_GUI_ASSETS "${CMAKE_CURRENT_BINARY_DIR}/generated/splog_gui_assets.hpp")
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
add_executable(splog_embed_gui "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_gui.cpp")
add_custom_command(
  OUTPUT "${SPLOG_GUI_ASSETS}"
  COMMAND splog_embed_gui "${SPLOG_GUIDIR}" "${SPLOG_GUI_ASSETS}"
  DEPENDS splog_embed_gui "${SPLOG_GUIDIR}/index.html" "${SPLOG_GUIDIR}/app.js" "${SPLOG_GUIDIR}/app.css"
  COMMENT "Embedding the splog gui page")

# The single tool
add_executable(splog "${SPLOG_SRC}/splog_main.cpp" "${SPLOG_SRC}/splog_enc.cpp" "${SPLOG_SRC}/splog_cli.cpp"
               "${SPLOG_SRC}/splog_gui.cpp" "${SPLOG_GUI_ASSETS}")
target_compile_definitions(splog PRIVATE SPLOG_EMBED SPLOG_VERSION="${PROJECT_VERSION}")
# cpp-httplib (MIT, header only; see THIRD_PARTY_NOTICES.md) and the generated page
target_include_directories(splog PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/httplib" "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(splog PRIVATE ${SPLOG_LIBS})
if(WIN32)
  target_link_libraries(splog PRIVATE ws2_32)
  # cpp-httplib needs Windows 10 or later
  target_compile_definitions(splog PRIVATE _WIN32_WINNT=0x0A00)
endif()
install(TARGETS splog RUNTIME DESTINATION bin)

if(SPLOG_LEGACY)
  add_executable(splog-cli "${SPLOG_SRC}/splog_cli.cpp")
  target_link_libraries(splog-cli PRIVATE ${SPLOG_LIBS})
  add_executable(splog_enc "${SPLOG_SRC}/splog_enc.cpp")
  target_link_libraries(splog_enc PRIVATE ${SPLOG_LIBS})
endif()

if(SPLOG_TESTS)
  enable_testing()
  add_executable(splog_test_core "${SPLOG_TESTDIR}/test.cpp")
  target_include_directories(splog_test_core PRIVATE "${SPLOG_SRC}")
  target_link_libraries(splog_test_core PRIVATE ${SPLOG_LIBS})
  add_executable(splog_test_stream "${SPLOG_TESTDIR}/test_stream.cpp")
  target_include_directories(splog_test_stream PRIVATE "${SPLOG_SRC}")
  target_link_libraries(splog_test_stream PRIVATE ${SPLOG_LIBS})
  add_executable(splog_test_chain "${SPLOG_TESTDIR}/test_chain.cpp")
  target_include_directories(splog_test_chain PRIVATE "${SPLOG_SRC}")
  target_link_libraries(splog_test_chain PRIVATE ${SPLOG_LIBS})
  set(SPLOG_DATA "${SPLOG_TESTDIR}/data")
  add_test(NAME core COMMAND splog_test_core "${SPLOG_DATA}")
  add_test(NAME stream COMMAND splog_test_stream "${SPLOG_DATA}")
  add_test(NAME chain COMMAND splog_test_chain)
  set_tests_properties(core stream chain PROPERTIES FAIL_REGULAR_EXPRESSION "FAIL")
  # Python tests. field needs only Python 3; the others also need numpy (skipped with a note when it is missing).
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    # PYTHONUTF8: so Japanese output does not crash on a Windows console (cp1252 etc.)
  # SPLOG_KEY: the default sealer key of the tests lives in the build folder, not in the user's config folder
  set(SPLOG_PYENV "PYTHONUTF8=1;PYTHONIOENCODING=utf-8;SPLOG_KEY=${CMAKE_CURRENT_BINARY_DIR}/testkey/sealer.key")
    # regressions for the v0.1.0 field report, on generated mock data (standard library only)
    add_test(NAME field COMMAND ${Python3_EXECUTABLE} "${SPLOG_TESTDIR}/test_field.py"
             $<TARGET_FILE:splog> "${CMAKE_CURRENT_BINARY_DIR}/fieldtest")
    set_tests_properties(field PROPERTIES FAIL_REGULAR_EXPRESSION "FAIL " ENVIRONMENT "${SPLOG_PYENV}")
    # summary --baseline (standard library only)
    add_test(NAME baseline COMMAND ${Python3_EXECUTABLE} "${SPLOG_TESTDIR}/test_baseline.py"
             $<TARGET_FILE:splog> "${CMAKE_CURRENT_BINARY_DIR}/baselinetest")
    set_tests_properties(baseline PROPERTIES FAIL_REGULAR_EXPRESSION "FAIL " ENVIRONMENT "${SPLOG_PYENV}")
    # summary --plateaus (standard library only)
    add_test(NAME plateaus COMMAND ${Python3_EXECUTABLE} "${SPLOG_TESTDIR}/test_plateaus.py"
             $<TARGET_FILE:splog> "${CMAKE_CURRENT_BINARY_DIR}/plateaustest")
    set_tests_properties(plateaus PROPERTIES FAIL_REGULAR_EXPRESSION "FAIL " ENVIRONMENT "${SPLOG_PYENV}")
    # summary --drift (standard library only)
    add_test(NAME drift COMMAND ${Python3_EXECUTABLE} "${SPLOG_TESTDIR}/test_drift.py"
             $<TARGET_FILE:splog> "${CMAKE_CURRENT_BINARY_DIR}/drifttest")
    set_tests_properties(drift PROPERTIES FAIL_REGULAR_EXPRESSION "FAIL " ENVIRONMENT "${SPLOG_PYENV}")
    # splog gui: the local web workbench's API; acceptance 1, 3, 4 and the API side of 5 (standard library only)
    add_test(NAME gui COMMAND ${Python3_EXECUTABLE} "${SPLOG_TESTDIR}/test_gui.py"
             $<TARGET_FILE:splog> "${CMAKE_CURRENT_BINARY_DIR}/guitest")
    set_tests_properties(gui PROPERTIES FAIL_REGULAR_EXPRESSION "FAIL " ENVIRONMENT "${SPLOG_PYENV}")
    # format v5: time stream, order witness, seal, splog verify (standard library only)
    add_test(NAME seal COMMAND ${Python3_EXECUTABLE} "${SPLOG_TESTDIR}/test_seal.py"
             $<TARGET_FILE:splog> "${CMAKE_CURRENT_BINARY_DIR}/sealtest")
    set_tests_properties(seal PROPERTIES FAIL_REGULAR_EXPRESSION "FAIL " ENVIRONMENT "${SPLOG_PYENV}")
    # format v6: chain, seal v2, sealer identity, signature, series numbers, anchor; acceptance tests 1-9 (standard library only)
    add_test(NAME v6 COMMAND ${Python3_EXECUTABLE} "${SPLOG_TESTDIR}/test_v6.py"
             $<TARGET_FILE:splog> "${CMAKE_CURRENT_BINARY_DIR}/v6test" "${SPLOG_DATA}")
    set_tests_properties(v6 PROPERTIES FAIL_REGULAR_EXPRESSION "FAIL " ENVIRONMENT "${SPLOG_PYENV}")
    execute_process(COMMAND ${Python3_EXECUTABLE} -c "import numpy" RESULT_VARIABLE SPLOG_NUMPY_RC OUTPUT_QUIET ERROR_QUIET)
    if(NOT SPLOG_NUMPY_RC EQUAL 0)
      message(STATUS "splog: numpy not found; the Python tests other than 'field' are skipped (pip install numpy)")
    else()
      if(SPLOG_LEGACY)
        add_test(NAME encode_cli COMMAND ${Python3_EXECUTABLE} "${SPLOG_TESTDIR}/test_enc.py"
                 $<TARGET_FILE:splog_enc> $<TARGET_FILE:splog-cli> "${CMAKE_CURRENT_BINARY_DIR}/enctest")
        add_test(NAME cli_json COMMAND ${Python3_EXECUTABLE} "${SPLOG_TESTDIR}/test_cli.py"
                 $<TARGET_FILE:splog-cli> $<TARGET_FILE:splog_enc> "${SPLOG_DATA}" "${CMAKE_CURRENT_BINARY_DIR}/clitest")
        set_tests_properties(encode_cli cli_json PROPERTIES FAIL_REGULAR_EXPRESSION "FAIL " ENVIRONMENT "${SPLOG_PYENV}")
      endif()
      add_test(NAME single_tool COMMAND ${Python3_EXECUTABLE} "${SPLOG_TESTDIR}/test_single.py"
               $<TARGET_FILE:splog> "${CMAKE_CURRENT_BINARY_DIR}/singletest")
      set_tests_properties(single_tool PROPERTIES FAIL_REGULAR_EXPRESSION "FAIL " ENVIRONMENT "${SPLOG_PYENV}")
      if(EXISTS "${SPLOG_MCPTEST}")
        add_test(NAME mcp COMMAND ${Python3_EXECUTABLE} "${SPLOG_MCPTEST}"
                 $<TARGET_FILE:splog> "${SPLOG_MCPDIR}/splog_mcp.py" "${CMAKE_CURRENT_BINARY_DIR}/mcptest")
        set_tests_properties(mcp PROPERTIES FAIL_REGULAR_EXPRESSION "FAIL " ENVIRONMENT "${SPLOG_PYENV}")
      endif()
    endif()
  endif()
endif()
