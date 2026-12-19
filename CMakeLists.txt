# SPDX-License-Identifier: GPL-2.0-or-later

cmake_minimum_required(VERSION 3.22)
project(rippl_boot VERSION 0.1.0 LANGUAGES C ASM)

option(RIPPL_BOOT_HOST_TESTS "Build host unit tests and tool tests" ON)
set(RIPPL_BOOT_DEVICE_BUILD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/device" CACHE PATH
    "Device build directory that the host tests build and check (device_build, check_binaries, test_stage2_emu)")

set(RB_GIT_HASH "unknown")
find_package(Git QUIET)
if(GIT_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git/HEAD")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/.git/HEAD"
    )
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/.git/HEAD" _rb_git_head)
    if(_rb_git_head MATCHES "^ref: ([^\r\n]+)")
        set(_rb_git_ref "${CMAKE_CURRENT_SOURCE_DIR}/.git/${CMAKE_MATCH_1}")
        if(EXISTS "${_rb_git_ref}")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_rb_git_ref}")
        endif()
    endif()
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE _rb_git_rev
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(_rb_git_rev)
        set(RB_GIT_HASH "${_rb_git_rev}")
        execute_process(
            COMMAND ${GIT_EXECUTABLE} diff-index --quiet HEAD --
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            RESULT_VARIABLE _rb_git_dirty
            ERROR_QUIET
        )
        if(NOT _rb_git_dirty EQUAL 0)
            string(APPEND RB_GIT_HASH "-dirty")
        endif()
    endif()
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(RB_WARN_FLAGS
    -Wall
    -Wextra
    -Werror
    -Wpedantic
    -Wconversion
    -Wshadow
    -Wstrict-prototypes
    -Wmissing-prototypes
    -Wundef
)

if(CMAKE_CROSSCOMPILING)
    set(RB_ARCH_FLAGS
        -mcpu=cortex-m3
        -mthumb
        -Os
        -ffreestanding
        -nostdlib
        -fno-builtin
        -ffunction-sections
        -fdata-sections
        -fno-asynchronous-unwind-tables
        -fno-unwind-tables
    )
else()
    set(RB_ARCH_FLAGS
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
    )
endif()

find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(RB_INDEX_HTM_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/rb_index_htm.h)
add_custom_command(
    OUTPUT ${RB_INDEX_HTM_HEADER}
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_asset.py
        ${CMAKE_CURRENT_SOURCE_DIR}/lib/index.htm
        --symbol RB_INDEX_HTM
        --replace RB_VERSION_NUM=${PROJECT_VERSION}
        --replace RB_GIT_HASH=${RB_GIT_HASH}
        -o ${RB_INDEX_HTM_HEADER}
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/lib/index.htm
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_asset.py
)

add_library(rippl_boot_lib STATIC
    lib/rb_crc.c
    lib/rb_crc_table.c
    lib/rb_rc4.c
    lib/rb_boot_info.c
    lib/rb_boot_log.c
    lib/rb_image.c
    lib/rb_uf2.c
    lib/rb_idb.c
    lib/rb_uf2_drive.c
    lib/rb_term.c
    lib/rb_layout.c
    lib/rb_mirror.c
    ${RB_INDEX_HTM_HEADER}
)
target_include_directories(rippl_boot_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/include
)
target_include_directories(rippl_boot_lib PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}/generated
)
target_compile_options(rippl_boot_lib PRIVATE ${RB_WARN_FLAGS} ${RB_ARCH_FLAGS})

if(CMAKE_CROSSCOMPILING)

    set(TINYUSB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/tinyusb/src)
    set(TINYUSB_CORE_SRCS
        ${TINYUSB_DIR}/tusb.c
        ${TINYUSB_DIR}/common/tusb_fifo.c
        ${TINYUSB_DIR}/device/usbd.c
    )

    # --- Stage 1: minimal no-op stub (0x03000000, <= 508 B) ---
    add_executable(stage1.elf
        stage1/stage1.c
    )
    target_compile_options(stage1.elf PRIVATE ${RB_WARN_FLAGS} ${RB_ARCH_FLAGS})
    target_link_options(stage1.elf PRIVATE
        -mcpu=cortex-m3
        -mthumb
        -T${CMAKE_CURRENT_SOURCE_DIR}/stage1/stage1.ld
        -nostdlib
        -Wl,--gc-sections
        -Wl,--orphan-handling=error
        -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/stage1.map
    )
    set_target_properties(stage1.elf PROPERTIES
        LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/stage1/stage1.ld
    )
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/stage1.bin
        COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:stage1.elf> ${CMAKE_CURRENT_BINARY_DIR}/stage1.bin
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:stage1.elf>
        DEPENDS stage1.elf
    )

    # --- Stage 2: read-only bootloader (relocates to 0x03098000..0x030A0000, <= 16,380 B) ---
    add_executable(stage2.elf
        stage2/startup.S
        stage2/stage2_main.c
        hw/rknanod_emmc.c
    )
    target_link_libraries(stage2.elf PRIVATE rippl_boot_lib c_nano)
    target_include_directories(stage2.elf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/hw)
    target_compile_options(stage2.elf PRIVATE ${RB_WARN_FLAGS} ${RB_ARCH_FLAGS})
    target_link_options(stage2.elf PRIVATE
        -mcpu=cortex-m3
        -mthumb
        -T${CMAKE_CURRENT_SOURCE_DIR}/stage2/stage2.ld
        -nostdlib
        -Wl,--gc-sections
        -Wl,--orphan-handling=error
        -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/stage2.map
    )
    set_target_properties(stage2.elf PROPERTIES
        LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/stage2/stage2.ld
    )
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/stage2.bin
        COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:stage2.elf> ${CMAKE_CURRENT_BINARY_DIR}/stage2.bin
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:stage2.elf>
        DEPENDS stage2.elf
    )
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/idb_copy.bin
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/pack_idb.py
            --stage1 ${CMAKE_CURRENT_BINARY_DIR}/stage1.bin
            --stage2 ${CMAKE_CURRENT_BINARY_DIR}/stage2.bin
            -o ${CMAKE_CURRENT_BINARY_DIR}/idb_copy.bin
        DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/stage1.bin ${CMAKE_CURRENT_BINARY_DIR}/stage2.bin
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/pack_idb.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/idb_layout.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/rk_crypto.py
    )
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/bootloader_8gb.uf2
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_uf2.py
            ${CMAKE_CURRENT_BINARY_DIR}/idb_copy.bin
            --model 8gb --kind bootloader
            -o ${CMAKE_CURRENT_BINARY_DIR}/bootloader_8gb.uf2
        DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/idb_copy.bin
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_uf2.py
    )

    # --- boot0 Recovery module (TinyUSB MSC UF2 drive, ZERO IDB write code) ---
    add_library(tinyusb_recovery STATIC
        ${TINYUSB_CORE_SRCS}
        ${TINYUSB_DIR}/class/msc/msc_device.c
        hw/dcd_dwc2_shared_fifo.c
    )
    target_include_directories(tinyusb_recovery PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/recovery
        ${CMAKE_CURRENT_SOURCE_DIR}/hw
        ${TINYUSB_DIR}
    )
    target_compile_definitions(tinyusb_recovery PRIVATE DWC2_PORT_HEADER="rknanod_dwc2.h")
    target_compile_options(tinyusb_recovery PRIVATE ${RB_ARCH_FLAGS} -Wno-unused-parameter)

    add_executable(recovery.elf
        recovery/startup.S
        recovery/recovery_main.c
        recovery/usb_descriptors.c
        hw/rknanod_emmc.c
        hw/rknanod_emmc_write.c
        hw/rknanod_lcd.c
    )
    target_link_libraries(recovery.elf PRIVATE rippl_boot_lib tinyusb_recovery c_nano)
    target_include_directories(recovery.elf PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/recovery
        ${CMAKE_CURRENT_SOURCE_DIR}/hw
    )
    target_compile_definitions(recovery.elf PRIVATE
        RB_VERSION_NUM="${PROJECT_VERSION}"
        RB_GIT_HASH="${RB_GIT_HASH}"
        RB_EMMC_SCALE_WITH_CLOCK=1 # recovery alone runs faster than 96 MHz
    )
    target_compile_options(recovery.elf PRIVATE ${RB_WARN_FLAGS} ${RB_ARCH_FLAGS})
    target_link_options(recovery.elf PRIVATE
        -mcpu=cortex-m3
        -mthumb
        -T${CMAKE_CURRENT_SOURCE_DIR}/recovery/recovery.ld
        -nostdlib
        -Wl,--gc-sections
        -Wl,--orphan-handling=error
        -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/recovery.map
    )
    set_target_properties(recovery.elf PROPERTIES
        LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/recovery/recovery.ld
    )
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/recovery_8gb.bin
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_image.py
            $<TARGET_FILE:recovery.elf>
            --kind recovery --model 8gb --tag rec-${PROJECT_VERSION} --sp 0x03004000
            -o ${CMAKE_CURRENT_BINARY_DIR}/recovery_8gb.bin
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:recovery.elf>
        DEPENDS recovery.elf ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_image.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/rk_crypto.py
    )
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/recovery_8gb.uf2
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_uf2.py
            ${CMAKE_CURRENT_BINARY_DIR}/recovery_8gb.bin
            --model 8gb --kind recovery
            -o ${CMAKE_CURRENT_BINARY_DIR}/recovery_8gb.uf2
        DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/recovery_8gb.bin
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_uf2.py
    )

    # --- RAM-run maskrom repair build (TinyUSB Vendor, ONLY build with RB_ALLOW_IDB_WRITE=1) ---
    add_library(tinyusb_ramrun STATIC
        ${TINYUSB_CORE_SRCS}
        ${TINYUSB_DIR}/class/vendor/vendor_device.c
        hw/dcd_dwc2_shared_fifo.c
    )
    target_include_directories(tinyusb_ramrun PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/ramrun
        ${CMAKE_CURRENT_SOURCE_DIR}/hw
        ${TINYUSB_DIR}
    )
    target_compile_definitions(tinyusb_ramrun PRIVATE DWC2_PORT_HEADER="rknanod_dwc2.h")
    target_compile_options(tinyusb_ramrun PRIVATE ${RB_ARCH_FLAGS} -Wno-unused-parameter)

    add_executable(ramrun.elf
        ramrun/startup.S
        ramrun/ramrun_main.c
        ramrun/usb_descriptors.c
        hw/rknanod_emmc.c
        hw/rknanod_emmc_write.c
    )
    target_compile_definitions(ramrun.elf PRIVATE RB_ALLOW_IDB_WRITE=1)
    target_link_libraries(ramrun.elf PRIVATE rippl_boot_lib tinyusb_ramrun c_nano)
    target_include_directories(ramrun.elf PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/ramrun
        ${CMAKE_CURRENT_SOURCE_DIR}/hw
    )
    target_compile_options(ramrun.elf PRIVATE ${RB_WARN_FLAGS} ${RB_ARCH_FLAGS})
    target_link_options(ramrun.elf PRIVATE
        -mcpu=cortex-m3
        -mthumb
        -T${CMAKE_CURRENT_SOURCE_DIR}/ramrun/ramrun.ld
        -nostdlib
        -Wl,--gc-sections
        -Wl,--orphan-handling=error
        -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/ramrun.map
    )
    set_target_properties(ramrun.elf PROPERTIES
        LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/ramrun/ramrun.ld
    )
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/ramrun.bin
        COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:ramrun.elf> ${CMAKE_CURRENT_BINARY_DIR}/ramrun.bin
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:ramrun.elf>
        DEPENDS ramrun.elf
    )

    # --- Dry-run RAM-run build (zero eMMC writes, safe for hardware verification) ---
    add_executable(ramrun_dryrun.elf
        ramrun/startup.S
        ramrun/ramrun_main.c
        ramrun/usb_descriptors.c
        hw/rknanod_emmc.c
    )
    target_compile_definitions(ramrun_dryrun.elf PRIVATE RB_RAMRUN_DRYRUN=1)
    target_link_libraries(ramrun_dryrun.elf PRIVATE rippl_boot_lib tinyusb_ramrun c_nano)
    target_include_directories(ramrun_dryrun.elf PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/ramrun
        ${CMAKE_CURRENT_SOURCE_DIR}/hw
    )
    target_compile_options(ramrun_dryrun.elf PRIVATE ${RB_WARN_FLAGS} ${RB_ARCH_FLAGS})
    target_link_options(ramrun_dryrun.elf PRIVATE
        -mcpu=cortex-m3
        -mthumb
        -T${CMAKE_CURRENT_SOURCE_DIR}/ramrun/ramrun.ld
        -nostdlib
        -Wl,--gc-sections
        -Wl,--orphan-handling=error
    )
    set_target_properties(ramrun_dryrun.elf PROPERTIES
        LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/ramrun/ramrun.ld
    )
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/ramrun_dryrun.bin
        COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:ramrun_dryrun.elf> ${CMAKE_CURRENT_BINARY_DIR}/ramrun_dryrun.bin
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:ramrun_dryrun.elf>
        DEPENDS ramrun_dryrun.elf
    )

    # --- Read-only RKnanoFW-bootable maskrom entry stub (MASKROM.IMG) ---
    add_executable(maskrom_stub.elf
        maskrom_stub/maskrom_stub.S
    )
    target_include_directories(maskrom_stub.elf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/hw)
    target_compile_options(maskrom_stub.elf PRIVATE ${RB_WARN_FLAGS} ${RB_ARCH_FLAGS})
    target_link_options(maskrom_stub.elf PRIVATE
        -mcpu=cortex-m3
        -mthumb
        -T${CMAKE_CURRENT_SOURCE_DIR}/maskrom_stub/maskrom_stub.ld
        -nostdlib
        -Wl,--gc-sections
        -Wl,--orphan-handling=error
    )
    set_target_properties(maskrom_stub.elf PROPERTIES
        LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/maskrom_stub/maskrom_stub.ld
    )
    add_custom_command(
        OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/MASKROM.IMG
        COMMAND ${CMAKE_COMMAND} -E env PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/tools
            ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_rknanofw.py
            $<TARGET_FILE:maskrom_stub.elf>
            --tag MASKROM --sp 0x03004000
            -o ${CMAKE_CURRENT_BINARY_DIR}/MASKROM.IMG
        COMMAND ${CMAKE_SIZE} $<TARGET_FILE:maskrom_stub.elf>
        DEPENDS maskrom_stub.elf ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_rknanofw.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_image.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/rk_crypto.py
    )

    add_custom_target(boot_images ALL DEPENDS
        ${CMAKE_CURRENT_BINARY_DIR}/stage1.bin
        ${CMAKE_CURRENT_BINARY_DIR}/stage2.bin
        ${CMAKE_CURRENT_BINARY_DIR}/idb_copy.bin
        ${CMAKE_CURRENT_BINARY_DIR}/bootloader_8gb.uf2
        ${CMAKE_CURRENT_BINARY_DIR}/recovery_8gb.bin
        ${CMAKE_CURRENT_BINARY_DIR}/recovery_8gb.uf2
        ${CMAKE_CURRENT_BINARY_DIR}/ramrun.bin
        ${CMAKE_CURRENT_BINARY_DIR}/ramrun_dryrun.bin
        ${CMAKE_CURRENT_BINARY_DIR}/MASKROM.IMG
    )

    # --- maskrom RAM-run fault-injection binaries for tools/run_maskrom_tests.py ---
    set(RB_FAULT_TEST_BINS
        ${CMAKE_CURRENT_BINARY_DIR}/stage2_prod.bin
        ${CMAKE_CURRENT_BINARY_DIR}/stage2_hang_test.bin
        ${CMAKE_CURRENT_BINARY_DIR}/stage2_fault_test.bin
        ${CMAKE_CURRENT_BINARY_DIR}/stage2_badcrc_test.bin
        ${CMAKE_CURRENT_BINARY_DIR}/stage2_badboot0_test.bin
        ${CMAKE_CURRENT_BINARY_DIR}/recovery_prod_ramrun.bin
    )
    add_custom_command(
        OUTPUT ${RB_FAULT_TEST_BINS}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_fault_tests.py
            --idb ${CMAKE_CURRENT_BINARY_DIR}/idb_copy.bin
            --stage2-elf $<TARGET_FILE:stage2.elf>
            --recovery-bin ${CMAKE_CURRENT_BINARY_DIR}/recovery_8gb.bin
            --out-dir ${CMAKE_CURRENT_BINARY_DIR}
        DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/idb_copy.bin
                ${CMAKE_CURRENT_BINARY_DIR}/recovery_8gb.bin
                stage2.elf
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_fault_tests.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/pack_idb.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/idb_layout.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/make_image.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/rk_crypto.py
    )
    add_custom_target(fault_tests DEPENDS ${RB_FAULT_TEST_BINS})
endif()

if(RIPPL_BOOT_HOST_TESTS AND NOT CMAKE_CROSSCOMPILING)
    enable_testing()

    function(rb_add_host_test name source)
        add_executable(${name} ${source})
        target_link_libraries(${name} PRIVATE rippl_boot_lib)
        target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        target_compile_options(${name} PRIVATE ${RB_WARN_FLAGS} ${RB_ARCH_FLAGS})
        target_link_options(${name} PRIVATE -fsanitize=address,undefined)
        add_test(NAME ${name} COMMAND ${name})
    endfunction()

    rb_add_host_test(test_crc_rc4 tests/test_crc_rc4.c)
    rb_add_host_test(test_boot_info tests/test_boot_info.c)
    rb_add_host_test(test_boot_log tests/test_boot_log.c)
    rb_add_host_test(test_image tests/test_image.c)
    rb_add_host_test(test_uf2 tests/test_uf2.c)
    rb_add_host_test(test_idb tests/test_idb.c)
    rb_add_host_test(test_uf2_drive tests/test_uf2_drive.c)
    rb_add_host_test(test_term tests/test_term.c)
    rb_add_host_test(test_layout tests/test_layout.c)
    rb_add_host_test(test_mirror tests/test_mirror.c)

    # Discovers every tests/py/test_*.py, including test_c_constants.py (Python vs C headers).
    add_test(
        NAME test_python_tools
        COMMAND ${Python3_EXECUTABLE} -m unittest discover -s ${CMAKE_CURRENT_SOURCE_DIR}/tests/py -p "test_*.py"
    )
    set_tests_properties(test_python_tools PROPERTIES
        ENVIRONMENT "PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/tools"
    )

    add_test(
        NAME check_spdx
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_spdx.py ${CMAKE_CURRENT_SOURCE_DIR}
    )

    add_test(
        NAME device_build
        COMMAND ${CMAKE_COMMAND} --build ${RIPPL_BOOT_DEVICE_BUILD_DIR}
    )
    set_tests_properties(device_build PROPERTIES FIXTURES_SETUP device_artifacts)

    add_test(
        NAME check_binaries
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_binaries.py ${RIPPL_BOOT_DEVICE_BUILD_DIR}
    )

    add_test(
        NAME test_stage2_emu
        COMMAND ${Python3_EXECUTABLE} -m unittest discover -s ${CMAKE_CURRENT_SOURCE_DIR}/tests/emu -p "test_*.py"
    )
    set_tests_properties(check_binaries test_stage2_emu PROPERTIES FIXTURES_REQUIRED device_artifacts)
    set_tests_properties(test_stage2_emu PROPERTIES
        ENVIRONMENT "PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/tools;RIPPL_BOOT_DEVICE_DIR=${RIPPL_BOOT_DEVICE_BUILD_DIR}"
    )
endif()
