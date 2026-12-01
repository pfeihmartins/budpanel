cmake_minimum_required(VERSION 3.20)
project(ldac_a2dp C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# Static CRT: tools and the service run on test machines without the VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(MSVC)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

# --- libldac (AOSP external/libldac, Apache-2.0) ---------------------------
# ldaclib.c / ldacBT.c are "unity" files that #include the rest of src/.
set(LDAC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libldac)

add_library(ldacBT_enc STATIC
    ${LDAC_DIR}/src/ldaclib.c
    ${LDAC_DIR}/src/ldacBT.c)
target_include_directories(ldacBT_enc PUBLIC ${LDAC_DIR}/inc PRIVATE ${LDAC_DIR}/src)
if(MSVC)
    # libldac is written for GCC/Clang: shim <unistd.h> and __attribute__((unused)).
    target_include_directories(ldacBT_enc PRIVATE third_party/compat)
    target_compile_options(ldacBT_enc PRIVATE /FI${CMAKE_CURRENT_SOURCE_DIR}/third_party/compat/msvc_compat.h)
    # Vendor code: silence warnings we are not going to fix upstream.
    target_compile_options(ldacBT_enc PRIVATE /W1 /wd4244 /wd4267)
endif()

add_library(ldacBT_abr STATIC ${LDAC_DIR}/abr/src/ldacBT_abr.c)
target_include_directories(ldacBT_abr PUBLIC ${LDAC_DIR}/abr/inc)
target_link_libraries(ldacBT_abr PUBLIC ldacBT_enc)
if(MSVC)
    target_compile_options(ldacBT_abr PRIVATE /W1)
endif()

# --- SBC encoder (AOSP system/embdrv/sbc/encoder, Apache-2.0) ---------------
set(SBC_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/sbc_encoder)
add_library(sbc_enc STATIC
    ${SBC_DIR}/srce/sbc_analysis.c
    ${SBC_DIR}/srce/sbc_dct.c
    ${SBC_DIR}/srce/sbc_dct_coeffs.c
    ${SBC_DIR}/srce/sbc_enc_bit_alloc_mono.c
    ${SBC_DIR}/srce/sbc_enc_bit_alloc_ste.c
    ${SBC_DIR}/srce/sbc_enc_coeffs.c
    ${SBC_DIR}/srce/sbc_encoder.c
    ${SBC_DIR}/srce/sbc_packing.c)
target_include_directories(sbc_enc PUBLIC ${SBC_DIR}/include)
if(MSVC)
    target_compile_options(sbc_enc PRIVATE /W1
        /FI${CMAKE_CURRENT_SOURCE_DIR}/third_party/compat/sbc_msvc_compat.h)
endif()

# --- AVDTP / A2DP protocol core --------------------------------------------
# Plain C, no heap, no CRT beyond memcpy/memset: the same sources are meant
# to be compiled into the KMDF driver later (stage 4).
add_library(avdtp STATIC
    avdtp/src/avdtp_msg.c
    avdtp/src/a2dp_codec.c
    avdtp/src/avdtp_source.c
    avdtp/src/avdtp_media.c
    avdtp/src/avrcp.c)
target_include_directories(avdtp PUBLIC avdtp/include)
if(MSVC)
    target_compile_options(avdtp PRIVATE /W4 /WX)
else()
    target_compile_options(avdtp PRIVATE -Wall -Wextra -Werror)
endif()

# --- tools ------------------------------------------------------------------
add_executable(ldacenc tools/ldacenc/ldacenc.c tools/ldacenc/wav.c)
target_link_libraries(ldacenc PRIVATE ldacBT_abr ldacBT_enc avdtp)

# --- encoder service (user mode) --------------------------------------------
add_library(ldacsvc_core STATIC
    service/settings.cpp service/capture.cpp service/resampler.cpp
    service/encoder.cpp service/sbc.cpp service/sinks.cpp service/session.cpp
    service/winsvc.cpp tools/ldacenc/wav.c)
target_compile_features(ldacsvc_core PUBLIC cxx_std_17)
target_compile_definitions(ldacsvc_core PUBLIC UNICODE _UNICODE NOMINMAX)
target_link_libraries(ldacsvc_core PUBLIC ldacBT_abr ldacBT_enc sbc_enc avdtp ole32 cfgmgr32 advapi32 bthprops avrt)
if(MSVC)
    target_compile_options(ldacsvc_core PUBLIC /W4 /utf-8)
endif()

add_executable(ldacsvc service/main.cpp)
target_link_libraries(ldacsvc PRIVATE ldacsvc_core)

# --- melobuds fork: user-mode route (Secure Boot stays on) -----------------------
# ldacsvc-bt = ldacsvc + a BTstack sink: the Intel radio lent to user space over
# WinUSB (usermode/radio-mode.ps1). Needs a BTstack checkout:
#   -DBTSTACK_ROOT=<path to bluekitchen/btstack>   (non-commercial licence: personal use)
set(BTSTACK_ROOT "" CACHE PATH "bluekitchen/btstack checkout; empty: no ldacsvc-bt")
if(BTSTACK_ROOT)
    file(GLOB BT_SRC        ${BTSTACK_ROOT}/src/*.c)
    file(GLOB BT_CLASSIC    ${BTSTACK_ROOT}/src/classic/*.c)
    file(GLOB BT_BLE        ${BTSTACK_ROOT}/src/ble/*.c)
    file(GLOB BT_GATT       ${BTSTACK_ROOT}/src/ble/gatt-service/*.c)
    # The SBC encoder is the same AOSP code as third_party/sbc_encoder (sbc_enc):
    # leave BTstack's copy and its wrapper out; the service does the encoding.
    file(GLOB BT_BLUEDROID  ${BTSTACK_ROOT}/3rd-party/bluedroid/decoder/srce/*.c)
    list(REMOVE_ITEM BT_SRC ${BTSTACK_ROOT}/src/btstack_sbc_encoder_bluedroid.c)
    file(GLOB BT_LC3        ${BTSTACK_ROOT}/3rd-party/lc3-google/src/*.c)
    list(REMOVE_ITEM BT_BLE ${BTSTACK_ROOT}/src/ble/le_device_db_memory.c)
    add_library(btstack_core STATIC
        ${BT_SRC} ${BT_CLASSIC} ${BT_BLE} ${BT_GATT} ${BT_BLUEDROID} ${BT_LC3}
        ${BTSTACK_ROOT}/3rd-party/micro-ecc/uECC.c
        ${BTSTACK_ROOT}/3rd-party/md5/md5.c
        ${BTSTACK_ROOT}/3rd-party/rijndael/rijndael.c
        ${BTSTACK_ROOT}/3rd-party/yxml/yxml.c
        ${BTSTACK_ROOT}/platform/windows/btstack_run_loop_windows.c
        ${BTSTACK_ROOT}/platform/windows/hci_transport_h2_winusb.c
        ${BTSTACK_ROOT}/platform/windows/btstack_tlv_windows.c
        ${BTSTACK_ROOT}/platform/windows/hci_dump_windows_fs.c
        # our copy with TLV firmware download (the AX201 here answers Read Version in TLV)
        usermode/btstack/btstack_chipset_intel_firmware.c)
    target_include_directories(btstack_core PUBLIC
        usermode/btstack
        ${BTSTACK_ROOT}/src
        ${BTSTACK_ROOT}/platform/windows
        ${BTSTACK_ROOT}/platform/embedded
        ${BTSTACK_ROOT}/platform/posix
        ${BTSTACK_ROOT}/chipset/intel
        ${BTSTACK_ROOT}/3rd-party/bluedroid/encoder/include
        ${BTSTACK_ROOT}/3rd-party/bluedroid/decoder/include
        ${BTSTACK_ROOT}/3rd-party/lc3-google/include
        ${BTSTACK_ROOT}/3rd-party/micro-ecc
        ${BTSTACK_ROOT}/3rd-party/md5
        ${BTSTACK_ROOT}/3rd-party/rijndael
        ${BTSTACK_ROOT}/3rd-party/yxml)
    if(MSVC)
        target_compile_options(btstack_core PRIVATE /W1)
    endif()
    target_link_libraries(btstack_core PUBLIC setupapi winusb winmm)

    add_executable(ldacsvc-bt service/main.cpp service/btstack_sink.cpp)
    target_link_libraries(ldacsvc-bt PRIVATE ldacsvc_core btstack_core)
endif()

# --- tests ------------------------------------------------------------------
enable_testing()
add_executable(avdtp_tests
    avdtp/tests/test_main.c
    avdtp/tests/test_msg.c
    avdtp/tests/test_codec.c
    avdtp/tests/test_loopback.c
    avdtp/tests/test_replay.c
    avdtp/tests/test_avrcp.c
    avdtp/tests/sim_sink.c)
target_link_libraries(avdtp_tests PRIVATE avdtp)
add_test(NAME avdtp_tests COMMAND avdtp_tests)

add_executable(service_tests service/tests/service_tests.cpp)
target_link_libraries(service_tests PRIVATE ldacsvc_core)
add_test(NAME service_tests COMMAND service_tests)
