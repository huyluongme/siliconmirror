# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Huy Luong Duc

# Keep test programs in build/<preset>/tests/unit/, away from smirror.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

# One program per module, linked against that module only.
add_executable(test_byteorder test_byteorder.c)
target_link_libraries(test_byteorder PRIVATE util)
add_test(NAME unit.byteorder COMMAND test_byteorder)

add_executable(test_bits test_bits.c)
target_link_libraries(test_bits PRIVATE util)
add_test(NAME unit.bits COMMAND test_bits)

add_executable(test_host_clock test_host_clock.c)
target_link_libraries(test_host_clock PRIVATE backend)
add_test(NAME unit.host_clock COMMAND test_host_clock)

add_executable(test_muldiv test_muldiv.c)
target_link_libraries(test_muldiv PRIVATE util)
add_test(NAME unit.muldiv COMMAND test_muldiv)

# A file compressed by the host's gzip, at its best and fastest levels,
# for test_inflate to decompress.
set(inflate_input ${CMAKE_CURRENT_SOURCE_DIR}/test_raspi3b_firmware.c)
add_custom_command(OUTPUT inflate-9.gz inflate-1.gz
	COMMAND ${CMAKE_COMMAND} -E copy ${inflate_input} inflate-9
	COMMAND ${CMAKE_COMMAND} -E copy ${inflate_input} inflate-1
	COMMAND gzip -9 -n -f inflate-9
	COMMAND gzip -1 -n -f inflate-1
	DEPENDS ${inflate_input}
	VERBATIM
	COMMENT "Compressing the input of test_inflate")
add_custom_target(inflate_files ALL DEPENDS inflate-9.gz inflate-1.gz)
add_executable(test_inflate test_inflate.c)
target_link_libraries(test_inflate PRIVATE util)
add_dependencies(test_inflate inflate_files)
add_test(NAME unit.inflate
	COMMAND test_inflate ${inflate_input}
		${CMAKE_CURRENT_BINARY_DIR}/inflate-9.gz
		${CMAKE_CURRENT_BINARY_DIR}/inflate-1.gz)

add_executable(test_fdt test_fdt.c)
target_link_libraries(test_fdt PRIVATE util)
add_test(NAME unit.fdt COMMAND test_fdt)

# fdt.c against dtc and fdtget, when they are installed.
add_executable(fdt_tool fdt_tool.c)
target_link_libraries(fdt_tool PRIVATE util)
if(DTC AND FDTGET)
	add_test(NAME unit.fdt-dtc
		COMMAND ${CMAKE_COMMAND} -DDTC=${DTC} -DFDTGET=${FDTGET}
			-DTOOL=$<TARGET_FILE:fdt_tool>
			-DDTS=${PROJECT_SOURCE_DIR}/tests/baremetal/sdcard/board.dts
			-DWORK=${CMAKE_CURRENT_BINARY_DIR}/fdt_dtc
			-P ${CMAKE_CURRENT_SOURCE_DIR}/fdt_dtc.cmake)
endif()

# Overlays and parameters, applied to trees that dtc compiles: a test
# for each case of tests/unit/overlay.
add_executable(overlay_tool overlay_tool.c)
target_link_libraries(overlay_tool PRIVATE boot)
if(DTC AND FDTGET)
	file(GLOB overlay_cases ${CMAKE_CURRENT_SOURCE_DIR}/overlay/*.case)
	foreach(case ${overlay_cases})
		get_filename_component(name ${case} NAME_WE)
		add_test(NAME unit.overlay.${name}
			COMMAND ${CMAKE_COMMAND} -DDTC=${DTC} -DFDTGET=${FDTGET}
				-DTOOL=$<TARGET_FILE:overlay_tool>
				-DSRC=${CMAKE_CURRENT_SOURCE_DIR}/overlay -DCASE=${case}
				-DWORK=${CMAKE_CURRENT_BINARY_DIR}/overlay/${name}
				-P ${CMAKE_CURRENT_SOURCE_DIR}/overlay.cmake)
	endforeach()
endif()

add_executable(test_bus test_bus.c)
target_link_libraries(test_bus PRIVATE core)
add_test(NAME unit.bus COMMAND test_bus)

add_executable(test_irq test_irq.c)
target_link_libraries(test_irq PRIVATE core)
add_test(NAME unit.irq COMMAND test_irq)

add_executable(test_counter test_counter.c)
target_link_libraries(test_counter PRIVATE core)
add_test(NAME unit.counter COMMAND test_counter)

add_executable(test_event test_event.c)
target_link_libraries(test_event PRIVATE core)
add_test(NAME unit.event COMMAND test_event)

add_executable(test_machine test_machine.c)
target_link_libraries(test_machine PRIVATE core)
add_test(NAME unit.machine COMMAND test_machine)

add_executable(test_net test_net.c)
target_link_libraries(test_net PRIVATE core)
add_test(NAME unit.net COMMAND test_net)

add_executable(test_net_tap test_net_tap.c)
target_link_libraries(test_net_tap PRIVATE backend)
add_test(NAME unit.net_tap COMMAND test_net_tap)

add_executable(test_net_pcap test_net_pcap.c)
target_link_libraries(test_net_pcap PRIVATE backend)
add_test(NAME unit.net_pcap COMMAND test_net_pcap)

add_executable(test_net_user test_net_user.c)
target_link_libraries(test_net_user PRIVATE backend)
add_test(NAME unit.net_user COMMAND test_net_user)

add_executable(test_net_user_tcp test_net_user_tcp.c)
target_link_libraries(test_net_user_tcp PRIVATE backend)
add_test(NAME unit.net_user_tcp COMMAND test_net_user_tcp)

add_executable(test_net_cable test_net_cable.c)
target_link_libraries(test_net_cable PRIVATE machine)
add_test(NAME unit.net_cable COMMAND test_net_cable)

add_executable(test_audio_wav test_audio_wav.c)
target_link_libraries(test_audio_wav PRIVATE backend)
add_test(NAME unit.audio_wav COMMAND test_audio_wav)

# As src/backend finds it; the test needs no sound card.
find_package(ALSA QUIET)
if(ALSA_FOUND)
	add_executable(test_audio_alsa test_audio_alsa.c)
	target_link_libraries(test_audio_alsa PRIVATE backend)
	add_test(NAME unit.audio_alsa COMMAND test_audio_alsa)
endif()

add_executable(test_char_file test_char_file.c)
target_link_libraries(test_char_file PRIVATE backend)
add_test(NAME unit.char_file COMMAND test_char_file)

add_executable(test_char_stdio test_char_stdio.c)
target_link_libraries(test_char_stdio PRIVATE backend)
add_test(NAME unit.char_stdio COMMAND test_char_stdio)

add_executable(test_block_file test_block_file.c)
target_link_libraries(test_block_file PRIVATE backend)
add_test(NAME unit.block_file COMMAND test_block_file)

add_executable(test_bcm2835_gpio test_bcm2835_gpio.c)
target_link_libraries(test_bcm2835_gpio PRIVATE hw)
add_test(NAME unit.bcm2835_gpio COMMAND test_bcm2835_gpio)

add_executable(test_bcm2835_aux test_bcm2835_aux.c)
target_link_libraries(test_bcm2835_aux PRIVATE hw)
add_test(NAME unit.bcm2835_aux COMMAND test_bcm2835_aux)

add_executable(test_pl011 test_pl011.c)
target_link_libraries(test_pl011 PRIVATE hw)
add_test(NAME unit.pl011 COMMAND test_pl011)

add_executable(test_bcm2836_local test_bcm2836_local.c)
target_link_libraries(test_bcm2836_local PRIVATE hw)
add_test(NAME unit.bcm2836_local COMMAND test_bcm2836_local)

add_executable(test_bcm2835_ic test_bcm2835_ic.c)
target_link_libraries(test_bcm2835_ic PRIVATE hw)
add_test(NAME unit.bcm2835_ic COMMAND test_bcm2835_ic)

add_executable(test_bcm2835_mbox test_bcm2835_mbox.c)
target_link_libraries(test_bcm2835_mbox PRIVATE hw)
add_test(NAME unit.bcm2835_mbox COMMAND test_bcm2835_mbox)

add_executable(test_bcm2835_dma test_bcm2835_dma.c)
target_link_libraries(test_bcm2835_dma PRIVATE hw)
add_test(NAME unit.bcm2835_dma COMMAND test_bcm2835_dma)

add_executable(test_bcm2835_cprman test_bcm2835_cprman.c)
target_link_libraries(test_bcm2835_cprman PRIVATE hw)
add_test(NAME unit.bcm2835_cprman COMMAND test_bcm2835_cprman)

add_executable(test_bcm2835_pm test_bcm2835_pm.c)
target_link_libraries(test_bcm2835_pm PRIVATE hw)
add_test(NAME unit.bcm2835_pm COMMAND test_bcm2835_pm)

add_executable(test_bcm2835_mphi test_bcm2835_mphi.c)
target_link_libraries(test_bcm2835_mphi PRIVATE hw)
add_test(NAME unit.bcm2835_mphi COMMAND test_bcm2835_mphi)

add_executable(test_bcm2835_doorbell test_bcm2835_doorbell.c)
target_link_libraries(test_bcm2835_doorbell PRIVATE hw)
add_test(NAME unit.bcm2835_doorbell COMMAND test_bcm2835_doorbell)

add_executable(test_bcm2835_hvs test_bcm2835_hvs.c)
target_link_libraries(test_bcm2835_hvs PRIVATE hw)
add_test(NAME unit.bcm2835_hvs COMMAND test_bcm2835_hvs)

add_executable(test_bcm2835_bsc test_bcm2835_bsc.c)
target_link_libraries(test_bcm2835_bsc PRIVATE hw)
add_test(NAME unit.bcm2835_bsc COMMAND test_bcm2835_bsc)

add_executable(test_bcm2835_rng test_bcm2835_rng.c)
target_link_libraries(test_bcm2835_rng PRIVATE hw)
add_test(NAME unit.bcm2835_rng COMMAND test_bcm2835_rng)

add_executable(test_bcm2835_thermal test_bcm2835_thermal.c)
target_link_libraries(test_bcm2835_thermal PRIVATE hw)
add_test(NAME unit.bcm2835_thermal COMMAND test_bcm2835_thermal)

add_executable(test_sd_card test_sd_card.c)
target_link_libraries(test_sd_card PRIVATE hw)
add_test(NAME unit.sd_card COMMAND test_sd_card)

add_executable(test_bcm2835_sdhost test_bcm2835_sdhost.c)
target_link_libraries(test_bcm2835_sdhost PRIVATE hw)
add_test(NAME unit.bcm2835_sdhost COMMAND test_bcm2835_sdhost)

add_executable(test_bcm2835_emmc test_bcm2835_emmc.c)
target_link_libraries(test_bcm2835_emmc PRIVATE hw)
add_test(NAME unit.bcm2835_emmc COMMAND test_bcm2835_emmc)

add_executable(test_usb test_usb.c)
target_link_libraries(test_usb PRIVATE hw)
add_test(NAME unit.usb COMMAND test_usb)

add_executable(test_usb_hub test_usb_hub.c)
target_link_libraries(test_usb_hub PRIVATE hw)
add_test(NAME unit.usb_hub COMMAND test_usb_hub)

add_executable(test_lan95xx test_lan95xx.c)
target_link_libraries(test_lan95xx PRIVATE hw)
add_test(NAME unit.lan95xx COMMAND test_lan95xx)

add_executable(test_dwc2 test_dwc2.c)
target_link_libraries(test_dwc2 PRIVATE hw)
add_test(NAME unit.dwc2 COMMAND test_dwc2)

add_executable(test_boot_direct test_boot_direct.c)
target_link_libraries(test_boot_direct PRIVATE boot)
add_test(NAME unit.boot_direct COMMAND test_boot_direct)

add_executable(test_mbr test_mbr.c)
target_link_libraries(test_mbr PRIVATE boot)
add_test(NAME unit.mbr COMMAND test_mbr)

add_executable(test_fat test_fat.c)
target_link_libraries(test_fat PRIVATE boot)
add_test(NAME unit.fat COMMAND test_fat)

add_executable(test_rpi_config test_rpi_config.c)
target_link_libraries(test_rpi_config PRIVATE boot)
add_test(NAME unit.rpi_config COMMAND test_rpi_config)

add_executable(test_rpi_overlay test_rpi_overlay.c)
target_link_libraries(test_rpi_overlay PRIVATE boot)
add_test(NAME unit.rpi_overlay COMMAND test_rpi_overlay)

add_executable(test_raspi3b_serial test_raspi3b_serial.c)
target_link_libraries(test_raspi3b_serial PRIVATE machine)
add_test(NAME unit.raspi3b_serial COMMAND test_raspi3b_serial)

add_executable(test_raspi3b_property test_raspi3b_property.c)
target_link_libraries(test_raspi3b_property PRIVATE machine)
add_test(NAME unit.raspi3b_property COMMAND test_raspi3b_property)

add_executable(test_raspi3b_mmal test_raspi3b_mmal.c)
target_link_libraries(test_raspi3b_mmal PRIVATE machine)
add_test(NAME unit.raspi3b_mmal COMMAND test_raspi3b_mmal)

add_executable(test_raspi3b_auds test_raspi3b_auds.c)
target_link_libraries(test_raspi3b_auds PRIVATE machine)
add_test(NAME unit.raspi3b_auds COMMAND test_raspi3b_auds)

add_executable(test_raspi3b_smem test_raspi3b_smem.c)
target_link_libraries(test_raspi3b_smem PRIVATE machine)
add_test(NAME unit.raspi3b_smem COMMAND test_raspi3b_smem)

add_executable(test_raspi3b_vchiq test_raspi3b_vchiq.c)
target_link_libraries(test_raspi3b_vchiq PRIVATE machine)
add_test(NAME unit.raspi3b_vchiq COMMAND test_raspi3b_vchiq)

add_executable(test_raspi3b_firmware test_raspi3b_firmware.c)
target_link_libraries(test_raspi3b_firmware PRIVATE machine backend)
add_test(NAME unit.raspi3b_firmware COMMAND test_raspi3b_firmware)

add_executable(test_raspi3b test_raspi3b.c)
target_link_libraries(test_raspi3b PRIVATE machine backend)
add_test(NAME unit.raspi3b COMMAND test_raspi3b)

add_executable(test_arm64_cpu test_arm64_cpu.c)
target_link_libraries(test_arm64_cpu PRIVATE cpu)
add_test(NAME unit.arm64_cpu COMMAND test_arm64_cpu)

add_executable(test_arm64_dp_imm test_arm64_dp_imm.c)
target_link_libraries(test_arm64_dp_imm PRIVATE cpu)
add_test(NAME unit.arm64_dp_imm COMMAND test_arm64_dp_imm)

add_executable(test_arm64_dp_reg test_arm64_dp_reg.c)
target_link_libraries(test_arm64_dp_reg PRIVATE cpu)
add_test(NAME unit.arm64_dp_reg COMMAND test_arm64_dp_reg)

add_executable(test_arm64_timer test_arm64_timer.c)
target_link_libraries(test_arm64_timer PRIVATE cpu)
add_test(NAME unit.arm64_timer COMMAND test_arm64_timer)

add_executable(test_arm64_pmu test_arm64_pmu.c)
target_link_libraries(test_arm64_pmu PRIVATE cpu)
add_test(NAME unit.arm64_pmu COMMAND test_arm64_pmu)

add_executable(test_jit_x64 test_jit_x64.c)
target_link_libraries(test_jit_x64 PRIVATE cpu)
add_test(NAME unit.jit_x64 COMMAND test_jit_x64)

add_executable(test_jit_exec_mem test_jit_exec_mem.c)
target_link_libraries(test_jit_exec_mem PRIVATE cpu)
add_test(NAME unit.jit_exec_mem COMMAND test_jit_exec_mem)

add_executable(test_jit_cache test_jit_cache.c)
target_link_libraries(test_jit_cache PRIVATE cpu)
add_test(NAME unit.jit_cache COMMAND test_jit_cache)

add_executable(test_arm64_jit test_arm64_jit.c)
target_link_libraries(test_arm64_jit PRIVATE cpu)
add_test(NAME unit.arm64_jit COMMAND test_arm64_jit)

add_executable(test_arm64_debug test_arm64_debug.c)
target_link_libraries(test_arm64_debug PRIVATE cpu)
add_test(NAME unit.arm64_debug COMMAND test_arm64_debug)

add_executable(test_arm64_exclusive test_arm64_exclusive.c)
target_link_libraries(test_arm64_exclusive PRIVATE cpu)
add_test(NAME unit.arm64_exclusive COMMAND test_arm64_exclusive)

add_executable(test_arm64_simd test_arm64_simd.c)
target_link_libraries(test_arm64_simd PRIVATE cpu)
add_test(NAME unit.arm64_simd COMMAND test_arm64_simd)

add_executable(test_arm64_simd_int test_arm64_simd_int.c)
target_link_libraries(test_arm64_simd_int PRIVATE cpu)
add_test(NAME unit.arm64_simd_int COMMAND test_arm64_simd_int)

add_executable(test_arm64_fp test_arm64_fp.c)
target_link_libraries(test_arm64_fp PRIVATE cpu)
add_test(NAME unit.arm64_fp COMMAND test_arm64_fp)

add_executable(test_arm64_interrupt test_arm64_interrupt.c)
target_link_libraries(test_arm64_interrupt PRIVATE cpu)
add_test(NAME unit.arm64_interrupt COMMAND test_arm64_interrupt)

add_executable(test_arm64_mmu test_arm64_mmu.c)
target_link_libraries(test_arm64_mmu PRIVATE cpu)
add_test(NAME unit.arm64_mmu COMMAND test_arm64_mmu)

add_executable(test_arm64_exception test_arm64_exception.c)
target_link_libraries(test_arm64_exception PRIVATE cpu)
add_test(NAME unit.arm64_exception COMMAND test_arm64_exception)

add_executable(test_arm64_sysreg test_arm64_sysreg.c)
target_link_libraries(test_arm64_sysreg PRIVATE cpu)
add_test(NAME unit.arm64_sysreg COMMAND test_arm64_sysreg)

add_executable(test_arm64_branch_sys test_arm64_branch_sys.c)
target_link_libraries(test_arm64_branch_sys PRIVATE cpu)
add_test(NAME unit.arm64_branch_sys COMMAND test_arm64_branch_sys)

add_executable(test_arm64_load_store test_arm64_load_store.c)
target_link_libraries(test_arm64_load_store PRIVATE cpu)
add_test(NAME unit.arm64_load_store COMMAND test_arm64_load_store)
