cmake_minimum_required(VERSION 3.16)
project(meshok_mc_host_tests C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

enable_testing()

get_filename_component(MC_MAIN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../main" ABSOLUTE)

add_executable(test_axp202_ldo test_axp202_ldo.c)
target_include_directories(test_axp202_ldo PRIVATE ${MC_MAIN_DIR}/lp_core)
add_test(NAME test_axp202_ldo COMMAND test_axp202_ldo)

add_executable(test_mc_vfs_fault test_mc_vfs_fault.c mc_vfs_fault.c)
target_include_directories(test_mc_vfs_fault PRIVATE ${MC_MAIN_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME test_mc_vfs_fault COMMAND test_mc_vfs_fault)

add_executable(test_mc_diag test_mc_diag.c ${MC_MAIN_DIR}/mc_diag.c)
target_include_directories(test_mc_diag PRIVATE ${MC_MAIN_DIR})
add_test(NAME test_mc_diag COMMAND test_mc_diag)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME test_mc_diag_json_valid
    COMMAND ${Python3_EXECUTABLE} -c "import subprocess,json,sys; out=subprocess.check_output([sys.argv[1]],text=True).strip(); d=json.loads(out[out.index('{'):]); assert 'rx_stored' in d and 'lp_ack_sent' in d; print('JSON keys:',len(d))" $<TARGET_FILE:test_mc_diag>)

add_executable(test_mc_ring_proto test_mc_ring_proto.c ${MC_MAIN_DIR}/mc_ring_proto.c)
target_include_directories(test_mc_ring_proto PRIVATE ${MC_MAIN_DIR})
add_test(NAME test_mc_ring_proto COMMAND test_mc_ring_proto)

add_executable(test_mc_ingest test_mc_ingest.c)
target_include_directories(test_mc_ingest PRIVATE ${MC_MAIN_DIR})
add_test(NAME test_mc_ingest COMMAND test_mc_ingest)

add_executable(test_mc_ring_scale test_mc_ring_scale.c ${MC_MAIN_DIR}/mc_ring_proto.c)
target_include_directories(test_mc_ring_scale PRIVATE ${MC_MAIN_DIR})
add_test(NAME test_mc_ring_scale COMMAND test_mc_ring_scale)

add_executable(test_mc_store_filefmt test_mc_store_filefmt.c mc_vfs_fault.c ${MC_MAIN_DIR}/mc_store_filefmt.c)
target_include_directories(test_mc_store_filefmt PRIVATE ${MC_MAIN_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(test_mc_store_filefmt PRIVATE FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_mc_store_filefmt COMMAND test_mc_store_filefmt)

set(MC_CLIENT_CORE_SRCS
    ${MC_MAIN_DIR}/meshcore/mc_client_os.c
    ${MC_MAIN_DIR}/meshcore/mc_client_core.c
    ${MC_MAIN_DIR}/meshcore/mc_client.c)

add_executable(test_mc_client test_mc_client.c ${MC_CLIENT_CORE_SRCS})
target_include_directories(test_mc_client PRIVATE
    ${MC_MAIN_DIR}/include ${MC_MAIN_DIR}/meshcore)
target_compile_options(test_mc_client PRIVATE -Wall -Wextra -Werror)
target_link_libraries(test_mc_client PRIVATE pthread)
add_test(NAME test_mc_client COMMAND test_mc_client)

add_executable(test_mc_client_headers test_mc_client_headers.cpp)
target_include_directories(test_mc_client_headers PRIVATE ${MC_MAIN_DIR}/include)
target_compile_features(test_mc_client_headers PRIVATE cxx_std_17)
target_compile_options(test_mc_client_headers PRIVATE -Wall -Wextra -Werror)
add_test(NAME test_mc_client_headers COMMAND test_mc_client_headers)

add_executable(test_mc_store_v2 test_mc_store_v2.c mc_vfs_fault.c
    ${MC_MAIN_DIR}/mc_store_filefmt.c
    ${MC_MAIN_DIR}/meshcore/mc_store_fs.c
    ${MC_MAIN_DIR}/meshcore/mc_store_chat_v2.c)
target_include_directories(test_mc_store_v2 PRIVATE
    ${MC_MAIN_DIR} ${MC_MAIN_DIR}/meshcore ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(test_mc_store_v2 PRIVATE -Wall -Wextra -Werror)
target_compile_definitions(test_mc_store_v2 PRIVATE FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME test_mc_store_v2 COMMAND test_mc_store_v2)

find_library(CRYPTO_LIB crypto REQUIRED)
set(MC_ED_DIR "${MC_MAIN_DIR}/../components/ed25519")
set_source_files_properties({MC_MAIN_DIR}/meshcore/mc_protocol.c ${CMAKE_CURRENT_SOURCE_DIR}/mc_host_crypto.c
    ${CMAKE_CURRENT_SOURCE_DIR}/test_mc_protocol.c PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror")
add_executable(test_mc_protocol test_mc_protocol.c mc_host_crypto.c
    ${MC_MAIN_DIR}/meshcore/mc_protocol.c
    ${MC_ED_DIR}/add_scalar.c ${MC_ED_DIR}/fe.c ${MC_ED_DIR}/ge.c ${MC_ED_DIR}/key_exchange.c ${MC_ED_DIR}/keypair.c ${MC_ED_DIR}/sc.c ${MC_ED_DIR}/sha512.c ${MC_ED_DIR}/sign.c ${MC_ED_DIR}/verify.c)
target_include_directories(test_mc_protocol PRIVATE
    ${MC_MAIN_DIR} ${MC_MAIN_DIR}/meshcore ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/fixtures
    "${MC_ED_DIR}" "${MC_MAIN_DIR}/../tests/host/fixtures")
target_include_directories(test_mc_protocol PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../fixtures)
target_link_libraries(test_mc_protocol PRIVATE ${CRYPTO_LIB})
add_test(NAME test_mc_protocol COMMAND test_mc_protocol)

set_source_files_properties(${MC_MAIN_DIR}/meshcore/mc_core_logic.c ${CMAKE_CURRENT_SOURCE_DIR}/test_mc_core_logic.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Werror")
add_executable(test_mc_core_logic test_mc_core_logic.c mc_host_crypto.c
    ${MC_MAIN_DIR}/meshcore/mc_core_logic.c
    ${MC_MAIN_DIR}/meshcore/mc_protocol.c
    ${MC_MAIN_DIR}/mc_ring_proto.c
    ${MC_ED_DIR}/add_scalar.c ${MC_ED_DIR}/fe.c ${MC_ED_DIR}/ge.c ${MC_ED_DIR}/key_exchange.c ${MC_ED_DIR}/keypair.c ${MC_ED_DIR}/sc.c ${MC_ED_DIR}/sha512.c ${MC_ED_DIR}/sign.c ${MC_ED_DIR}/verify.c)
target_include_directories(test_mc_core_logic PRIVATE
    ${MC_MAIN_DIR} ${MC_MAIN_DIR}/include ${MC_MAIN_DIR}/meshcore ${CMAKE_CURRENT_SOURCE_DIR}/fixtures "${MC_ED_DIR}")
target_link_libraries(test_mc_core_logic PRIVATE ${CRYPTO_LIB})
add_test(NAME test_mc_core_logic COMMAND test_mc_core_logic)
