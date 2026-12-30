cmake_minimum_required(VERSION 3.14.0)
project(Emu68 VERSION 26.0)
set(PROJECT_VERSION 26.0)

option(ENABLE_DISASM "Enable disassembler" OFF)
option(PPC_USB "Enable experimental Pi 4 USB block device (guest path unverified)" OFF)
option(PPC_USB_READ_ONLY "Disable guest USB writes and cache flushes" OFF)
if(PPC_USB_READ_ONLY)
    add_compile_definitions(PPC_USB_READ_ONLY=1)
endif()
if(PPC_USB)
    add_compile_definitions(PPC_USB=1)
endif()

# The PowerPC engine of src/ppc runs the guest instead of the translator that came with Emu68. System mode only.
option(PPC_ENGINE_OWN "Run the PowerPC guest on the engine of src/ppc" OFF)
if(PPC_ENGINE_OWN)
    add_compile_definitions(PPC_ENGINE_OWN=1)
endif()

option(PPC_V3D "Enable the Pi 4 V3D backend and console experiments in PPC_BOARD builds" OFF)
if(PPC_V3D)
    add_compile_definitions(PPC_V3D=1)
endif()

option(PPC_HDMI_AUDIO "Enable diagnostic Pi 4 HDMI0 tone on the housekeeper core" OFF)
option(PPC_HDMI_AUDIO_DMA "Use HDMI0 DREQ-paced DMA4 channel 12" ON)
option(PPC_HDMI_AUDIO_POLL_FALLBACK "Allow polled HDMI audio if DMA unavailable" ON)
add_compile_definitions(PPC_HDMI_AUDIO_DMA=$<BOOL:${PPC_HDMI_AUDIO_DMA}>
                        PPC_HDMI_AUDIO_POLL_FALLBACK=$<BOOL:${PPC_HDMI_AUDIO_POLL_FALLBACK}>)
option(PPC_PAULA_HDMI "Enable listen-only Paula copy on HDMI0 (experimental)" OFF)
option(PPC_PAULA_HDMI_AUTOSTART "Start Paula copy once after RTG display initialization" OFF)
if(PPC_PAULA_HDMI_AUTOSTART)
    set(PPC_PAULA_HDMI ON)
    add_compile_definitions(PPC_PAULA_HDMI_AUTOSTART=1)
endif()
set(PPC_PAULA_CLOCK_HZ 3546895 CACHE STRING "Paula CCK frequency: PAL 3546895, NTSC 3579545")
if(PPC_PAULA_HDMI)
    set(PPC_HDMI_AUDIO ON)
    add_compile_definitions(PPC_PAULA_HDMI=1 PPC_PAULA_CLOCK_HZ=${PPC_PAULA_CLOCK_HZ})
endif()
if(PPC_HDMI_AUDIO)
    add_compile_definitions(PPC_HDMI_AUDIO=1)
endif()

option(ENABLE_SWD_68K "Enable optional 68k SWD debug/automation agent (BCM2712)" OFF)

include(cmake/verstring.cmake)
include(cmake/firmware_download.cmake)
include(cmake/amipi603_firmware.cmake)
include(cmake/devicetree.cmake)
include(cmake/bin2h.cmake)

find_program(GZIP gzip REQUIRED)

get_verstring(VERSTRING)
get_git_sha(GIT_SHA)

set(CMAKE_C_EXTENSIONS ON)
if (CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_COMPILER_VERSION VERSION_LESS 13.0)
    set(CMAKE_C_STANDARD 11)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -include stdbool.h -Dstatic_assert=_Static_assert")
else()
    set(CMAKE_C_STANDARD 23)
endif()
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_CXX_EXTENSIONS ON)
if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13.0)
    set(CMAKE_CXX_STANDARD 20)
else()
    set(CMAKE_CXX_STANDARD 23)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Preserve flags used by Emu68 m68k and PPC context
set(CONTEXT_RESERVE_FLAGS 
    -ffixed-q19 -ffixed-v19 -ffixed-d19
    -ffixed-q20 -ffixed-v20 -ffixed-d20
    -ffixed-q21 -ffixed-v21 -ffixed-d21
    -ffixed-q22 -ffixed-v22 -ffixed-d22
    -ffixed-q23 -ffixed-v23 -ffixed-d23
    -ffixed-q24 -ffixed-v24 -ffixed-d24
    -ffixed-q25 -ffixed-v25 -ffixed-d25
    -ffixed-q26 -ffixed-v26 -ffixed-d26
)

set(M68K_FIXED_REGS 
        "-ffixed-x12 -ffixed-x18 -ffixed-x19 -ffixed-x20 -ffixed-x21 \
         -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 \
         -ffixed-x13 -ffixed-x14 -ffixed-x15 -ffixed-x16 -ffixed-x17 \
         -ffixed-x27 -ffixed-x28 -ffixed-x29")

set(M68K_SAVED_TEMPS
        "-fcall-saved-x4 -fcall-saved-x5 -fcall-saved-x6 -fcall-saved-x7 \
         -fcall-saved-x8 -fcall-saved-x9 -fcall-saved-x10 -fcall-saved-x11"
)

set(SUPPORTED_TARGETS "raspi64" "bcm2712" "pbpro" "rockpro64" "virt")
set(TARGET "raspi64" CACHE STRING "One of target machines: ${SUPPORTED_TARGETS}")
set_property(CACHE TARGET PROPERTY STRINGS ${SUPPORTED_TARGETS})

set(SUPPORTED_VARIANTS "none" "pistorm" "pistorm-classic")
set(VARIANT "none" CACHE STRING "Compilation variant: ${SUPPORTED_VARIANTS}")
set_property(CACHE VARIANT PROPERTY STRINGS ${SUPPORTED_VARIANTS})

set(ARCH_FILES "")
set(TARGET_FILES "")
set(BASE_FILES
    src/support.c
    src/tlsf.c
    src/devicetree.c
    src/cpp_support.cpp
    src/HunkLoader.c
    src/ElfLoader.c
    src/md5.c
    src/disasm.c
    src/findtoken.c
    src/cache.c
    src/globals.c
    src/address_space.c
)

set(EMU68_FILES
    src/M68k_Translator.c
    src/M68k_SR.c
    src/M68k_MULDIV.c
    src/M68k_MOVE.c
    src/M68k_EA.c
    src/M68k_Interpreter.cpp
    src/M68k_INT_LINE0.cpp
    src/M68k_INT_LINE4.cpp
    src/M68k_INT_LINE5.cpp
    src/M68k_INT_LINE6.cpp
    src/M68k_INT_LINE7.cpp
    src/M68k_INT_LINE8.cpp
    src/M68k_INT_LINE9.cpp
    src/M68k_INT_LINEA.cpp
    src/M68k_INT_LINEB.cpp
    src/M68k_INT_LINEC.cpp
    src/M68k_INT_LINED.cpp
    src/M68k_INT_LINEE.cpp
    src/M68k_INT_LINEF.cpp
    src/M68k_INT_MOVE.cpp
    src/M68k_LINE0.c
    src/M68k_LINE4.c
    src/M68k_LINE5.c
    src/M68k_LINE6.c
    src/M68k_LINE8.c
    src/M68k_LINE9.c
    src/M68k_LINEB.c
    src/M68k_LINEC.c
    src/M68k_LINED.c
    src/M68k_LINEE.c
    src/M68k_LINEF.c
    src/M68k_Exception.c
    src/M68k_ExceptionEntry.c
    src/M68k_CC.c
    src/ExecutionLoop.c
    src/TranslatorContext.cpp
    src/PPC_Translator.cpp
    src/PPC_ExecutionLoop.cpp
    src/PPC_TranslatorContext.cpp
    src/PPC_LoadStore.cpp
    src/PPC_FPU.cpp
    src/PPC_SystemInstructions.cpp
    src/PPC_Arithmetic.cpp
    src/PPC_MMU.cpp
    src/PPC_Bridge.cpp
    src/LRUCache.cpp
    src/ReturnStack.cpp
    
    src/math/__rem_pio2.c
    src/math/__rem_pio2_large.c
    src/math/__tan.c
    src/math/__sin.c
    src/math/__cos.c
    src/math/__expo2.c
    src/math/atan.c
    src/math/atanh.c
    src/math/acos.c
    src/math/asin.c
    src/math/tan.c
    src/math/tanh.c
    src/math/scalbn.c
    src/math/floor.c
    src/math/cosh.c
    src/math/exp.c
    src/math/exp10.c
    src/math/exp2.c
    src/math/expm1.c
    src/math/log.c
    src/math/log1p.c
    src/math/log10.c
    src/math/log2.c
    src/math/sinh.c
    src/math/pow.c
    src/math/modf.c
    src/math/sincos.c
    src/math/sin.c
    src/math/cos.c
    src/math/remquo.c
    src/math/96bit.c
)

set(OVERLAY_FILES
    src/overlays/emu68.dts
    src/overlays/diagnostic.dts
    src/overlays/unicam.dts
    src/overlays/emmc.dts
    src/overlays/sdhc.dts
    src/overlays/z2ram.dts
    src/overlays/pal.dts
    src/overlays/ntsc.dts
    src/overlays/noscsi.dts
    src/overlays/logo.dts
    src/overlays/videocore.dts
    src/overlays/pistorm.dts
    src/overlays/slowram.dts
    src/overlays/swap_df0.dts
    src/overlays/logger.dts
    src/overlays/cma.dts
    src/overlays/pcie.dts
    src/overlays/vc5-hdmi.dts
    src/overlays/ppc.dts
)

build_devicetree(OVERLAY_FILES)

set_source_files_properties(src/math/96bit.c PROPERTIES COMPILE_FLAGS 
    "${M68K_SAVED_TEMPS} ${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})
set_source_files_properties(src/math/__rem_pio2_large.c PROPERTIES COMPILE_FLAGS
    "-Wno-error=maybe-uninitialized ${M68K_SAVED_TEMPS} ${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})
set_source_files_properties(src/math/__rem_pio2.c PROPERTIES COMPILE_FLAGS
    "-Wno-error=maybe-uninitialized ${M68K_SAVED_TEMPS} ${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})

set_source_files_properties(
    src/M68k_Interpreter.cpp 
    src/M68k_INT_LINE0.cpp 
    src/M68k_INT_LINE4.cpp 
    src/M68k_INT_LINE5.cpp 
    src/M68k_INT_LINE6.cpp 
    src/M68k_INT_LINE7.cpp 
    src/M68k_INT_LINE8.cpp 
    src/M68k_INT_LINE9.cpp 
    src/M68k_INT_LINEA.cpp 
    src/M68k_INT_LINEB.cpp 
    src/M68k_INT_LINEC.cpp 
    src/M68k_INT_LINED.cpp 
    src/M68k_INT_LINEE.cpp 
    src/M68k_INT_LINEF.cpp 
    src/M68k_INT_MOVE.cpp 
    PROPERTIES COMPILE_FLAGS 
    "${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})

# ExecutionLoop breaks the C ABI for aarch64. All m68k registers are fixed (x13-x29)
# The temporary arm code and PC are fixed too (x12, x18)
set_source_files_properties(src/ExecutionLoop.c PROPERTIES COMPILE_FLAGS 
    "${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})


# TODO: PPC need a check which regs need really to be saved here...
set_source_files_properties(src/PPC_Translator.cpp PROPERTIES COMPILE_FLAGS 
    "-fcall-used-x4 -fcall-used-x5 -fcall-used-x6 -fcall-used-x7 -fcall-used-x8 \
     -fcall-used-x9 -fcall-used-x10 -fcall-used-x11 -ffixed-x12 -ffixed-x18  \
     -ffixed-x19 -ffixed-x20 -ffixed-x21 -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 \
     -ffixed-x27 -ffixed-x28 -ffixed-x29" ${CONTEXT_RESERVE_FLAGS})

set_source_files_properties(src/PPC_ExecutionLoop.cpp PROPERTIES COMPILE_FLAGS 
    "-ffixed-x12 -ffixed-x13 -ffixed-x14 -ffixed-x15 -ffixed-x16 -ffixed-x17 -ffixed-x18 \
     -ffixed-x19 -ffixed-x20 -ffixed-x21 -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 \
     -ffixed-x27 -ffixed-x28 -ffixed-x29" ${CONTEXT_RESERVE_FLAGS})


set_source_files_properties(src/LRUCache.cpp PROPERTIES COMPILE_FLAGS 
    "-ffixed-x12 -ffixed-x13 -ffixed-x14 -ffixed-x15 -ffixed-x16 -ffixed-x17 -ffixed-x18 \
     -ffixed-x19 -ffixed-x20 -ffixed-x21 -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 \
     -ffixed-x27 -ffixed-x28 -ffixed-x29" ${CONTEXT_RESERVE_FLAGS})

# Guest r0-r4 are live in x13-x17 across dispatch, including traceVector.
# Bridge predicates and LRU lookup also run without saveContext. Only
# explicit assembly may touch v8-v31. The JIT releases v0-v7 on exit.
option(PPC_RESERVE_LIVE "Reserve live PPC registers in dispatcher and helpers" ON)
if ("${TARGET}" STREQUAL "bcm2712" OR PPC_RESERVE_LIVE)
    set(PPC_LIVE_REGS "${M68K_FIXED_REGS}")
    foreach(reg RANGE 8 31)
        string(APPEND PPC_LIVE_REGS " -ffixed-v${reg}")
    endforeach()
    set_source_files_properties(src/PPC_ExecutionLoop.cpp src/LRUCache.cpp src/PPC_Bridge.cpp
        PROPERTIES COMPILE_FLAGS "${PPC_LIVE_REGS}")
endif()

# Exception entry may be called from translated code directly so it breaks the C ABI for aarch64. 
# All m68k registers are fixed (x13-x29)
# The temporary arm code and PC are fixed too (x12, x18)
set_source_files_properties(src/M68k_ExceptionEntry.c PROPERTIES COMPILE_FLAGS 
    "${M68K_SAVED_TEMPS} ${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})

# ExecutionLoop breaks the C ABI for aarch64. All m68k registers are fixed (x13-x29)
# The temporary arm code and PC are fixed too (x12, x18)
set_source_files_properties(src/aarch64/vectors.c PROPERTIES COMPILE_FLAGS 
     "-ffixed-x19 -ffixed-x20 -ffixed-x21 -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 \
      -ffixed-x27 -ffixed-x28 -ffixed-x29" ${CONTEXT_RESERVE_FLAGS})

if (${TARGET} IN_LIST SUPPORTED_TARGETS)
    message("-- Selected target machine: ${TARGET}")
    if(${TARGET} STREQUAL "raspi64")
        list(APPEND TARGET_FILES src/raspi/start_rpi64.c)
        # Runs with the MMU off, before the kernel knows where it is
        list(APPEND TARGET_FILES src/aarch64/small_board.c)
        set_source_files_properties(src/aarch64/small_board.c
            PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only;-fno-builtin;-mstrict-align;-fno-jump-tables;-fno-tree-loop-distribute-patterns")
        list(APPEND TARGET_FILES src/raspi/support_rpi.c)
        list(APPEND TARGET_FILES src/raspi/topaz.c)
        list(APPEND TARGET_FILES src/raspi/genet.c)
        list(APPEND TARGET_FILES src/raspi/rc.c)
        set_source_files_properties(src/usb/usb_pcie.c src/usb/usb_xhci.c src/usb/usb_storage.c
            src/usb/usb_port.c src/usb/usb_dt.c src/usb/usb_diag.c src/usb/usb_mailbox.c src/usb/usb_pi.c
            src/usb/usb_dwc2.c
            PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only;-fno-builtin")
        # Compute Module 4: the USB socket of the carrier is the DWC2 of the SoC
        add_compile_definitions(PPC_USB_DWC2=1)
        list(APPEND TARGET_FILES src/raspi/hdmi_audio.c src/raspi/hdmi_audio_signal.c src/raspi/hdmi_audio_dma.c)
        list(APPEND TARGET_FILES src/raspi/paula_model.c src/raspi/paula_filter.c src/raspi/paula_hdmi.c src/raspi/audio_perf.c)
        set_source_files_properties(src/raspi/paula_model.c src/raspi/paula_filter.c src/raspi/paula_hdmi.c src/raspi/audio_perf.c
            PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only;-fno-builtin")
        set_source_files_properties(src/raspi/hdmi_audio.c src/raspi/hdmi_audio_signal.c src/raspi/hdmi_audio_dma.c
            PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only;-fno-builtin")
        # Sources are empty unless PPC_BOARD && PPC_V3D; no V3D state in other builds.
        list(APPEND TARGET_FILES src/raspi/v3d.c)
        list(APPEND TARGET_FILES src/raspi/v3d_encode.c)
        list(APPEND TARGET_FILES src/raspi/v3d_scene.c src/raspi/v3d_job.c)
        set_source_files_properties(src/boards/rtg3d_v3d.c src/raspi/v3d_job.c
            src/raspi/v3d_scene.c src/raspi/v3d_encode.c
            PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only;-fno-builtin")
        # WiFi of the Pi on the ARM side: code of WiFiPi.device (src/wifi/upstream) with a layer in place of AmigaOS
        set(WIFI_FILES src/wifi/firmware_container.c src/wifi/wifi.c src/wifi/control.c src/wifi/upstream/sdio.c src/wifi/upstream/wifipi.c)
        set(WIFI_FIRMWARE_DIR "" CACHE STRING "Directory with the firmware files of the BCM43455 to build in")
        set(WIFI_OPTIONS "-I${CMAKE_CURRENT_SOURCE_DIR}/src/wifi;-I${CMAKE_CURRENT_SOURCE_DIR}/src/wifi/compat;-I${CMAKE_CURRENT_SOURCE_DIR}/src/wifi/upstream;-Wno-unused;-Wno-pointer-to-int-cast;-Wno-error")
        if(NOT "${WIFI_FIRMWARE_DIR}" STREQUAL "")
            list(APPEND WIFI_OPTIONS "-DWIFI_FIRMWARE_DIR=\"${WIFI_FIRMWARE_DIR}\"")
        endif()
        set_source_files_properties(${WIFI_FILES} PROPERTIES COMPILE_OPTIONS "${WIFI_OPTIONS}")
        list(APPEND TARGET_FILES ${WIFI_FILES})
        download_raspi_firmware()
        if(${VARIANT} STREQUAL "pistorm" OR ${VARIANT} STREQUAL "pistorm-classic")
            if(${VARIANT} STREQUAL "pistorm")
                bin_to_header(${CMAKE_SOURCE_DIR}/firmware/pistorm/firmware_ps16.bin.gz)
                bin_to_header(${CMAKE_SOURCE_DIR}/firmware/pistorm/firmware_ps32.bin.gz)
                bin_to_header(${CMAKE_SOURCE_DIR}/firmware/pistorm/firmware_ps32_stealth.bin.gz)
                install(DIRECTORY ${CMAKE_SOURCE_DIR}/firmware/pistorm DESTINATION firmware/
                    PATTERN "firmware_ps32_bcm2712*" EXCLUDE)
            else()
                install(DIRECTORY ${CMAKE_SOURCE_DIR}/firmware/pistorm-classic DESTINATION firmware/)
            endif()
            set(KERNEL_NAME Emu68-${VARIANT}.gz)
            configure_file(scripts/config_pistorm.txt scripts/config.txt @ONLY)
            install(FILES ${CMAKE_BINARY_DIR}/Emu68.img.gz DESTINATION . RENAME ${KERNEL_NAME})
            install(FILES ${CMAKE_BINARY_DIR}/scripts/config.txt DESTINATION .)
            install(FILES ${CMAKE_SOURCE_DIR}/documentation/overlays.md DESTINATION overlays/)
        else()
            install(FILES ${CMAKE_BINARY_DIR}/Emu68.img.gz DESTINATION .)
            install(FILES ${CMAKE_SOURCE_DIR}/scripts/config.txt DESTINATION .)
        endif()
        add_compile_definitions(RASPI)
    elseif(${TARGET} STREQUAL "bcm2712")
        list(APPEND TARGET_FILES
            src/bcm2712/start_bcm2712.c
            src/bcm2712/support_bcm2712.c
            src/bcm2712/bcm2712_hdmi.c
            src/bcm2712/ppc_ethernet.c
            src/bcm2712/ppc_usb_probe.c
            src/bcm2712/ppc_usb.c
            src/usb/usb_dwc2.c
            src/raspi/topaz.c
        )
        # The USB 2.0 port of a Compute Module 5 (DWC2) beside the two RP1 xHCI
        add_compile_definitions(PPC_USB_DWC2=1)
        set_source_files_properties(src/bcm2712/ppc_usb.c src/usb/usb_xhci.c src/usb/usb_dwc2.c
            src/usb/usb_storage.c src/usb/usb_port.c
            PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only;-fno-builtin")
        include_directories(src/bcm2712)
        list(APPEND TARGET_FILES src/raspi/paula_model.c src/raspi/paula_filter.c)
        set_source_files_properties(src/raspi/paula_model.c src/raspi/paula_filter.c
            PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only;-fno-builtin")
        # The radio of the Pi 5 is the chip of the Pi 4 on the second SDHCI controller: the same code (only with PI5_WIFI=1)
        set(WIFI_FILES src/wifi/firmware_container.c src/wifi/wifi.c src/wifi/control.c src/wifi/upstream/sdio.c src/wifi/upstream/wifipi.c)
        set_source_files_properties(${WIFI_FILES} PROPERTIES COMPILE_OPTIONS
            "-I${CMAKE_CURRENT_SOURCE_DIR}/src/wifi;-I${CMAKE_CURRENT_SOURCE_DIR}/src/wifi/compat;-I${CMAKE_CURRENT_SOURCE_DIR}/src/wifi/upstream;-Wno-unused;-Wno-pointer-to-int-cast;-Wno-error")
        if("${CMAKE_C_FLAGS}" MATCHES "PI5_WIFI=1")
            list(APPEND TARGET_FILES ${WIFI_FILES})
        endif()
        list(APPEND TARGET_FILES src/bcm2712/pi5_pcm.c src/raspi/hdmi_audio_signal.c)
        set_source_files_properties(src/bcm2712/pi5_pcm.c src/raspi/hdmi_audio_signal.c
            PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only;-fno-builtin")
        list(APPEND TARGET_FILES src/bcm2712/v3d71.c src/raspi/v3d_job.c
             src/raspi/v3d_encode.c src/raspi/v3d_scene.c)
        set_source_files_properties(src/bcm2712/v3d71.c src/boards/rtg3d_v3d.c
            src/raspi/v3d_job.c src/raspi/v3d_scene.c src/raspi/v3d_encode.c
            PROPERTIES COMPILE_OPTIONS "-mgeneral-regs-only;-fno-builtin")
        if(${VARIANT} STREQUAL "pistorm")
            list(APPEND TARGET_FILES
                src/pistorm/ps_bcm2712_efinix.c
            )
            file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/include)
            bin_to_header(${CMAKE_SOURCE_DIR}/firmware/pistorm/firmware_ps32_bcm2712.bin.gz)
            configure_file(scripts/config_pistorm.txt scripts/config.txt @ONLY)
            install(FILES ${CMAKE_BINARY_DIR}/Emu68.img.gz DESTINATION . RENAME Emu68-${TARGET}-${VARIANT}.gz)
            install(FILES ${CMAKE_BINARY_DIR}/scripts/config.txt DESTINATION .)
        else()
            install(FILES ${CMAKE_BINARY_DIR}/Emu68.img.gz DESTINATION .)
            install(FILES ${CMAKE_SOURCE_DIR}/scripts/config.txt DESTINATION .)
        endif()
        add_compile_definitions(RASPI BCM2712)
        if(ENABLE_SWD_68K)
            message("-- Enabling optional SWD_68K debug agent")
            add_compile_definitions(SWD_68K)
        endif()
    elseif(${TARGET} STREQUAL "pbpro")
        list(APPEND TARGET_FILES
            src/pine64/start_pbpro.c
            src/pine64/support_pbpro.c
        )
        install(FILES ${CMAKE_SOURCE_DIR}/blobs/rk3399-pinebookpro.dtb DESTINATION .)
        install(FILES ${CMAKE_BINARY_DIR}/Emu68.img.gz DESTINATION .)
        install(FILES ${CMAKE_SOURCE_DIR}/scripts/extlinux.conf DESTINATION extlinux/)
    elseif(${TARGET} STREQUAL "virt")
        list(APPEND TARGET_FILES
            src/virt/start_virt.c
            src/virt/support_virt.c
        )
        install(FILES ${CMAKE_BINARY_DIR}/Emu68.img.gz DESTINATION .)
    endif()

    set(TARGET_ARCH "aarch64")
else()
    message(FATAL_ERROR "Wrong target machine specified: ${TARGET}")
endif()

if (${VARIANT} IN_LIST SUPPORTED_VARIANTS)
    message("-- Selected variant: ${VARIANT}")
    if(${VARIANT} STREQUAL "pistorm" OR ${VARIANT} STREQUAL "pistorm-classic")
        if(${TARGET} STREQUAL "raspi64" OR ${TARGET} STREQUAL "bcm2712")
            add_compile_definitions(PISTORM_ANY_MODEL)
            if(${VARIANT} STREQUAL "pistorm")
                add_compile_definitions(PISTORM)
                if(${TARGET} STREQUAL "bcm2712")
                    list(APPEND BASE_FILES
                        src/pistorm/ps_bcm2712_protocol.c
                    )
                else()
                    list(APPEND BASE_FILES
                        src/pistorm/ps_protocol.c
                    )
                endif()
            else()
                if(${TARGET} STREQUAL "bcm2712")
                    message(FATAL_ERROR "PiStorm Classic variant is only supported on raspi64 target.")
                endif()
                add_compile_definitions(PISTORM_CLASSIC)
                list(APPEND BASE_FILES
                    src/pistorm/ps_classic_protocol.c
                    src/pistorm/cpld.c
                    src/pistorm/libxsvf/xsvf.c
                    src/pistorm/libxsvf/tap.c
                    src/pistorm/libxsvf/svf.c
                    src/pistorm/libxsvf/statename.c
                    src/pistorm/libxsvf/scan.c
                    src/pistorm/libxsvf/play.c
                )
            endif()
            include_directories(src/pistorm)
            if(NOT ${TARGET} STREQUAL "bcm2712")
                list(APPEND BASE_FILES
                    src/usb/usb_pcie.c
                    src/usb/usb_dt.c
                    src/usb/usb_diag.c
                    src/usb/usb_mailbox.c
                    src/usb/usb_pi.c
                    src/usb/usb_dwc2.c
                )
            endif()
            list(APPEND BASE_FILES
                src/boards/z2ram.c
                src/boards/emu68rom.c
                src/boards/blizzardppc.c
                src/usb/usb_xhci.c
                src/usb/usb_storage.c
                src/usb/usb_port.c
                src/boards/sdcard.c
                src/boards/rtg.c
                src/boards/rtg3d.c
                src/boards/rtg3d_v3d.c
                src/boards/wifi_port.c
            )
        else()
            message(FATAL_ERROR "PiStorm variants are supported on raspi targets, only.")
        endif()
    endif()
else()
    message(FATAL_ERROR "Wrong variant selected: ${VARIANT}")
endif()

list(APPEND ARCH_FILES
    src/aarch64/start.c
    src/aarch64/mmu.c
    src/aarch64/RegisterAllocator64.c
    src/aarch64/vectors.c
    src/aarch64/user_host.c
    src/aarch64/intc.c
)

set(LINKER_SCRIPT ${CMAKE_SOURCE_DIR}/scripts/ldscript-be64.lds)
add_link_options(
    -Wl,--build-id
    -nostdlib
    -nostartfiles
    -nodefaultlibs
    -static
    -static-libgcc
    -Wl,-EB
    -Wl,-Map,${CMAKE_BINARY_DIR}/Emu68.map
    -Wl,--format=elf64-bigaarch64
    -T ${LINKER_SCRIPT}
)

add_compile_options(
    -mbig-endian
    -ffreestanding
    -O3
    -march=armv8-a+crc
    -mtune=cortex-a72
    -fomit-frame-pointer
    -fno-exceptions
    -fno-unwind-tables
    -fno-asynchronous-unwind-tables
    -fno-stack-protector
    -fno-pic
    -fno-pie
    -fno-semantic-interposition
    -falign-functions=32
    -Wall
    -Wextra
    -Werror
    -ffixed-x12
    ${CONTEXT_RESERVE_FLAGS}
)

if (CMAKE_COMPILER_IS_GNUCC AND CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL 10.0)
    add_compile_options(-mno-outline-atomics)
endif()

if(PPC_ENGINE_OWN)      # in place of the translator that came with Emu68: none of its files is compiled then
    list(REMOVE_ITEM EMU68_FILES src/PPC_Translator.cpp src/PPC_ExecutionLoop.cpp src/PPC_TranslatorContext.cpp
        src/PPC_LoadStore.cpp src/PPC_FPU.cpp src/PPC_SystemInstructions.cpp src/PPC_Arithmetic.cpp)
    list(APPEND EMU68_FILES src/ppc/start.cpp src/ppc/glue.cpp src/ppc/engine.c src/ppc/blocks.c src/ppc/translate.c)
endif()

add_executable(Emu68.elf
    ${ARCH_FILES}
    ${TARGET_FILES}
    ${BASE_FILES}
    ${EMU68_FILES}
)

if(${TARGET} STREQUAL "bcm2712" AND ${VARIANT} STREQUAL "pistorm")
    add_dependencies(Emu68.elf firmware_ps32_bcm2712.bin.gz_header)
endif()

# Disable exceptions and RTTI for all C++ files
target_compile_options(Emu68.elf
  PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti -fno-exceptions>
)

add_custom_command(
    TARGET Emu68.elf POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} -v -O binary "${CMAKE_BINARY_DIR}/Emu68.elf" "${CMAKE_BINARY_DIR}/Emu68.img"
    COMMAND ${GZIP} -k -f "${CMAKE_BINARY_DIR}/Emu68.img"
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)

if(${TARGET} STREQUAL "bcm2712" AND ${VARIANT} STREQUAL "pistorm")
    add_dependencies(Emu68.elf firmware_ps32_bcm2712.bin.gz_header)
endif()
# The PiStorm FPGA images are included by start.c; build their headers first (the ppc_rom step used to order this)
if(${TARGET} STREQUAL "raspi64" AND ${VARIANT} STREQUAL "pistorm")
    add_dependencies(Emu68.elf firmware_ps16.bin.gz_header firmware_ps32.bin.gz_header firmware_ps32_stealth.bin.gz_header)
endif()

add_subdirectory(external)

target_link_libraries(Emu68.elf libdeflate_static)
target_include_directories(Emu68.elf PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/external/capstone/include)
target_include_directories(Emu68.elf PRIVATE ${CMAKE_BINARY_DIR}/include)
target_compile_definitions(Emu68.elf PRIVATE 
    EMU68_VERSION_MAJOR=${CMAKE_PROJECT_VERSION_MAJOR}
    EMU68_VERSION_MINOR=${CMAKE_PROJECT_VERSION_MINOR}
)

if(ENABLE_DISASM)
    target_compile_definitions(Emu68.elf PRIVATE EMU68_ENABLE_DISASM=1)
    target_link_libraries(Emu68.elf capstone_static)
endif()

# Before generating the version.h file, check if the patch version is empty and set it to 0 if it is
if("${CMAKE_PROJECT_VERSION_PATCH}" STREQUAL "")
    set(EMU68_VERSION_PATCH 0)
else()
    set(EMU68_VERSION_PATCH ${CMAKE_PROJECT_VERSION_PATCH})
endif()

configure_file(include/version.h.in include/version.h @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/.git/index)
